#include "provisioning.h"
#include <string.h>
#include <ctype.h>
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

/* 页面与转义后的 SSID。httpd 默认单任务串行处理请求，用 static 避免占栈。*/
static char s_page[4096];
static char s_ssid_esc[200];
static char s_relay_esc[800];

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
".hint{margin-top:14px;font-size:12px;line-height:1.6;color:#777}"
"</style></head>"
"<body>"
"<h1>WiFi 配置</h1>"
"<form method='POST' action='/config'>"
"<label>WiFi 名称 (SSID)</label>"
"<input name='ssid' required value='%s'>"
"<label>WiFi 密码（留空 = 保持不变）</label>"
"<input name='pass' type='password' autocomplete='off' placeholder='留空保持不变'>"
"<label>Token（与服务器 RELAY_TOKEN 一致；留空 = 保持不变）</label>"
"<input name='token' type='password' autocomplete='off' placeholder='留空保持不变'>"
"<label>Relay 地址（留空 = 保持原值；没存过就用固件默认）</label>"
"<input name='relay' value='%s' placeholder='wss://域名/macro/ 或 ws://192.168.1.100:8766/'>"
"<button type='submit'>保存并连接</button>"
"</form>"
"<p class='hint'>首次配置必须填 Token。密码与 Token 不会回显（避免热点上的人读走），"
"只改其中一项时，其余留空即可保留原值。Relay 地址写错会导致设备连不上中继，"
"此时仍可回到本页面改回来。</p>"
"</body></html>";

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

/* 读 NVS 字符串到调用者给的缓冲区。
 *
 * 旧实现 return 同一个 `static char buf[80]`，而 root_get_handler 是
 * snprintf(page, TMPL, f(ssid), f(pass), f(token)) —— 三个参数指向同一块内存，
 * 于是页面上三个输入框都显示"最后写入的那个值"（实测全是 relay token）。
 */
static void nvs_read_str(const char *ns, const char *key, char *dst, size_t size, const char *dflt)
{
    if (size == 0) return;
    dst[0] = '\0';
    nvs_handle_t nvs;
    if (nvs_open(ns, NVS_READONLY, &nvs) == ESP_OK) {
        size_t len = size;
        if (nvs_get_str(nvs, key, dst, &len) != ESP_OK) dst[0] = '\0';
        nvs_close(nvs);
    }
    if (!dst[0] && dflt && dflt[0]) {
        strncpy(dst, dflt, size - 1);
        dst[size - 1] = '\0';
    }
}

/* 写进 value='...' 前转义：SSID/密码里出现 ' & < > " 会把属性截断甚至注入 HTML */
static void html_attr_escape(const char *src, char *dst, size_t size)
{
    static const struct { char ch; const char *rep; } MAP[] = {
        {'&', "&amp;"}, {'\'', "&#39;"}, {'"', "&quot;"}, {'<', "&lt;"}, {'>', "&gt;"},
    };
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 6 < size; i++) {
        const char *rep = NULL;
        for (size_t k = 0; k < sizeof(MAP) / sizeof(MAP[0]); k++) {
            if (MAP[k].ch == src[i]) { rep = MAP[k].rep; break; }
        }
        if (rep) {
            size_t n = strlen(rep);
            memcpy(dst + j, rep, n);
            j += n;
        } else {
            dst[j++] = src[i];
        }
    }
    dst[j] = '\0';
}

static esp_err_t root_get_handler(httpd_req_t *req)
{
    /* 只回显 SSID 与 relay 地址；密码和 Token 不回显（开放热点上谁都能看页面源码） */
    char ssid[33] = {0}, relay[128] = {0};
    nvs_read_str("wifi", "ssid", ssid, sizeof(ssid), "");
    nvs_read_str("wifi", "relay_uri", relay, sizeof(relay), "");
    html_attr_escape(ssid, s_ssid_esc, sizeof(s_ssid_esc));
    html_attr_escape(relay, s_relay_esc, sizeof(s_relay_esc));

    snprintf(s_page, sizeof(s_page), PAGE_TMPL, s_ssid_esc, s_relay_esc);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, s_page, strlen(s_page));
    return ESP_OK;
}

/* 从 application/x-www-form-urlencoded 里取字段：按 & 分段、按第一个 '=' 拆，
 * 比 strstr("pass=") 稳（值里出现同名子串不会误命中）。 */
static void form_get(const char *body, const char *key, char *out, size_t size)
{
    size_t klen = strlen(key);
    const char *p = body;
    out[0] = '\0';
    while (p && *p) {
        const char *amp = strchr(p, '&');
        size_t seg = amp ? (size_t)(amp - p) : strlen(p);
        if (seg > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *v = p + klen + 1;
            size_t n = seg - klen - 1;
            if (n >= size) n = size - 1;
            memcpy(out, v, n);
            out[n] = '\0';
            url_decode(out);
            return;
        }
        p = amp ? amp + 1 : NULL;
    }
}

