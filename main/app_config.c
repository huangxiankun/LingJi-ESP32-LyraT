/*
 * app_config.c — 运行时配置: NVS 存储 + Kconfig 默认兜底
 */
#include <string.h>
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "app_config.h"

static const char *TAG = "cfg";
#define NS "mrcfg"

static app_cfg_t s_cfg;
static bool s_loaded = false;

static void load_str(nvs_handle_t h, const char *key, char *out, size_t cap, const char *def)
{
    size_t len = cap;
    if (nvs_get_str(h, key, out, &len) == ESP_OK) {
        if (out[0] == 0) {               /* 空串=清除, 回默认 */
            strlcpy(out, def, cap);
        }
        return;
    }
    strlcpy(out, def, cap);              /* 未保存过: 默认值 */
}

const app_cfg_t *app_cfg_get(void)
{
    if (s_loaded) {
        return &s_cfg;
    }

    nvs_handle_t h;
    if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) {
        /* NVS 无任何记录: 全默认 */
        memset(&s_cfg, 0, sizeof(s_cfg));
        load_str(0, "", s_cfg.wifi_ssid, sizeof(s_cfg.wifi_ssid), CONFIG_AINOTE_WIFI_SSID);
        load_str(0, "", s_cfg.wifi_pass, sizeof(s_cfg.wifi_pass), CONFIG_AINOTE_WIFI_PASS);
        load_str(0, "", s_cfg.base_url,  sizeof(s_cfg.base_url),  CONFIG_AINOTE_BASE_URL);
        load_str(0, "", s_cfg.ak,        sizeof(s_cfg.ak),        CONFIG_AINOTE_AK);
        load_str(0, "", s_cfg.sk,        sizeof(s_cfg.sk),        CONFIG_AINOTE_SK);
        load_str(0, "", s_cfg.user_type, sizeof(s_cfg.user_type), CONFIG_AINOTE_USER_TYPE);
        load_str(0, "", s_cfg.user_value, sizeof(s_cfg.user_value), CONFIG_AINOTE_USER_VALUE);
        load_str(0, "", s_cfg.template_code, sizeof(s_cfg.template_code), CONFIG_AINOTE_TEMPLATE_CODE);
        s_cfg.upload_enable = CONFIG_AINOTE_ENABLE_UPLOAD;
    } else {
        load_str(h, "ssid", s_cfg.wifi_ssid, sizeof(s_cfg.wifi_ssid), CONFIG_AINOTE_WIFI_SSID);
        load_str(h, "pass", s_cfg.wifi_pass, sizeof(s_cfg.wifi_pass), CONFIG_AINOTE_WIFI_PASS);
        load_str(h, "url",  s_cfg.base_url,  sizeof(s_cfg.base_url),  CONFIG_AINOTE_BASE_URL);
        load_str(h, "ak",   s_cfg.ak,        sizeof(s_cfg.ak),        CONFIG_AINOTE_AK);
        load_str(h, "sk",   s_cfg.sk,        sizeof(s_cfg.sk),        CONFIG_AINOTE_SK);
        load_str(h, "utype", s_cfg.user_type, sizeof(s_cfg.user_type), CONFIG_AINOTE_USER_TYPE);
        load_str(h, "uval",  s_cfg.user_value, sizeof(s_cfg.user_value), CONFIG_AINOTE_USER_VALUE);
        load_str(h, "tmpl",  s_cfg.template_code, sizeof(s_cfg.template_code), CONFIG_AINOTE_TEMPLATE_CODE);
        uint8_t up = CONFIG_AINOTE_ENABLE_UPLOAD ? 1 : 0;
        nvs_get_u8(h, "upload", &up);
        s_cfg.upload_enable = (up != 0);
        uint8_t delete_after = 0;
        nvs_get_u8(h, "delete_done", &delete_after);
        s_cfg.delete_after_success = delete_after != 0;
        nvs_close(h);
    }
    s_cfg.upload_enable = true;
    s_loaded = true;
    ESP_LOGI(TAG, "配置已载入 (WiFi=%s, 上传=%s)",
             s_cfg.wifi_ssid[0] ? "已设置" : "未设置",
             s_cfg.upload_enable ? "开" : "关");
    return &s_cfg;
}

int app_cfg_set(const char *key, const char *value)
{
    app_cfg_get();   /* 确保已载入 */

    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }

    const char *v = (value && value[0]) ? value : "";   /* 空=写空串(清除) */
    err = ESP_OK;
    if      (strcmp(key, "ssid")  == 0) err = nvs_set_str(h, "ssid",  v);
    else if (strcmp(key, "pass")  == 0) err = nvs_set_str(h, "pass",  v);
    else if (strcmp(key, "url")   == 0) err = nvs_set_str(h, "url",   v);
    else if (strcmp(key, "ak")    == 0) err = nvs_set_str(h, "ak",    v);
    else if (strcmp(key, "sk")    == 0) err = nvs_set_str(h, "sk",    v);
    else if (strcmp(key, "utype") == 0) err = nvs_set_str(h, "utype", v);
    else if (strcmp(key, "uval")  == 0) err = nvs_set_str(h, "uval",  v);
    else if (strcmp(key, "tmpl")  == 0) err = nvs_set_str(h, "tmpl",  v);
    else { nvs_close(h); return -1; }

    if (err == ESP_OK) {
        err = nvs_commit(h);
        ESP_LOGI(TAG, "配置项 %s 已保存%s", key, v[0] ? "" : "(清除)");
    }
    nvs_close(h);
    return err;
}

int app_cfg_set_upload(bool enable)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(h, "upload", enable ? 1 : 0);
    if (err == ESP_OK) {
        err = nvs_commit(h);
        ESP_LOGI(TAG, "上传开关已保存: %s", enable ? "开" : "关");
    }
    nvs_close(h);
    return err;
}

bool app_cfg_wifi_ready(void)
{
    const app_cfg_t *c = app_cfg_get();
    return c->wifi_ssid[0] && strcmp(c->wifi_ssid, "your-ssid") != 0;
}

int app_cfg_set_delete_after_success(bool enable)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    err = nvs_set_u8(h, "delete_done", enable ? 1 : 0);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}
