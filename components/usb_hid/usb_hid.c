#include "usb_hid.h"
#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "tinyusb.h"
#include "class/hid/hid_device.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

static const char *TAG = "HID";
static QueueHandle_t input_queue = NULL;    /* 键 / 文本 / UAC 共用一条有序队列 */
static QueueHandle_t mouse_queue = NULL;
static void (*s_text_done)(void) = NULL;    /* 一段文本的报告发完后回调（main 里发 text_ack） */

/* 键盘:只有"一次性按键"(按下 -> 50ms -> 释放,固件内部自己走完)。
 *
 * **故意没有 hold(按下/松开)字段** —— 键盘卡住比鼠标卡住危险得多:
 *   - 卡住的字母会在桌面/游戏里无限重复;
 *   - 卡住的 Ctrl/Shift 会让之后每一次操作都被修饰(Ctrl+点击、Ctrl+W 关窗口)。
 *   而且 PC 侧救不回来:DeskBeam 只知道自己按过哪些键、不知道 ESP 按过什么,
 *   只能去物理键盘上按一下那个键才行。
 *
 * 松开会丢的场景全是日常:浏览器被杀 / WiFi 断 / 中继重启 / ESP 重启 / 手机息屏。
 * 所以 hold 型按键(方向键、空格、SHIFT、CTRL)一律走 DeskBeam 的
 * key_down/key_up(它有三层释放:pagehide、切页、WS 断开时服务端补 key_up),
 * ESP 只负责单发键 —— 而单发键按完由固件自己释放,结构上不可能卡住。
 *
 * 将来若一定要给键盘加 hold,**必须三层齐全,缺一不可**:
 *   1) 固件:死手开关 —— 超过 ~1.5s 没收到"继续按住"的刷新就自动释放;
 *   2) relay:记录每台设备当前按住的键,浏览器断开时补发 key_up
 *      (照 relay.py 里 _release_holds 处理鼠标 hold 的做法);
 *   3) 客户端:pagehide / visibilitychange / 切页时释放。
 *   只做一层等于给自己埋雷。
 */
typedef struct { uint8_t btn; int8_t x; int8_t y; int8_t w; uint8_t hold; } mouse_msg_t;

/* 键盘 / 文本 / UAC 统一走 input_queue，由单个任务按序消费：
 * 同一串里「键」与「文本」的先后由固件保证，不会再被两个独立任务交错。
 * kind: 0=键(mod,key)  1=UAC(左+回车)  2=文本(text 堆内存) */
enum { IN_KEY = 0, IN_UAC = 1, IN_TEXT = 2 };
typedef struct { uint8_t kind; uint8_t mod; uint8_t key; char *text; } input_msg_t;

#define TUSB_DESC_TOTAL_LEN  (TUD_CONFIG_DESC_LEN + TUD_HID_DESC_LEN * 3)

static const uint8_t kbd_report_desc[] = {
    TUD_HID_REPORT_DESC_KEYBOARD()
};

static const uint8_t mouse_report_desc[] = {
    TUD_HID_REPORT_DESC_MOUSE()
};

/* 第三个 HID 接口：vendor-defined（usage page 0xFF00），64 字节 IN 报告。
 * 用途：把 UTF-8 文本送给目标机上的本机 helper，由它用 SendInput(UNICODE) 精确打汉字。
 * 报告格式：[0]=flags(bit0=start,bit1=end) [1]=seq [2]=len(<=61) [3..] = UTF-8 字节
 * 由本机 helper 打开该接口用 ReadFile 读取；Windows 的 HID 类驱动自动绑定，无需装驱动。 */
