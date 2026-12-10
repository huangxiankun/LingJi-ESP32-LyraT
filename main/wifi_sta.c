/*
 * wifi_sta.c — WiFi station 连接 (标准 station 流程 + 自动重连 + 诊断)
 *
 * 连接前先扫描 2.4GHz 频段, 打印周边 AP 与目标 SSID 的可见性/信道/加密方式;
 * 断开时打印 reason code, 便于快速定位: 201=找不到AP, 202/15=密码或加密不匹配...
 */
#include <string.h>
#include <stdatomic.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_check.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "wifi_sta.h"
#include "app_config.h"

static const char *TAG = "wifi";
static EventGroupHandle_t s_eg;
#define WIFI_CONNECTED_BIT BIT0
static volatile int s_last_reason;

static const char *reason_str(int r)
{
    switch (r) {
    case 1:   return "UNSPECIFIED";
    case 2:   return "AUTH_EXPIRE";
    case 15:  return "4WAY_HANDSHAKE_TIMEOUT(密码错/加密方式不匹配)";
    case 23:  return "802_11W_AUTH_FAIL(AP要求PMF)";
    case 201: return "NO_AP_FOUND(2.4G扫描不到该SSID: 5G/隐藏/名称不符)";
    case 202: return "AUTH_FAIL(认证失败, 多为密码错)";
    case 203: return "ASSOC_FAIL";
    case 204: return "HANDSHAKE_TIMEOUT(信号弱/干扰重)";
    case 205: return "CONNECTION_FAIL(AP拒绝, 如MAC过滤/满员)";
    default:  return "OTHER";
    }
}

static atomic_bool reconnect_enabled = true;

void wifi_sta_pause_reconnect(void) { reconnect_enabled = false; }

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        ESP_LOGI(TAG, "已关联到 AP (二层连接成功), 等待 DHCP 分配 IP...");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = (wifi_event_sta_disconnected_t *)data;
        xEventGroupClearBits(s_eg, WIFI_CONNECTED_BIT);
        s_last_reason = d->reason;
        ESP_LOGW(TAG, "断开 reason=%d %s, 自动重连...", d->reason, reason_str(d->reason));
        if (reconnect_enabled) esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "已连接, IP: " IPSTR, IP2STR(&e->ip_info.ip));
        xEventGroupSetBits(s_eg, WIFI_CONNECTED_BIT);
    }
}

/* 扫描并打印周边 AP, 重点标注目标 SSID (2.4GHz 才能被 ESP32 看到) */
static void scan_and_log(const char *target)
{
    uint16_t num = 0;
    if (esp_wifi_scan_start(NULL, true) != ESP_OK) {
        ESP_LOGW(TAG, "扫描失败");
        return;
    }
    esp_wifi_scan_get_ap_num(&num);
    if (num == 0) {
        ESP_LOGE(TAG, "扫描到 0 个 AP (2.4GHz 无信号?)");
        return;
    }
    uint16_t cnt = (num > 20) ? 20 : num;
    wifi_ap_record_t *recs = calloc(cnt, sizeof(wifi_ap_record_t));
    if (!recs) {
        return;
    }
    esp_wifi_scan_get_ap_records(&cnt, recs);

    bool found = false;
    ESP_LOGI(TAG, "扫描到 %u 个 AP:", (unsigned)num);
    for (int i = 0; i < cnt; i++) {
        if (strcmp((char *)recs[i].ssid, target) == 0) {
            found = true;
            ESP_LOGI(TAG, "目标 AP 可见 ch=%d rssi=%d auth=%d",
                     recs[i].primary, recs[i].rssi, recs[i].authmode);
            break;
        }
    }
    free(recs);
    if (!found) {
        ESP_LOGW(TAG, "扫描结果未发现目标 AP");
    }
}

esp_err_t wifi_sta_start(const char *ssid, const char *password, uint32_t timeout_ms)
{
    if (ssid == NULL) ssid = "";
    if (password == NULL) password = "";

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "netif");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "loop");
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&cfg), TAG, "init");

    s_eg = xEventGroupCreate();
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL), TAG, "evt");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL), TAG, "evt");

    /* 国家码 CN: 放开信道 12/13, 国内路由器常用 */
    esp_wifi_set_country_code("CN", true);

    wifi_config_t wc = { 0 };
    strlcpy((char *)wc.sta.ssid, ssid, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, password, sizeof(wc.sta.password));
    wc.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;             /* 允许 WPA2 及以上 */
    wc.sta.pmf_cfg.capable    = true;                            /* 兼容要求 PMF 的 AP */
    wc.sta.pmf_cfg.required   = false;
    wc.sta.sae_pwe_h2e        = WPA3_SAE_PWE_BOTH;               /* WPA3/WPA2 混合模式兼容 */

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &wc), TAG, "config");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "start");
    esp_wifi_set_ps(WIFI_PS_NONE);

    /* 无 WiFi 配置场景: 协议栈已 init 完毕(供配置页切 AP 模式复用), 直接返回 */
    if (ssid == NULL || ssid[0] == 0) {
        ESP_LOGW(TAG, "WiFi 未配置 (返回, 由配置模式接管)");
        return ESP_ERR_INVALID_STATE;
    }

    /* 先扫描, 确认目标 SSID 在 2.4GHz 的真实状态 (信道/信号/加密) */
    scan_and_log(ssid);

    ESP_LOGI(TAG, "连接已配置的 WiFi");
    esp_wifi_connect();

    EventBits_t bits = xEventGroupWaitBits(s_eg, WIFI_CONNECTED_BIT,
                                           pdFALSE, pdFALSE, pdMS_TO_TICKS(timeout_ms));
    if (!(bits & WIFI_CONNECTED_BIT)) {
        ESP_LOGE(TAG, "WiFi 连接超时(%ums), 最后断开原因: %d %s",
                 timeout_ms, s_last_reason, reason_str(s_last_reason));
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

bool wifi_sta_connected(void)
{
    return s_eg && (xEventGroupGetBits(s_eg) & WIFI_CONNECTED_BIT);
}


void wifi_sta_resume_reconnect(void)
{
    reconnect_enabled = app_cfg_wifi_ready();
    if (reconnect_enabled) esp_wifi_connect();
}
