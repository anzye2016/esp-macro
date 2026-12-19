/* ================================================================
 *  esp-macro — ESP32-S3 USB HID 键鼠 + 电脑远程控制
 *
 *  功能:
 *    1. USB HID 键盘 + 鼠标（本地即插即用，服务器远程触发）
 *    2. 远程控制：主板开机(PWR)/重启(RST) GPIO 光耦
 *    3. 服务器远程键鼠 / OTA 升级 / WiFi 配置
 *    4. 网络可靠性：WiFi 重连退避 + WS 心跳 + 看门狗强连
 *  硬件: ESP32-S3 N16R8，GPIO 21=开机, GPIO 11=重启（光耦接主板电源跳线）
 * ================================================================ */

#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "driver/gpio.h"
#include "esp_mac.h"
#include "cJSON.h"

#include "ws_client.h"
#include "usb_hid.h"
#include "ota_update.h"
#include "provisioning.h"
#include "tusb.h"

static const char *TAG = "MACRO";

#define WIFI_SSID       ""
#define WIFI_PASS       ""
#define RELAY_URI       "ws://192.168.1.100:8766/"   /* 局域网 relay 地址，改成你电脑的局域网 IP */
#define RELAY_TOKEN     ""
#define PWR_GPIO        GPIO_NUM_9    /* 主板开机：输出→光耦，拉高 1200ms 模拟长按 */
#define RST_GPIO        GPIO_NUM_10   /* 主板重启：输出→光耦，拉高 300ms 模拟短按 */
#define PWR_HOLD_MS     1200          /* 开机：短按电源键 */
#define RST_HOLD_MS     300           /* 重启：短按重启键 */
#define PWR_FORCE_MS    8000          /* 强制关机：长按电源键 8s（系统卡死；5s 可能只触发正常关机） */

static EventGroupHandle_t wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0
static volatile bool s_auth_fail = false;
/* 因 relay 拒绝 token(1008) 进配网：WiFi 本身是好的，别去重连/重启，
 * 否则会变成「连上→重启→再被拒→再配网」的死循环，用户也没时间改 token。 */
static bool s_prov_no_sta = false;

#define RELAY_URI_MAX 128
static char s_relay_uri[RELAY_URI_MAX];
/* 地址兜底用：本次启动从没连上过中继的持续时间，超过 RELAY_FALLBACK_MS 就回退默认地址 */
#define RELAY_FALLBACK_MS 300000        /* 5 分钟 */
static volatile uint32_t s_ws_started_ms = 0;
static volatile bool s_ws_ever_connected = false;

/* ── WiFi 重连退避（时间戳驱动，避免 esp_timer stop/start 竞态） ── */
#define WIFI_RETRY_BASE_MS   1000
#define WIFI_RETRY_MAX_MS    30000
static int s_wifi_retry_ms = WIFI_RETRY_BASE_MS;
static volatile uint32_t s_last_disconnect_ms = 0;
static volatile bool s_need_reconnect = false;

static void wifi_schedule_retry(void)
{
    s_wifi_retry_ms = (s_wifi_retry_ms * 2 > WIFI_RETRY_MAX_MS)
                      ? WIFI_RETRY_MAX_MS : s_wifi_retry_ms * 2;
    s_last_disconnect_ms = (uint32_t)(esp_timer_get_time() / 1000);
    s_need_reconnect = true;
}

static void wifi_event_handler(void *arg, esp_event_base_t base,
                                int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (!provisioning_is_active()) esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disconn = (wifi_event_sta_disconnected_t *)data;
        xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT);
        if (disconn->reason == WIFI_REASON_AUTH_FAIL) {
            ESP_LOGE(TAG, "WiFi auth failure, retry will trigger provisioning");
            s_auth_fail = true;
            return;
        }
        ESP_LOGW(TAG, "WiFi disconnected (reason=%d), retry in %dms",
                 disconn->reason, s_wifi_retry_ms);
        wifi_schedule_retry();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
        s_wifi_retry_ms = WIFI_RETRY_BASE_MS;
        if (provisioning_is_active() && !s_prov_no_sta) {
            ESP_LOGW(TAG, "WiFi recovered during provisioning, rebooting...");
            vTaskDelay(pdMS_TO_TICKS(1000));
            esp_restart();
        }
    }
}