static const uint8_t txt_report_desc[] = {
    0x06, 0x00, 0xFF,   // Usage Page (Vendor Defined 0xFF00)
    0x09, 0x01,         // Usage (0x01)
    0xA1, 0x01,         // Collection (Application)
    0x15, 0x00,         //   Logical Minimum (0)
    0x26, 0xFF, 0x00,   //   Logical Maximum (255)
    0x75, 0x08,         //   Report Size (8)
    0x95, 0x40,         //   Report Count (64)
    0x09, 0x02,         //   Usage (0x02)
    0x81, 0x02,         //   Input (Data,Var,Abs)
    0xC0,               // End Collection
};

static const char *hid_string_descriptor[] = {
    (char[]){0x09, 0x04},
    "ESP32",
    "ESP32 KBD + MOUSE",
    "123456",
};

static const uint8_t hid_configuration_descriptor[] = {
    TUD_CONFIG_DESCRIPTOR(1, 3, 0, TUSB_DESC_TOTAL_LEN, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    TUD_HID_DESCRIPTOR(0, 0, HID_ITF_PROTOCOL_KEYBOARD, sizeof(kbd_report_desc), 0x81, 16, 10),
    /* 鼠标端点 1ms 轮询（原来是 10ms）：触摸板整批移动时不必等 10ms 才能发下一条 */
    TUD_HID_DESCRIPTOR(1, 0, false, sizeof(mouse_report_desc), 0x82, 8, 1),
    /* 文本接口 */
    TUD_HID_DESCRIPTOR(2, 0, false, sizeof(txt_report_desc), 0x83, 64, 1),
};

uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance)
{
    if (instance == 0) return kbd_report_desc;
    if (instance == 1) return mouse_report_desc;
    return txt_report_desc;
}

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type, uint8_t *buffer, uint16_t reqlen)
{
    return 0;
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t report_id, hid_report_type_t report_type, uint8_t const *buffer, uint16_t bufsize)
{
}

static void tusb_device_task(void *arg)
{
    while (1) { tud_task(); }
}

/* 主机睡眠挂起时发 resume 并等待总线恢复，避免唤醒瞬间报告丢失 */
static void wake_host(void)
{
    if (!tud_suspended()) return;
    tud_remote_wakeup();
    for (int i = 0; i < 50; i++) {
        if (!tud_suspended()) break;
        vTaskDelay(1);   /* 1 tick=10ms；pdMS_TO_TICKS(1) 在 HZ=100 下是 0 */
    }
}

/* 键盘报告：发送失败(端点忙)时重试直到成功，保证按下/释放都送达
 *
 * !! vTaskDelay(pdMS_TO_TICKS(1)) 在 CONFIG_FREERTOS_HZ=100 时 == vTaskDelay(0) ==
 *    只是 yield，几乎不花时间 → 100 次重试瞬间耗完、端点还在 busy 就放弃 → 偶发丢键。
 *    这里改成真等 1 tick（10ms）。 */
static void kbd_report(uint8_t mod, const uint8_t *keys)
{
    int tries = 0;
    while (!tud_hid_n_keyboard_report(0, 0, mod, keys)) {
        if (++tries > 100) { ESP_LOGW(TAG, "kbd report drop (busy)"); return; }
        vTaskDelay(1);
    }
}

/* 鼠标报告：发送失败(端点忙)时重试直到成功 */
static void mouse_report(uint8_t btn, int8_t x, int8_t y, int8_t w)
{
    int tries = 0;
    while (!tud_hid_n_mouse_report(1, 0, btn, x, y, w, 0)) {
        if (++tries > 100) { ESP_LOGW(TAG, "mouse report drop (busy)"); return; }
        vTaskDelay(1);
    }
}

