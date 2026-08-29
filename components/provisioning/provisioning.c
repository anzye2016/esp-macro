#include "provisioning.h"
#include <string.h>
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_http_server.h"
#include "nvs_flash.h"
#include "esp_mac.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "PROV";
static httpd_handle_t s_server = NULL;
static bool s_active = false;
static TaskHandle_t s_dns_task = NULL;

static const char PAGE_TMPL[] =
"<!DOCTYPE html>"
"<html><head><meta charset='UTF-8'><meta name='viewport' content='width=device-width'>"
"<title>ESP32 Setup</title>"
"<style>"
"*{box-sizing:border-box;margin:0;padding:0}"
"body{font-family:-apple-system,sans-serif;background:#111;color:#eee;padding:20px}"
"h1{font-size:18px;margin-bottom:16px}"
"label{display:block;margin:10px 0 4px;font-size:13px;color:#999}"
"input{width:100%%;padding:10px;background:#222;border:1px solid #444;color:#eee;font-size:15px;border-radius:4px}"
"button{width:100%%;padding:12px;margin-top:16px;background:#4AF626;color:#000;border:none;font-size:15px;font-weight:bold;border-radius:4px;cursor:pointer}"
"</style></head>"
"<body>"
"<h1>WiFi 配置</h1>"
"<form method='POST' action='/config'>"
"<label>WiFi 名称 (SSID)</label>"
"<input name='ssid' required value='%s'>"
"<label>密码</label>"
"<input name='pass' type='password' value='%s'>"
"<label>Token（与服务器 RELAY_TOKEN 一致）</label>"
"<input name='token' type='password' required value='%s'>"
"<button type='submit'>保存并连接</button>"
"</form></body></html>";

static void url_decode(char *s)
{
    char *d = s;
    while (*s) {
        if (*s == '+') { *d++ = ' '; s++; }
        else if (*s == '%' && s[1] && s[2]) {
            int hi = s[1] >= 'a' ? s[1] - 'a' + 10 : s[1] >= 'A' ? s[1] - 'A' + 10 : s[1] - '0';
            int lo = s[2] >= 'a' ? s[2] - 'a' + 10 : s[2] >= 'A' ? s[2] - 'A' + 10 : s[2] - '0';
            *d++ = (char)((hi << 4) | lo); s += 3;
        } else { *d++ = *s++; }
    }
    *d = 0;
}

static const char *nvs_get_str_or(const char *ns, const char *key, const char *dflt)
{
    static char buf[80];
    buf[0] = '\0';
    nvs_handle_t nvs;
    if (nvs_open(ns, NVS_READONLY, &nvs) == ESP_OK) {
        size_t len = sizeof(buf);
        if (nvs_get_str(nvs, key, buf, &len) != ESP_OK) buf[0] = '\0';
        nvs_close(nvs);
    }
    return buf[0] ? buf : dflt;
}

static esp_err_t root_get_handler(httpd_req_t *req)
{
    /* 预填 NVS 已有的 ssid/pass/token，方便仅修正 token 时不必重输 */
    char page[1600];
    snprintf(page, sizeof(page), PAGE_TMPL,
             nvs_get_str_or("wifi", "ssid", ""),
             nvs_get_str_or("wifi", "pass", ""),
             nvs_get_str_or("wifi", "token", ""));
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, page, strlen(page));
    return ESP_OK;
}

static esp_err_t config_post_handler(httpd_req_t *req)
{
    char buf[512] = {0};
    int ret = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (ret <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request");
        return ESP_FAIL;
    }
    buf[ret] = 0;
    char ssid[33] = {0}, pass[65] = {0}, token[80] = {0};
    const char *s = strstr(buf, "ssid=");
    const char *p = strstr(buf, "pass=");
    const char *tk = strstr(buf, "token=");
    if (s) {
        s += 5;
        const char *e = strchr(s, '&');
        size_t n = e ? (size_t)(e - s) : strlen(s);
        if (n >= sizeof(ssid)) n = sizeof(ssid) - 1;
        memcpy(ssid, s, n);
        url_decode(ssid);
    }
    if (p) {
        p += 5;
        const char *e = strchr(p, '&');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n >= sizeof(pass)) n = sizeof(pass) - 1;
        memcpy(pass, p, n);
        url_decode(pass);
    }
    if (tk) {
        tk += 6;
        size_t n = strlen(tk);
        if (n >= sizeof(token)) n = sizeof(token) - 1;
        memcpy(token, tk, n);
        url_decode(token);
    }
    if (!ssid[0]) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ssid required");
        return ESP_FAIL;
    }
    if (!token[0]) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "token required");
        return ESP_FAIL;
    }
    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_str(nvs, "ssid", ssid);
        nvs_set_str(nvs, "pass", pass);
        nvs_set_str(nvs, "token", token);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    const char *ok = "<html><body><h1>OK, rebooting...</h1></body></html>";
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, ok, strlen(ok));
    ESP_LOGW(TAG, "WiFi config saved, rebooting");
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
    return ESP_OK;
}

