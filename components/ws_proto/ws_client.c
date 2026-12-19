#include "ws_client.h"
#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_crt_bundle.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

static const char *TAG = "WS";

/* ══════════════════════════════════════════════════════════════
 * 发送队列（文本消息，DRAM 即可）
 * ══════════════════════════════════════════════════════════════ */
static QueueHandle_t send_queue = NULL;

typedef struct {
    size_t len;
    char data[];
} send_item_t;

static void send_enqueue(const void *src)
{
    if (!send_queue) return;
    size_t len = strlen((const char *)src) + 1;
    send_item_t *item = malloc(sizeof(send_item_t) + len);
    if (!item) {
        ESP_LOGW(TAG, "malloc failed (%d bytes)", (int)len);
        return;
    }
    item->len = len - 1;   /* 发送长度不含 \0 */
    memcpy(item->data, src, len);
    if (xQueueSend(send_queue, &item, 0) != pdTRUE) {
        ESP_LOGW(TAG, "send queue full, dropping");
        free(item);
    }
}

/* ══════════════════════════════════════════════════════════════
 * WebSocket 状态
 * ══════════════════════════════════════════════════════════════ */
static esp_websocket_client_handle_t client = NULL;
static volatile bool ws_connected = false;
static volatile bool ws_registered = false;

/* 看门狗: 应用层心跳 + 最后接收时间戳（uint32 uptime ms，跨核原子读防撕裂） */
#define APP_PING_INTERVAL_MS   10000
#define REG_RESEND_INTERVAL_MS 5000
static volatile uint32_t s_last_rx_ms = 0;
static int64_t s_last_app_ping_ms = 0;
static int64_t s_last_reg_tick_ms = 0;

/* ── 回调 ── */
static void (*cb_on_text)(const char *) = NULL;
static void (*cb_on_disconnect)(int close_status) = NULL;
static void (*cb_on_connect)(void) = NULL;
static void (*cb_on_reg_tick)(void) = NULL;   /* 已连接但未注册时的周期回调，用于重发 register */

/* ══════════════════════════════════════════════════════════════
 * 发送任务
 * ══════════════════════════════════════════════════════════════ */
static void ws_send_task(void *arg)
{
    while (client) {
        /* 应用层心跳: relay.py 对 {"type":"ping"} 回 {"type":"pong"} */
        int64_t now = esp_timer_get_time() / 1000;
        if (ws_connected && ws_registered &&
            (now - s_last_app_ping_ms) > APP_PING_INTERVAL_MS) {
            s_last_app_ping_ms = now;
            esp_websocket_client_send_text(client, "{\"type\":\"ping\"}", 15, pdMS_TO_TICKS(100));
        }

        /* 连接但未注册: 周期重发 register（由应用提供注册消息） */
        if (ws_connected && !ws_registered && cb_on_reg_tick &&
            (now - s_last_reg_tick_ms) > REG_RESEND_INTERVAL_MS) {
            s_last_reg_tick_ms = now;
            cb_on_reg_tick();
        }

        send_item_t *item = NULL;
        if (xQueueReceive(send_queue, &item, pdMS_TO_TICKS(50)) != pdTRUE)
            continue;
        if (ws_connected) {
            int r = esp_websocket_client_send_text(client, item->data, item->len, pdMS_TO_TICKS(100));
            if (r < 0) ESP_LOGW(TAG, "send_text failed (%d), len=%d", r, (int)item->len);
        } else {
            ESP_LOGW(TAG, "not connected, drop outbound msg len=%d", (int)item->len);
        }
        free(item);
    }
    send_item_t *drain;
    while (xQueueReceive(send_queue, &drain, 0) == pdTRUE)
        free(drain);
    vTaskDelete(NULL);
}

/* ══════════════════════════════════════════════════════════════
 * WebSocket 事件处理
 * ══════════════════════════════════════════════════════════════ */