static uint8_t name_to_keycode(const char *name)
{
    if (!name || !*name) return 0;
    static const struct { const char *n; uint8_t c; } map[] = {
        {"0",HID_KEY_0},{"1",HID_KEY_1},{"2",HID_KEY_2},{"3",HID_KEY_3},
        {"4",HID_KEY_4},{"5",HID_KEY_5},{"6",HID_KEY_6},{"7",HID_KEY_7},
        {"8",HID_KEY_8},{"9",HID_KEY_9},
        {"-",HID_KEY_MINUS},{"=",HID_KEY_EQUAL},{"[",HID_KEY_BRACKET_LEFT},
        {"]",HID_KEY_BRACKET_RIGHT},{"\\",HID_KEY_BACKSLASH},{";",HID_KEY_SEMICOLON},
        {"'",HID_KEY_APOSTROPHE},{",",HID_KEY_COMMA},{"." ,HID_KEY_PERIOD},
        {"/",HID_KEY_SLASH},{"`",HID_KEY_GRAVE},
        {"left",HID_KEY_ARROW_LEFT},{"right",HID_KEY_ARROW_RIGHT},
        {"up",HID_KEY_ARROW_UP},{"down",HID_KEY_ARROW_DOWN},
        {"enter",HID_KEY_ENTER},{"esc",HID_KEY_ESCAPE},
        {"backspace",HID_KEY_BACKSPACE},{"tab",HID_KEY_TAB},{"space",HID_KEY_SPACE},
        {"del",HID_KEY_DELETE},{"capslock",HID_KEY_CAPS_LOCK},{"caps",HID_KEY_CAPS_LOCK},
        {"home",HID_KEY_HOME},{"end",HID_KEY_END},
        {"pgup",HID_KEY_PAGE_UP},{"pgdn",HID_KEY_PAGE_DOWN},
        {"pageup",HID_KEY_PAGE_UP},{"pagedown",HID_KEY_PAGE_DOWN},
        {"insert",HID_KEY_INSERT},{"menu",HID_KEY_MENU},
        {"f1",HID_KEY_F1},{"f2",HID_KEY_F2},{"f3",HID_KEY_F3},{"f4",HID_KEY_F4},
        {"f5",HID_KEY_F5},{"f6",HID_KEY_F6},{"f7",HID_KEY_F7},{"f8",HID_KEY_F8},
        {"f9",HID_KEY_F9},{"f10",HID_KEY_F10},{"f11",HID_KEY_F11},{"f12",HID_KEY_F12},
        {"f13",HID_KEY_F13},{"f14",HID_KEY_F14},{"f15",HID_KEY_F15},{"f16",HID_KEY_F16},
        {"f17",HID_KEY_F17},{"f18",HID_KEY_F18},{"f19",HID_KEY_F19},{"f20",HID_KEY_F20},
        {"f21",HID_KEY_F21},{"f22",HID_KEY_F22},{"f23",HID_KEY_F23},{"f24",HID_KEY_F24},
    };
    for (int i = 0; i < sizeof(map)/sizeof(map[0]); i++) {
        if (strcmp(name, map[i].n) == 0) return map[i].c;
    }
    /* 单字符 a-z 才按字母映射；多字符未命中返回 0（避免 pgup→p 之类误映射） */
    if (name[1] == '\0' && *name >= 'a' && *name <= 'z') return 0x04 + (*name - 'a');
    return 0;
}