static void wifi_rssi_task(void *arg)
{
    while (1) {
        if (s_auth_fail && !provisioning_is_active()) {
            s_auth_fail = false;
            ESP_LOGW(TAG, "AUTH_FAIL detected, entering provisioning");
            start_provisioning();
        }
        /* WiFi 退避重连：断连后等退避时间到再 connect。
         *
         * 配网期间（APSTA）也要重连：停电时路由器和 ESP32 一起重启，ESP 往往先
         * 超时进配网；旧代码这里加了 !provisioning_is_active()，一旦进了配网就再也
         * 不试原网络 —— 路由器起来后设备仍卡在 AP，只能人工断电。
         * token 被拒(1008) 进配网的情况用 s_prov_no_sta 排除，避免重启死循环。 */
        uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        if (s_need_reconnect && !s_prov_no_sta &&
            (uint32_t)(now_ms - s_last_disconnect_ms) >= (uint32_t)s_wifi_retry_ms) {
            s_need_reconnect = false;
            ESP_LOGW(TAG, "WiFi retry connect (backoff %dms)", s_wifi_retry_ms);
            esp_wifi_connect();
        }
        /* 地址兜底：本次启动从没连上过中继、且当前地址不是编译期默认 → 判定地址写错
         * （或新中继一直不可达），回退到默认地址并重启，避免"写错地址只能物理重刷"。
         * 只要成功连上过一次就不回退：那属于中继临时故障，不是地址问题。 */
        if (s_ws_started_ms && !s_ws_ever_connected && !provisioning_is_active() &&
            strcmp(s_relay_uri, RELAY_URI) != 0) {
            uint32_t up = now_ms - s_ws_started_ms;
            if (up > RELAY_FALLBACK_MS) {
                ESP_LOGW(TAG, "relay %s unreachable for %lus, falling back to %s",
                         s_relay_uri, (unsigned long)(up / 1000), RELAY_URI);
                nvs_handle_t nvs;
                if (nvs_open("wifi", NVS_READWRITE, &nvs) == ESP_OK) {
                    nvs_set_str(nvs, "relay_uri", RELAY_URI);
                    nvs_commit(nvs);
                    nvs_close(nvs);
                }
                ws_send_text("{\"type\":\"relay_ack\",\"status\":\"fallback\"}");
                vTaskDelay(pdMS_TO_TICKS(300));
                esp_restart();
            }
        }
        /* 看门狗: 连接存活但长时间无任何接收(含心跳pong) → 强关触发重连 */
        uint32_t last_rx = ws_client_get_last_rx_ms();
        if (ws_client_is_connected() && ws_client_is_registered() &&
            last_rx > 0 && (uint32_t)(now_ms - last_rx) > 25000) {
            ESP_LOGE(TAG, "WS watchdog: no rx for %lums, forcing reconnect",
                     (unsigned long)(now_ms - last_rx));
            ws_client_force_close();
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void wifi_init(void)
{
    wifi_event_group = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL));
    wifi_config_t wifi_cfg = {0};
    char ssid[33] = WIFI_SSID;
    char pass[65] = WIFI_PASS;
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READONLY, &nvs) == ESP_OK) {
        size_t len = sizeof(ssid);
        if (nvs_get_str(nvs, "ssid", ssid, &len) != ESP_OK) ssid[0] = '\0';
        len = sizeof(pass);
        if (nvs_get_str(nvs, "pass", pass, &len) != ESP_OK) pass[0] = '\0';
        nvs_close(nvs);
    }
    strncpy((char *)wifi_cfg.sta.ssid, ssid, sizeof(wifi_cfg.sta.ssid));
    strncpy((char *)wifi_cfg.sta.password, pass, sizeof(wifi_cfg.sta.password));
    wifi_cfg.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);
}

/* ── 主板开机/重启/强制关机：拉高指定时长模拟按键（单任务串行，防并发 GPIO 竞争） ── */
typedef struct {
    gpio_num_t pin;
    uint32_t   ms;
} pwr_pulse_t;

static QueueHandle_t pwr_rst_queue = NULL;

static void pwr_rst_task(void *arg)
{
    pwr_pulse_t pulse;
    while (1) {
        if (xQueueReceive(pwr_rst_queue, &pulse, portMAX_DELAY) != pdTRUE) continue;
        gpio_set_level(pulse.pin, 1);
        vTaskDelay(pdMS_TO_TICKS(pulse.ms));
        gpio_set_level(pulse.pin, 0);
    }
}

static void pwr_rst_trigger(gpio_num_t pin, uint32_t ms)
{
    if (!pwr_rst_queue) return;
    pwr_pulse_t pulse = { .pin = pin, .ms = ms };
    if (xQueueSend(pwr_rst_queue, &pulse, 0) != pdTRUE)
        ESP_LOGW(TAG, "pwr_rst queue full, dropped pin %d", pin);
}