static esp_err_t send_msg(httpd_req_t *req, const char *status, const char *msg)
{
    static char page[640];
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    snprintf(page, sizeof(page),
             "<!DOCTYPE html><html><head><meta charset='UTF-8'>"
             "<meta name='viewport' content='width=device-width'></head>"
             "<body style='font-family:sans-serif;background:#111;color:#eee;padding:20px'>"
             "<h2>%s</h2><p><a style='color:#4AF626' href='/'>返回重新填写</a></p></body></html>",
             msg);
    httpd_resp_send(req, page, strlen(page));
    return ESP_OK;
}

/* 提交时校验。AP 模式下设备没网，问不了 relay，只能做格式校验。 */
static const char *token_problem(const char *t)
{
    size_t n = strlen(t);
    if (n < 32 || n > 80)
        return "Token 长度不对：应为 32~80 个字符（relay 的 RELAY_TOKEN 是 64 位十六进制）";
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)t[i];
        if (!isalnum(c) && c != '.' && c != '_' && c != '-' && c != '~' && c != '+')
            return "Token 含非法字符：只允许字母、数字和 . _ - ~ +";
    }
    return NULL;
}

static const char *pass_problem(const char *p)
{
    size_t n = strlen(p);
    if (n == 0) return NULL;                 /* 留空 = 保持原密码 */
    if (n >= 8 && n <= 63) return NULL;      /* WPA2 PSK 口令 */
    if (n == 64) {                           /* 64 位十六进制 = 原始 PSK */
        for (size_t i = 0; i < n; i++)
            if (!isxdigit((unsigned char)p[i]))
                return "WiFi 密码应为 8~63 个字符（或 64 位十六进制 PSK）";
        return NULL;
    }
    return "WiFi 密码应为 8~63 个字符（或 64 位十六进制 PSK）";
}

static const char *relay_problem(const char *u)
{
    size_t n = strlen(u);
    if (n < 10 || n > 127) return "Relay 地址长度不对（10~127 个字符）";
    if (strncmp(u, "ws://", 5) != 0 && strncmp(u, "wss://", 6) != 0)
        return "Relay 地址必须以 ws:// 或 wss:// 开头";
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)u[i];
        if (c <= 0x20 || c == '\'' || c == '"' || c == '\\' || c == '<' || c == '>')
            return "Relay 地址含非法字符（不能有空格/引号/尖括号）";
    }
    return NULL;
}

static esp_err_t config_post_handler(httpd_req_t *req)
{
    static char body[1024];
    int total = 0;
    while (total < (int)sizeof(body) - 1) {
        int r = httpd_req_recv(req, body + total, sizeof(body) - 1 - total);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) break;
        total += r;
    }
    body[total] = '\0';
    if (total <= 0) return send_msg(req, "400 Bad Request", "请求体为空");

    char ssid[128] = {0}, pass[128] = {0}, token[128] = {0}, relay[160] = {0};   /* relay 上限 127，留余量避免截断后仍通过校验 */
    form_get(body, "ssid", ssid, sizeof(ssid));
    form_get(body, "pass", pass, sizeof(pass));
    form_get(body, "token", token, sizeof(token));
    form_get(body, "relay", relay, sizeof(relay));

    /* 留空 = 保持 NVS 里的旧值（页面已不再回显密码/Token） */
    char cur[128];
    if (!ssid[0]) {
        nvs_read_str("wifi", "ssid", cur, sizeof(cur), "");
        if (!cur[0]) return send_msg(req, "400 Bad Request", "WiFi 名称不能为空");
        snprintf(ssid, sizeof(ssid), "%s", cur);
    }
    if (!pass[0]) {
        nvs_read_str("wifi", "pass", cur, sizeof(cur), "");
        snprintf(pass, sizeof(pass), "%s", cur);
    }
    if (!token[0]) {
        nvs_read_str("wifi", "token", cur, sizeof(cur), "");
        if (!cur[0]) return send_msg(req, "400 Bad Request", "首次配置必须填写 Token");
        snprintf(token, sizeof(token), "%s", cur);
    }

    if (strlen(ssid) > 32) return send_msg(req, "400 Bad Request", "WiFi 名称太长：最多 32 字节");
    const char *bad = pass_problem(pass);
    if (bad) return send_msg(req, "400 Bad Request", bad);
    bad = token_problem(token);
    if (bad) return send_msg(req, "400 Bad Request", bad);
    if (relay[0]) {                        /* 留空 = 不动 NVS 里的 relay_uri */
        bad = relay_problem(relay);
        if (bad) return send_msg(req, "400 Bad Request", bad);
    }

    nvs_handle_t nvs;
    if (nvs_open("wifi", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_str(nvs, "ssid", ssid);
        nvs_set_str(nvs, "pass", pass);
        nvs_set_str(nvs, "token", token);
        if (relay[0]) nvs_set_str(nvs, "relay_uri", relay);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    static const char ok[] = "<html><head><meta charset='UTF-8'></head>"
                             "<body><h1>OK, rebooting...</h1></body></html>";
    httpd_resp_set_type(req, "text/html; charset=utf-8");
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
