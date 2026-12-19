#pragma once
#include <stdint.h>
#include <stdbool.h>

void usb_hid_init(void);
void usb_hid_send_key(uint8_t key);
void usb_hid_uac_auth(void);
bool usb_hid_press_name(const char *name);

void usb_hid_mouse_report(uint8_t btn, int8_t x, int8_t y, int8_t w, uint8_t hold);

/* 把 UTF-8 文本经第 3 个 vendor HID 接口交给本机 helper（SendInput UNICODE） */
void usb_hid_send_text(const char *utf8);