/* ── relay 地址：NVS 优先、编译期默认兜底（换地址不用重刷固件） ──
 *
 * relay_config 命令写入 NVS("wifi"/"relay_uri") 后重启，同一份固件既能连公网
 * wss:// 也能连局域网 ws://。配网页也提供这个字段，作为写错地址后的兜底入口。
 */

static void load_relay_uri(char *out, size_t size)
{
    if (size == 0) return;
    out[0] = '\0';
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READONLY, &nvs) == ESP_OK) {
        size_t len = size;
        if (nvs_get_str(nvs, "relay_uri", out, &len) != ESP_OK) out[0] = '\0';
        nvs_close(nvs);
    }
    if (!out[0]) snprintf(out, size, "%s", RELAY_URI);
}

static bool relay_uri_valid(const char *u)
{
    size_t n = strlen(u);
    if (n < 10 || n >= RELAY_URI_MAX) return false;
    if (strncmp(u, "ws://", 5) != 0 && strncmp(u, "wss://", 6) != 0) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)u[i];
        if (c <= 0x20 || c == '"' || c == '\'' || c == '\\' || c == '<' || c == '>') return false;
    }
    return true;
}

/* 一段文本的报告全部发完后 → 回执给网页（网页按 ack 节流，不再盲等固定时间） */
static void send_text_ack(void)
{
    ws_send_text("{\"type\":\"text_ack\"}");
}

/* 延迟重启：不在 WS 事件回调里阻塞 600ms（原来直接 vTaskDelay 后 esp_restart） */
static void delayed_restart_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(300));   /* 让 ack 先出队发送 */
    tud_disconnect();
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
}

/* ── WS 消息处理 ── */
#define MAX_WS_TEXT 3000
/* ── WS 命令处理：表驱动（每条命令一个 handler，新命令只需在 CMDS 里加一行） ── */
static void cmd_register_ack(cJSON *root)
{
    (void)root;
    ESP_LOGI(TAG, "Registered with server");
}

static void cmd_hid_key(cJSON *root)
{
    cJSON *k = cJSON_GetObjectItem(root, "key");
    if (k && k->valuestring && !usb_hid_press_name(k->valuestring)) {
        ESP_LOGW(TAG, "hid_key rejected: %.20s", k->valuestring);
        ws_send_text("{\"type\":\"key_rejected\"}");   /* 队列满/未知键：回执给网页，便于发现丢键 */
    }
}

static void cmd_hid_uac(cJSON *root)
{
    (void)root;
    usb_hid_uac_auth();
}

static void cmd_text(cJSON *root)
{
    /* 汉字等任意文本：经第 3 个 vendor HID 接口送给本机 helper，由它 SendInput(UNICODE) */
    cJSON *txt = cJSON_GetObjectItem(root, "text");
    if (txt && txt->valuestring) usb_hid_send_text(txt->valuestring);
}

static void cmd_hid_mouse(cJSON *root)
{
    cJSON *btn = cJSON_GetObjectItem(root, "btn");
    cJSON *x = cJSON_GetObjectItem(root, "x");
    cJSON *y = cJSON_GetObjectItem(root, "y");
    cJSON *w = cJSON_GetObjectItem(root, "w");
    cJSON *hold = cJSON_GetObjectItem(root, "hold");
    int ix = x ? x->valueint : 0;
    int iy = y ? y->valueint : 0;
    int iw = w ? w->valueint : 0;
    int ih = hold ? hold->valueint : 0;
    /* 钳制到 int8 有效范围，防异常值截断成负方向 */
    if (ix > 127) ix = 127;
    if (ix < -127) ix = -127;
    if (iy > 127) iy = 127;
    if (iy < -127) iy = -127;
    if (iw > 127) iw = 127;
    if (iw < -127) iw = -127;
    if (ih < 0 || ih > 2) ih = 0;   /* 只认 0=普通 / 1=按住 / 2=释放 */
    usb_hid_mouse_report(btn ? btn->valueint : 0, (int8_t)ix, (int8_t)iy, (int8_t)iw, (uint8_t)ih);
}

static void cmd_ota(cJSON *root)
{
    cJSON *u = cJSON_GetObjectItem(root, "url");
    if (u && u->valuestring && strlen(u->valuestring) < 512 && ota_start(u->valuestring))
        ws_send_text("{\"type\":\"ota\",\"status\":\"started\"}");
}