/* 键 / UAC / 文本 的唯一消费者：严格按入队顺序执行 */
static void input_task(void *arg)
{
    input_msg_t m;
    uint8_t zero[6] = {0};
    while (1) {
        if (xQueueReceive(input_queue, &m, portMAX_DELAY) != pdTRUE) continue;
        if (m.kind == IN_TEXT) {
            /* 文本：按 60 字节一片切成 64 字节 vendor HID 报告（flags/seq/len/payload）。
             * helper 侧按 start…end 拼接后 UTF-8 解码，再用 SendInput(UNICODE) 精确输出。 */
            char *s = m.text;
            if (s && *s && tud_mounted()) {
                wake_host();
                size_t n = strlen(s), off = 0;
                uint8_t seq = 0;
                while (off < n) {
                    size_t c = n - off;
                    if (c > 60) c = 60;
                    uint8_t buf[64];
                    memset(buf, 0, sizeof(buf));
                    buf[0] = (uint8_t)((off == 0 ? 0x01 : 0) | (off + c >= n ? 0x02 : 0));
                    buf[1] = seq++;
                    buf[2] = (uint8_t)c;
                    memcpy(buf + 3, s + off, c);
                    int tries = 0;
                    while (!tud_hid_n_report(2, 0, buf, sizeof(buf))) {
                        if (++tries > 100) { ESP_LOGW(TAG, "txt report drop (busy)"); break; }
                        vTaskDelay(1);   /* 真等 1 tick（10ms），不能 pdMS_TO_TICKS(1)==0 */
                    }
                    off += c;
                }
            }
            free(s);
            if (s_text_done) s_text_done();
            continue;
        }
        if (!tud_mounted()) { ESP_LOGW(TAG, "USB not mounted"); continue; }
        wake_host();
        if (m.kind == IN_UAC) {
            uint8_t k1[6] = {HID_KEY_ARROW_LEFT};
            kbd_report(0, k1);
            vTaskDelay(pdMS_TO_TICKS(50));
            kbd_report(0, zero);
            vTaskDelay(pdMS_TO_TICKS(100));
            uint8_t k2[6] = {HID_KEY_ENTER};
            kbd_report(0, k2);
            vTaskDelay(pdMS_TO_TICKS(50));
            kbd_report(0, zero);
        } else {
            uint8_t k[6] = {m.key};
            kbd_report(m.mod, k);
            /* 保持 50ms：实测 20ms 会偶发丢键（150ms 节拍下 3 次里 2 次丢连续 3~4 个字母），
             * 20ms 保持 + 50/70ms 节拍也丢。E 批实验结论：键保持不能降，保持 50ms。 */
            vTaskDelay(pdMS_TO_TICKS(50));
            kbd_report(0, zero);
        }
    }
}

static void mouse_task(void *arg)
{
    mouse_msg_t m;
    uint8_t held = 0;
    while (1) {
        if (xQueueReceive(mouse_queue, &m, portMAX_DELAY) != pdTRUE) continue;
        if (!tud_mounted()) { ESP_LOGW(TAG, "USB not mounted"); continue; }
        wake_host();
        if (m.hold == 1) {
            held = m.btn;
            mouse_report(held, 0, 0, 0);
        } else if (m.hold == 2) {
            held = 0;
            mouse_report(0, 0, 0, 0);
        } else if (m.btn) {
            mouse_report(m.btn, m.x, m.y, m.w);
            vTaskDelay(pdMS_TO_TICKS(50));
            mouse_report(0, 0, 0, 0);
        } else {
            /* 纯移动：把队列里紧跟的移动合并成一次更大的位移，减少报告数、不丢距离。
             * 碰到按键/滚轮消息就用 peek 停手，保持顺序。单次报告上限 ±127，超出拆成多条。 */
            int32_t tx = m.x, ty = m.y, tw = m.w;
            mouse_msg_t n;
            while (xQueuePeek(mouse_queue, &n, 0) == pdTRUE &&
                   n.btn == 0 && n.hold == 0) {
                xQueueReceive(mouse_queue, &n, 0);
                tx += n.x; ty += n.y; tw += n.w;
            }
            while (tx || ty || tw) {
                int8_t sx = (int8_t)(tx > 127 ? 127 : (tx < -127 ? -127 : tx));
                int8_t sy = (int8_t)(ty > 127 ? 127 : (ty < -127 ? -127 : ty));
                int8_t sw = (int8_t)(tw > 127 ? 127 : (tw < -127 ? -127 : tw));
                mouse_report(held, sx, sy, sw);
                tx -= sx; ty -= sy; tw -= sw;
            }
        }
    }
}

