/*
 * app_config.h — 运行时配置 (NVS 掉电保存, 网页可改, 免烧录)
 *
 * 优先级: NVS(网页保存过的值) > menuconfig 编译期默认值
 * 网页保存空串 = 清除该项, 回落到编译期默认
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

typedef struct {
    char wifi_ssid[33];       /* 2.4G WiFi 名称 */
    char wifi_pass[65];       /* WiFi 密码 */
    char base_url[128];       /* ai-note-data 服务地址, 不带 /ai-note-data 后缀 */
    char ak[128];
    char sk[128];
    char user_type[16];       /* mobile / username / email / login / srcId */
    char user_value[64];      /* 用户标识值(手机号) */
    char template_code[64];   /* 纪要模板, 空用默认 */
    bool delete_after_success;
    bool upload_enable;       /* 录音后自动上传 */
} app_cfg_t;

/** 载入配置到全局; 内部: NVS 有值用 NVS, 否则用 Kconfig 默认 */
const app_cfg_t *app_cfg_get(void);

/** 网页保存: 已 urldecode 的明文值, NULL/空串=清除该项回默认
 *  @return ESP_OK 或 NVS 错误 */
int app_cfg_set(const char *key, const char *value);   /* key: ssid pass url ak sk utype uval tmpl upload */

/** upload 开关专用 */
int app_cfg_set_upload(bool enable);
int app_cfg_set_delete_after_success(bool enable);

/** 配置是否已准备就绪(WiFi 名已设置且非占位值) */
bool app_cfg_wifi_ready(void);