static void cmd_pwr(cJSON *root)
{
    (void)root;
    ESP_LOGW(TAG, "Power button trigger");
    ws_send_text("{\"type\":\"pwr_ack\",\"status\":\"ok\"}");
    pwr_rst_trigger(PWR_GPIO, PWR_HOLD_MS);
}

static void cmd_rst(cJSON *root)
{
    (void)root;
    ESP_LOGW(TAG, "Reset button trigger");
    ws_send_text("{\"type\":\"rst_ack\",\"status\":\"ok\"}");
    pwr_rst_trigger(RST_GPIO, RST_HOLD_MS);
}

static void cmd_shutdown(cJSON *root)
{
    (void)root;
    ESP_LOGW(TAG, "Force shutdown (hold PWR %dms)", PWR_FORCE_MS);
    ws_send_text("{\"type\":\"shutdown_ack\",\"status\":\"ok\"}");
    pwr_rst_trigger(PWR_GPIO, PWR_FORCE_MS);
}

static void cmd_wifi_config(cJSON *root)
{
    cJSON *s = cJSON_GetObjectItem(root, "ssid");
    cJSON *p = cJSON_GetObjectItem(root, "pass");
    const char *ssid = (s && s->valuestring) ? s->valuestring : "";
    const char *pass = (p && p->valuestring) ? p->valuestring : "";
    size_t sl = strlen(ssid), pl = strlen(pass);
    /* 超长/空 SSID 直接拒（旧代码 snprintf 截断后照样存 → 存进去的是残缺配置） */
    if (sl == 0 || sl > 32 || pl > 64) {
        ESP_LOGW(TAG, "wifi_config rejected: ssid_len=%d pass_len=%d", (int)sl, (int)pl);
        return;
    }
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_str(nvs, "ssid", ssid);
        nvs_set_str(nvs, "pass", pass);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    ESP_LOGW(TAG, "WiFi config updated, restarting...");
    xTaskCreate(delayed_restart_task, "restart", 2048, NULL, 5, NULL);
}

/* token 会被拼进 register JSON：不能有引号/反斜杠/控制字符，长度 < 80（send_register 的缓冲） */
static bool token_ok(const char *t)
{
    size_t n = strlen(t);
    if (n < 1 || n > 79) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)t[i];
        if (c <= 0x20 || c == '"' || c == '\\') return false;
    }
    return true;
}

static void cmd_token_config(cJSON *root)
{
    cJSON *tk = cJSON_GetObjectItem(root, "token");
    const char *t = (tk && tk->valuestring) ? tk->valuestring : "";
    if (!t[0]) { ws_send_text("{\"type\":\"token_ack\",\"status\":\"empty\"}"); return; }
    if (!token_ok(t)) { ws_send_text("{\"type\":\"token_ack\",\"status\":\"invalid\"}"); return; }
    nvs_handle_t nvs;
    esp_err_t err = ESP_FAIL;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) == ESP_OK) {
        err = nvs_set_str(nvs, "token", t);
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "token save failed: %s", esp_err_to_name(err));
        ws_send_text("{\"type\":\"token_ack\",\"status\":\"save_failed\"}");
        return;
    }
    ESP_LOGW(TAG, "token updated in NVS");
    ws_send_text("{\"type\":\"token_ack\",\"status\":\"ok\"}");
    ws_client_force_close();  /* 强制重连，用新 token 重新注册 */
}

static void cmd_relay_config(cJSON *root)
{
    cJSON *u = cJSON_GetObjectItem(root, "url");
    const char *url = (u && u->valuestring) ? u->valuestring : "";
    if (!relay_uri_valid(url)) {
        ws_send_text("{\"type\":\"relay_ack\",\"status\":\"invalid\"}");
        return;
    }
    esp_err_t err = ESP_FAIL;
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) == ESP_OK) {
        err = nvs_set_str(nvs, "relay_uri", url);
        if (err == ESP_OK) err = nvs_commit(nvs);
        nvs_close(nvs);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "relay_uri save failed: %s", esp_err_to_name(err));
        ws_send_text("{\"type\":\"relay_ack\",\"status\":\"save_failed\"}");
    } else {
        ESP_LOGW(TAG, "relay uri updated: %s, restarting...", url);
        ws_send_text("{\"type\":\"relay_ack\",\"status\":\"ok\"}");
        xTaskCreate(delayed_restart_task, "restart", 2048, NULL, 5, NULL);
    }
}