static void ws_event_handler(void *handler_args, esp_event_base_t base,
                              int32_t event_id, void *event_data)
{
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;
    static int s_connect_count = 0, s_disconnect_count = 0;

    switch (event_id) {
    case WEBSOCKET_EVENT_CONNECTED:
        s_connect_count++;
        ESP_LOGI(TAG, "Connected (conn #%d)", s_connect_count);
        ws_connected = true;
        s_last_rx_ms = (uint32_t)(esp_timer_get_time() / 1000);
        if (cb_on_connect) cb_on_connect();
        break;

    case WEBSOCKET_EVENT_DISCONNECTED:
        s_disconnect_count++;
        ESP_LOGW(TAG, "Disconnected (#%d, close_status=%d)",
                 s_disconnect_count, data->close_status_code);
        ws_connected = false;
        ws_registered = false;
        /* 1008 = relay 拒绝注册(token错误/缺失)。停止自动重连，避免反复撞 relay
           触发 fail2ban 封禁；由上层转入配网让用户修正。 */
        if (data->close_status_code == 1008) {
            ESP_LOGW(TAG, "register rejected (1008), stopping ws reconnect");
            if (client) esp_websocket_client_stop(client);
        }
        if (cb_on_disconnect) cb_on_disconnect(data->close_status_code);
        break;

    case WEBSOCKET_EVENT_DATA: {
        s_last_rx_ms = (uint32_t)(esp_timer_get_time() / 1000);
        if (data->op_code != 1 || !cb_on_text) break;
        /* 消息超过 buffer_size 时会被拆成多次 DATA 事件（payload_offset / payload_len）。
         * 旧代码把每段都当完整消息 → 半截 JSON。现在按 offset 拼接，收满 payload_len 才解析。 */
        static char rxbuf[4096];
        static int rxlen = 0;
        int off = data->payload_offset;
        int n = data->data_len;
        if (off == 0) rxlen = 0;
        if (off != rxlen || n < 0 || rxlen + n >= (int)sizeof(rxbuf)) { rxlen = 0; break; }
        memcpy(rxbuf + rxlen, data->data_ptr, n);
        rxlen += n;
        if (rxlen < data->payload_len) break;   /* 还有后续分片 */
        rxbuf[rxlen] = '\0';
        rxlen = 0;
        if (strstr(rxbuf, "\"register_ack\""))
            ws_registered = true;
        cb_on_text(rxbuf);
        break;
    }

    default:
        break;
    }
}

/* ══════════════════════════════════════════════════════════════
 * 公共接口
 * ══════════════════════════════════════════════════════════════ */
void ws_client_start(const char *uri,
                     void (*on_text)(const char *),
                     void (*on_disconnect)(int close_status),
                     void (*on_connect)(void))
{
    cb_on_text  = on_text;
    cb_on_disconnect = on_disconnect;
    cb_on_connect = on_connect;

    send_queue = xQueueCreate(16, sizeof(send_item_t *));

    esp_websocket_client_config_t cfg = {
        .uri = uri,
        .task_stack = 8192,
        .task_prio = 5,
        .buffer_size = 4096,
        .disable_auto_reconnect = false,
        .enable_close_reconnect = true,
        .reconnect_timeout_ms = 3000,
        .network_timeout_ms = 10000,
        .skip_cert_common_name_check = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = true,
        .keep_alive_idle = 5,
        .keep_alive_interval = 5,
        .keep_alive_count = 3,
        .ping_interval_sec = 5,
        .pingpong_timeout_sec = 15,
    };

    client = esp_websocket_client_init(&cfg);

    xTaskCreate(ws_send_task, "ws_send", 8192, NULL, 8, NULL);

    esp_websocket_register_events(client, WEBSOCKET_EVENT_ANY,
                                   ws_event_handler, NULL);
    esp_websocket_client_start(client);
    ESP_LOGI(TAG, "Connecting to %s", uri);
}

void ws_send_text(const char *json_str)
{
    send_enqueue(json_str);
}

bool ws_client_is_connected(void)
{
    return ws_connected;
}

bool ws_client_is_registered(void)
{
    return ws_registered;
}

uint32_t ws_client_get_last_rx_ms(void)
{
    return s_last_rx_ms;
}

void ws_client_force_close(void)
{
    if (client) esp_websocket_client_close(client, pdMS_TO_TICKS(100));
}

void ws_client_set_reg_tick_cb(void (*cb)(void))
{
    cb_on_reg_tick = cb;
}
