#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

void ws_client_start(const char *uri,
                     void (*on_text)(const char *json_msg),
                     void (*on_disconnect)(int close_status),
                     void (*on_connect)(void));

void ws_send_text(const char *json_str);
bool ws_client_is_connected(void);
bool ws_client_is_registered(void);
uint32_t ws_client_get_last_rx_ms(void);
void ws_client_force_close(void);
void ws_client_set_reg_tick_cb(void (*cb)(void));

#ifdef __cplusplus
}
#endif
