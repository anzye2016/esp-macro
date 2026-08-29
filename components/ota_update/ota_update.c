#include "ota_update.h"
#include "ws_client.h"
#include <string.h>
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "tusb.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "OTA";
static volatile bool s_ota_running = false;

static void ota_do(const char *url)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 30000,
        .keep_alive_enable = false,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) { ws_send_text("{\"type\":\"ota\",\"status\":\"init_failed\"}"); return; }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) { ws_send_text("{\"type\":\"ota\",\"status\":\"connect_failed\"}"); goto cleanup; }

    /* 先解析响应头(触发状态码就绪)，再校验 status；顺序颠倒会拿到 HTTP 0 */
    int64_t content_len = esp_http_client_fetch_headers(client);
    bool chunked = (content_len < 0);

    int status = esp_http_client_get_status_code(client);
    if (status != 200) {
        ws_send_text("{\"type\":\"ota\",\"status\":\"http_error\"}");
        ESP_LOGE(TAG, "HTTP %d (not 200), abort", status);
        goto cleanup;
    }

    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);
    if (!update_part) { ws_send_text("{\"type\":\"ota\",\"status\":\"no_partition\"}"); goto cleanup; }
    ESP_LOGI(TAG, "Downloading %s bytes to %s@0x%x",
             chunked ? "(chunked)" : "?", update_part->label, (unsigned)update_part->address);

    esp_ota_handle_t ota_handle;
    /* chunked/未知大小: image_size 传 0 走流式写；有确定长度则预分配校验 */
    err = esp_ota_begin(update_part, chunked ? 0 : content_len, &ota_handle);
    if (err != ESP_OK) { ws_send_text("{\"type\":\"ota\",\"status\":\"begin_failed\"}"); ESP_LOGE(TAG, "begin failed: %s", esp_err_to_name(err)); goto cleanup; }

    char buf[1024];
    int total = 0, last_pct = -1;
    while (1) {
        int n = esp_http_client_read(client, buf, sizeof(buf));
        if (n < 0) { esp_ota_abort(ota_handle); ws_send_text("{\"type\":\"ota\",\"status\":\"read_error\"}"); ESP_LOGE(TAG, "read error: %d", n); goto cleanup; }
        if (n == 0) break;
        err = esp_ota_write(ota_handle, buf, n);
        if (err != ESP_OK) { esp_ota_abort(ota_handle); ws_send_text("{\"type\":\"ota\",\"status\":\"write_failed\"}"); ESP_LOGE(TAG, "write failed at %d: %s", total, esp_err_to_name(err)); goto cleanup; }
        total += n;
        if (!chunked) {
            int64_t pct64 = (int64_t)total * 100 / content_len;
            int pct = (int)pct64;
            if (pct != last_pct && (pct % 10 == 0 || pct == 100)) {
                last_pct = pct;
                char msg[64];
                snprintf(msg, sizeof(msg), "{\"type\":\"ota\",\"status\":\"progress\",\"pct\":%d}", pct);
                ws_send_text(msg);
                ESP_LOGI(TAG, "OTA %d%%", pct);
            }
        }
    }
    ESP_LOGI(TAG, "Downloaded %d bytes", total);

    if (!chunked && total != content_len) {
        esp_ota_abort(ota_handle);
        ws_send_text("{\"type\":\"ota\",\"status\":\"size_mismatch\"}");
        ESP_LOGE(TAG, "size mismatch: got %d, expected %lld", total, (long long)content_len);
        goto cleanup;
    }

    err = esp_ota_end(ota_handle);
    if (err != ESP_OK) { ws_send_text("{\"type\":\"ota\",\"status\":\"end_failed\"}"); ESP_LOGE(TAG, "end failed: %s", esp_err_to_name(err)); goto cleanup; }

    err = esp_ota_set_boot_partition(update_part);
    if (err != ESP_OK) { ws_send_text("{\"type\":\"ota\",\"status\":\"set_boot_failed\"}"); ESP_LOGE(TAG, "set boot failed: %s", esp_err_to_name(err)); goto cleanup; }

    ws_send_text("{\"type\":\"ota\",\"status\":\"success\",\"pct\":100}");
    ESP_LOGW(TAG, "OTA success, rebooting...");
    esp_http_client_cleanup(client);
    s_ota_running = false;
    vTaskDelay(pdMS_TO_TICKS(300));
    tud_disconnect();
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
    return;

cleanup:
    if (client) esp_http_client_cleanup(client);
    s_ota_running = false;
}

static void ota_task(void *arg)
{
    ota_do((const char *)arg);
    free(arg);
    vTaskDelete(NULL);
}

bool ota_start(const char *url)
{
    if (s_ota_running) return false;
    if (!url || !*url) return false;
    char *url_copy = strdup(url);
    if (!url_copy) return false;
    s_ota_running = true;
    if (xTaskCreate(ota_task, "ota", 16384, url_copy, 3, NULL) != pdTRUE) {
        free(url_copy); s_ota_running = false; return false;
    }
    return true;
}

bool ota_is_running(void)
{
    return s_ota_running;
}