void usb_hid_init(void)
{
    const tinyusb_config_t tusb_cfg = {
        .device_descriptor = NULL,
        .string_descriptor = hid_string_descriptor,
        .string_descriptor_count = sizeof(hid_string_descriptor) / sizeof(hid_string_descriptor[0]),
        .external_phy = false,
        .configuration_descriptor = hid_configuration_descriptor,
    };
    esp_err_t ret = tinyusb_driver_install(&tusb_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "tinyusb_driver_install failed: %s", esp_err_to_name(ret));
        return;
    }
    input_queue = xQueueCreate(16, sizeof(input_msg_t));
    mouse_queue = xQueueCreate(32, sizeof(mouse_msg_t));
    xTaskCreatePinnedToCore(tusb_device_task, "tusb", 4096, NULL, 3, NULL, 1);
    xTaskCreatePinnedToCore(input_task, "input", 3072, NULL, 2, NULL, 0);
    xTaskCreatePinnedToCore(mouse_task, "mouse", 2048, NULL, 2, NULL, 0);
    ESP_LOGI(TAG, "HID keyboard + mouse + text ready");
}

void usb_hid_send_key(uint8_t key)
{
    if (!input_queue) return;
    input_msg_t m = { .kind = IN_KEY, .mod = 0, .key = key };
    xQueueSend(input_queue, &m, 0);
}

void usb_hid_uac_auth(void)
{
    if (!input_queue) return;
    input_msg_t m = { .kind = IN_UAC };
    xQueueSend(input_queue, &m, 0);
}

bool usb_hid_press_name(const char *name)
{
    if (!name || !*name) return false;
    uint8_t mod = 0;
    const char *key_name = name;
    const char *p = name;
    while (*p) {
        const char *next = strchr(p, '+');
        size_t seg_len = next ? (size_t)(next - p) : strlen(p);
        if (seg_len == 4 && strncmp(p, "ctrl", 4) == 0)  mod |= 0x01;
        else if (seg_len == 5 && strncmp(p, "shift", 5) == 0) mod |= 0x02;
        else if (seg_len == 3 && strncmp(p, "alt", 3) == 0)   mod |= 0x04;
        else if (seg_len == 3 && strncmp(p, "win", 3) == 0)   mod |= 0x08;
        else { key_name = p; break; }
        if (!next) { key_name = ""; break; }
        p = next + 1;
    }
    if (!*key_name) {
        if (mod && input_queue) {
            input_msg_t m = { .kind = IN_KEY, .mod = mod, .key = 0 };
            return xQueueSend(input_queue, &m, 0) == pdTRUE;
        }
        return false;
    }
    char key_buf[16];
    size_t knlen = strlen(key_name);
    if (knlen >= sizeof(key_buf)) return false;
    memcpy(key_buf, key_name, knlen + 1);
    uint8_t key = name_to_keycode(key_buf);
    if (key == 0) return false;
    if (!input_queue) return false;
    input_msg_t m = { .kind = IN_KEY, .mod = mod, .key = key };
    return xQueueSend(input_queue, &m, 0) == pdTRUE;
}

void usb_hid_mouse_report(uint8_t btn, int8_t x, int8_t y, int8_t w, uint8_t hold)
{
    if (!mouse_queue) return;
    mouse_msg_t m = { .btn = btn, .x = x, .y = y, .w = w, .hold = hold };
    xQueueSend(mouse_queue, &m, 0);
}

/* 文本（UTF-8）：复制一份进同一个有序 input 队列 */
void usb_hid_send_text(const char *utf8)
{
    if (!utf8 || !*utf8 || !input_queue) return;
    char *copy = strdup(utf8);
    if (!copy) return;
    input_msg_t m = { .kind = IN_TEXT, .text = copy };
    if (xQueueSend(input_queue, &m, 0) != pdTRUE) {
        free(copy);
        ESP_LOGW(TAG, "input queue full, text dropped");
    }
}

void usb_hid_set_text_done_cb(void (*cb)(void))
{
    s_text_done = cb;
}
