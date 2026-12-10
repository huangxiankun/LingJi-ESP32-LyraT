/*
 * wifi_sta.h — WiFi station 连接
 */
#pragma once

#include "esp_err.h"
#include <stdbool.h>


#ifdef __cplusplus
extern "C" {
#endif

bool wifi_sta_connected(void);
void wifi_sta_pause_reconnect(void);

/** 初始化并连接 WiFi (SSID/密码来自 menuconfig), 阻塞直到拿到 IP 或超时 */
esp_err_t wifi_sta_start(const char *ssid, const char *password, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif

void wifi_sta_resume_reconnect(void);