static void dns_task(void *arg)
{
    struct sockaddr_in addr;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { ESP_LOGE(TAG, "dns socket failed"); vTaskDelete(NULL); return; }
    addr.sin_family = AF_INET;
    addr.sin_port = htons(53);
    addr.sin_addr.s_addr = INADDR_ANY;
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd); vTaskDelete(NULL); return;
    }
    uint8_t buf[512];
    while (s_active) {
        struct sockaddr_in client;
        socklen_t clen = sizeof(client);
        int n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&client, &clen);
        if (n < 12 || n > 511) continue;
        if ((buf[2] & 0x80)) continue;
        buf[2] |= 0x80;
        buf[3] |= 0x80;
        int qcount = (buf[4] << 8) | buf[5];
        if (qcount != 1) continue;   /* 只处理单查询，避免多 question 应答逻辑错误 */
        buf[6] = 0; buf[7] = 1;
        uint8_t *end = buf + n;
        for (int i = 0; i < qcount; i++) {
            uint8_t *p = buf + 12;
            /* 解析 qname：逐 label 前进，严格防越界（label 长度 +1 跳转 <= end） */
            while (p < end && *p) {
                size_t l = *p;
                if ((size_t)(end - p) < l + 1) break;
                p += l + 1;
            }
            if (p >= end || p + 4 > end) break;   /* 至少还需 4 字节 QTYPE/QCLASS */
            p += 4;
            if (p >= buf + sizeof(buf) - 16) break;
            *p++ = 0xC0; *p++ = 12;
            *p++ = 0; *p++ = 1;
            *p++ = 0; *p++ = 1;
            uint32_t ttl = htonl(60);
            memcpy(p, &ttl, 4); p += 4;
            *p++ = 0; *p++ = 4;
            uint32_t ip = htonl(0xC0A80401);
            memcpy(p, &ip, 4); p += 4;
            sendto(fd, buf, p - buf, 0, (struct sockaddr *)&client, sizeof(client));
        }
    }
    close(fd);
    vTaskDelete(NULL);
}

void start_provisioning(void)
{
    if (s_active) return;
    ESP_LOGW(TAG, "Starting provisioning AP");

    esp_netif_t *ap_netif = esp_netif_create_default_wifi_ap();
    esp_netif_ip_info_t ip = {
        .ip = { .addr = ESP_IP4TOADDR(192,168,4,1) },
        .gw = { .addr = ESP_IP4TOADDR(192,168,4,1) },
        .netmask = { .addr = ESP_IP4TOADDR(255,255,255,0) },
    };
    esp_netif_dhcps_stop(ap_netif);
    esp_netif_set_ip_info(ap_netif, &ip);
    esp_netif_dhcps_start(ap_netif);

    uint8_t mac[6];
    esp_efuse_mac_get_default(mac);
    char ssid[32];
    snprintf(ssid, sizeof(ssid), "ESP32-Setup-%02X%02X", mac[4], mac[5]);

    wifi_config_t wifi_ap_cfg = {
        .ap = {
            .ssid_len = 0,
            .channel = 1,
            .max_connection = 4,
            .authmode = WIFI_AUTH_OPEN,
        },
    };
    strncpy((char *)wifi_ap_cfg.ap.ssid, ssid, sizeof(wifi_ap_cfg.ap.ssid));

    esp_wifi_stop();
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    s_active = true;

    xTaskCreate(dns_task, "dns", 4096, NULL, 3, &s_dns_task);

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 80;
    cfg.max_uri_handlers = 4;
    if (httpd_start(&s_server, &cfg) == ESP_OK) {
        httpd_uri_t root = { .uri = "/", .method = HTTP_GET, .handler = root_get_handler };
        httpd_uri_t conf = { .uri = "/config", .method = HTTP_POST, .handler = config_post_handler };
        httpd_register_uri_handler(s_server, &root);
        httpd_register_uri_handler(s_server, &conf);
        ESP_LOGI(TAG, "HTTP server started on 192.168.4.1");
    }
}

void stop_provisioning(void)
{
    s_active = false;
    if (s_server) { httpd_stop(s_server); s_server = NULL; }
    if (s_dns_task) { vTaskDelete(s_dns_task); s_dns_task = NULL; }
}

bool provisioning_is_active(void)
{
    return s_active;
}