static const struct { const char *type; void (*fn)(cJSON *root); } CMDS[] = {
    {"register_ack", cmd_register_ack},
    {"hid_key", cmd_hid_key},
    {"hid_uac", cmd_hid_uac},
    {"text", cmd_text},
    {"hid_mouse", cmd_hid_mouse},
    {"ota", cmd_ota},
    {"pwr", cmd_pwr},
    {"rst", cmd_rst},
    {"shutdown", cmd_shutdown},
    {"wifi_config", cmd_wifi_config},
    {"token_config", cmd_token_config},
    {"relay_config", cmd_relay_config},
};

static void on_text(const char *msg)
{
    if (!msg) return;
    if (strlen(msg) > MAX_WS_TEXT) {
        ESP_LOGW(TAG, "oversized ws msg (%d), dropped", (int)strlen(msg));
        return;
    }
    cJSON *root = cJSON_Parse(msg);
    if (!root) { ESP_LOGW(TAG, "bad json: %.60s", msg); return; }
    cJSON *type = cJSON_GetObjectItem(root, "type");
    const char *t = (type && type->valuestring) ? type->valuestring : "";
    for (size_t i = 0; i < sizeof(CMDS) / sizeof(CMDS[0]); i++) {
        if (strcmp(t, CMDS[i].type) == 0) {
            CMDS[i].fn(root);
            cJSON_Delete(root);
            return;
        }
    }
    ESP_LOGD(TAG, "unknown ws command: %.24s", t);
    cJSON_Delete(root);
}

static void send_register(void)
{
    uint8_t mac[6];
    esp_efuse_mac_get_default(mac);
    char token[80] = "";
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READONLY, &nvs) == ESP_OK) {
        size_t len = sizeof(token);
        if (nvs_get_str(nvs, "token", token, &len) != ESP_OK) token[0] = '\0';
        nvs_close(nvs);
    }
    if (!token[0]) { ESP_LOGW(TAG, "no token in NVS, skip register"); return; }
    char reg[180];
    snprintf(reg, sizeof(reg),
             "{\"type\":\"register\",\"device\":\"esp32_%02x%02x%02x\",\"token\":\"%s\",\"channel\":0}",
             mac[3], mac[4], mac[5], token);
    ws_send_text(reg);
}

static void on_ws_connect(void)
{
    s_ws_ever_connected = true;
    send_register();
}

static void on_ws_disconnect(int close_status)
{
    ESP_LOGW(TAG, "WS disconnected (close_status=%d)", close_status);
    /* 1008 = relay 拒绝注册（token 缺失/错误/超时未注册）→ 进入配网让用户修正 */
    if (close_status == 1008 && !provisioning_is_active()) {
        ESP_LOGW(TAG, "register rejected, entering provisioning");
        s_prov_no_sta = true;
        start_provisioning();
    }
}

/* ── Main ── */
void app_main(void)
{
    ESP_LOGI(TAG, "=== esp-macro HID + remote control ===");

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    /* 主板开机/重启：输出驱动光耦，初始拉低 */
    gpio_config_t pwr_conf = {
        .intr_type = GPIO_INTR_DISABLE,
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = (1ULL << PWR_GPIO) | (1ULL << RST_GPIO),
        .pull_up_en = GPIO_PULLUP_DISABLE,
    };
    gpio_config(&pwr_conf);
    gpio_set_level(PWR_GPIO, 0);
    gpio_set_level(RST_GPIO, 0);
    pwr_rst_queue = xQueueCreate(4, sizeof(pwr_pulse_t));
    xTaskCreate(pwr_rst_task, "pwr_rst", 2048, NULL, 4, NULL);

    /* USB HID 键鼠 */
    usb_hid_init();
    usb_hid_set_text_done_cb(send_text_ack);

    /* WiFi + WS */
    wifi_init();
    if (xEventGroupWaitBits(wifi_event_group, WIFI_CONNECTED_BIT,
                            pdFALSE, pdTRUE, pdMS_TO_TICKS(30000)) == pdTRUE) {
        ESP_LOGI(TAG, "WiFi connected");
    } else {
        ESP_LOGW(TAG, "WiFi timeout, entering provisioning");
        start_provisioning();
    }

    xTaskCreate(wifi_rssi_task, "wifi_rssi", 3072, NULL, 3, NULL);

    if (!provisioning_is_active()) {
        load_relay_uri(s_relay_uri, sizeof(s_relay_uri));
        s_ws_started_ms = (uint32_t)(esp_timer_get_time() / 1000);
        ws_client_start(s_relay_uri, on_text, on_ws_disconnect, on_ws_connect);
        ws_client_set_reg_tick_cb(send_register);
        ESP_LOGI(TAG, "WS client started: %s", s_relay_uri);
    }

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
