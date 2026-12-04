/*
 * web_config.c — SoftAP 配置热点 + 内置配置网页
 *
 * 交互: 手机连 "MeetingRec-XXXX" 热点(无密码) → 自动弹出(iOS/Android)
 *       或浏览器打开 http://192.168.4.1 → 表单保存 → 3 秒后重启生效
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_vfs_fat.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "app_config.h"
#include "wifi_sta.h"

static const char *TAG = "portal";

/* ------------ 内嵌网页 (存 flash, 不占 RAM) ------------ */

static const char PAGE_INDEX[] =
"<!DOCTYPE html><html lang='zh-CN'><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>会议录音盒 配置</title><style>"
"*{box-sizing:border-box}body{font-family:-apple-system,'PingFang SC',sans-serif;"
"background:#f0f4f8;margin:0;padding:16px;color:#1f2937;line-height:1.6}"
".card{background:#fff;border-radius:12px;max-width:560px;margin:0 auto 14px;"
"padding:20px;box-shadow:0 1px 4px rgba(0,0,0,.08)}"
"h1{font-size:19px;margin:0 0 4px}h2{font-size:15px;margin:18px 0 8px;color:#2563eb}"
"p.sub{font-size:13px;color:#6b7280;margin:0 0 6px}"
"label{display:block;font-size:13px;color:#374151;margin:10px 0 4px}"
"input[type=text],input[type=password],select{width:100%;padding:10px 12px;"
"border:1px solid #d1d5db;border-radius:8px;font-size:15px}"
"input:focus{outline:none;border-color:#2563eb}"
".row{display:flex;align-items:center;gap:8px;margin-top:12px}"
"button{background:#2563eb;color:#fff;border:none;border-radius:8px;"
"padding:13px 20px;font-size:16px;width:100%;font-weight:600}"
"button:active{background:#1d4ed8}.hint{font-size:12px;color:#9ca3af}"
"#msg{text-align:center;padding:14px;font-size:15px;border-radius:8px;display:none;margin-top:10px}"
".ok{background:#ecfdf5;color:#065f46}.bad{background:#fef2f2;color:#991b1b}"
"</style></head><body>"

"<div class='card'><h1>🎙️ 会议录音盒</h1>"
"<p class='sub'>保存后设备将自动重启并连接新网络</p>"
"<div id='status' class='hint'>加载设备状态…</div></div>"

"<div class='card'><h2>📶 会议现场 WiFi（2.4G）</h2>"
"<label>WiFi 名称</label><input id='ssid' type='text' maxlength='32' placeholder='请输入 WiFi 名称'>"
"<label>WiFi 密码</label><input id='pass' type='password' maxlength='64' placeholder='留空表示不修改'>"
"<p class='hint'>注意：路由器需为 2.4G 频段（5G 的 WiFi 名称通常带 5G 字样）</p></div>"

"<div class='card'><h2>📝 转写服务（聆记）</h2>"
"<label>服务地址</label><input id='url' type='text' maxlength='120' placeholder='https://192.168.x.x'>"
"<label>AK（访问密钥）</label><input id='ak' type='text' maxlength='120'>"
"<label>SK（签名密钥）</label><input id='sk' type='password' maxlength='120' placeholder='留空表示不修改'>"
"<label>纪要归属人手机号</label><input id='uval' type='text' maxlength='32' placeholder='转写结果归这个账号'>"
"<label>纪要模板</label><input id='tmpl' type='text' maxlength='63' placeholder='留空用默认模板'>"
"<div class='row'><input type='checkbox' id='upload' style='width:18px;height:18px'>"
"<label for='upload' style='margin:0'>录音后自动上传转写</label></div></div>"

"<div class='card'><div class='row' style='margin:0'>"
"<button onclick='save()'>💾 保存并重启</button></div>"
"<div id='msg'></div>"
"<p class='hint' style='text-align:center;margin-top:12px'>录音：短按 REC 开始 / 再按结束 · 配置模式：待机时长按 REC 3 秒</p>"
"</div>"

"<script>"
"const $=i=>document.getElementById(i);"
"fetch('/status').then(r=>r.json()).then(d=>{"
"$('ssid').value=d.ssid||'';"
"if(d.ssid){$('pass').placeholder='已保存（'+(d.pass_len>0?'********':'未设置密码')+'），留空不修改'}"
"$('url').value=d.url||'';"
"if(d.ak){$('ak').placeholder='已设置 '+d.ak_mask+'，输入新值以更换'}"
"if(d.sk_set){$('sk').placeholder='已设置，留空表示不修改'}"
"$('uval').value=d.uval||'';$('tmpl').value=d.tmpl||'';"
"$('upload').checked=!!d.upload;"
"$('status').innerText='设备版本 '+d.ver+' · '+(d.sd?'预计还可录 '+d.free_min+' 分钟':'SD 卡不可用')+' · '+d.ap;});"
"const esc=s=>encodeURIComponent(s);"
"function save(){"
"const b='ssid='+esc($('ssid').value)+'&pass='+esc($('pass').value)"
"+'&url='+esc($('url').value)+'&ak='+esc($('ak').value)"
"+'&sk='+esc($('sk').value)+'&uval='+esc($('uval').value)"
"+'&tmpl='+esc($('tmpl').value)+'&upload='+($('upload').checked?1:0);"
"fetch('/save',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:b})"
".then(r=>r.json()).then(d=>{"
"const m=$('msg');m.style.display='block';"
"if(d.ok){m.className='ok';m.innerHTML='✅ 已保存，设备 3 秒后自动重启。<br>请等待 20 秒后查看设备指示灯变为待机';}"
"else{m.className='bad';m.textContent='❌ 保存失败：'+(d.err||'请重试')}}""}).catch(e=>{"
"const m=$('msg');m.style.display='block';m.className='bad';m.textContent='❌ 网络异常，请重试'});}"
"</script></body></html>";

/* ------------ 工具: urldecode ------------ */
static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void urldecode(const char *src, char *dst, size_t cap)
{
    size_t o = 0;
    for (const char *p = src; *p && o + 1 < cap; p++) {
        if (*p == '%' && hexval(p[1]) >= 0 && hexval(p[2]) >= 0) {
            dst[o++] = (char)(hexval(p[1]) * 16 + hexval(p[2]));
            p += 2;
        } else if (*p == '+') {
            dst[o++] = ' ';
        } else {
            dst[o++] = *p;
        }
    }
    dst[o] = 0;
}

/** 从 "a=1&b=2" 中提取 key 对应的已解码值 */
static bool form_get(const char *body, const char *key, char *out, size_t cap)
{
    size_t klen = strlen(key);
    const char *p = body;
    while (p && *p) {
        const char *eq = strchr(p, '=');
        const char *amp = strchr(p, '&');
        if (eq && (size_t)(eq - p) == klen && strncmp(p, key, klen) == 0) {
            size_t vlen = amp ? (size_t)(amp - eq - 1) : strlen(eq + 1);
            char raw[192];
            if (vlen >= sizeof(raw)) vlen = sizeof(raw) - 1;
            memcpy(raw, eq + 1, vlen);
            raw[vlen] = 0;
            urldecode(raw, out, cap);
            return true;
        }
        p = amp ? amp + 1 : NULL;
    }
    return false;
}

/* ------------ HTTP handlers ------------ */

static esp_err_t h_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, PAGE_INDEX, HTTPD_RESP_USE_STRLEN);
}

static char ap_ssid[24];

static esp_err_t h_status(httpd_req_t *req)
{
    const app_cfg_t *c = app_cfg_get();

    char ak_mask[64] = "";
    if (c->ak[0]) {                              /* AK 脱敏: 前4后4 */
        size_t l = strlen(c->ak);
        if (l <= 8) snprintf(ak_mask, sizeof(ak_mask), "****");
        else snprintf(ak_mask, sizeof(ak_mask), "%.4s…%.4s", c->ak, c->ak + l - 4);
    }

    uint64_t total_bytes, free_bytes;
    bool sd_ok = esp_vfs_fat_info("/sdcard", &total_bytes, &free_bytes) == ESP_OK;
    char json[640];
    snprintf(json, sizeof(json),
        "{\"ssid\":\"%s\",\"pass_len\":%d,\"url\":\"%s\",\"ak_mask\":\"%s\","
        "\"sk_set\":%s,\"uval\":\"%s\",\"tmpl\":\"%s\",\"upload\":%s,"
        "\"ver\":\"%s\",\"sd\":%s,\"free_min\":%llu,\"ap\":\"%s\"}",
        c->wifi_ssid, (int)strlen(c->wifi_pass), c->base_url, ak_mask,
        c->sk[0] ? "true" : "false", c->user_value, c->template_code,
        c->upload_enable ? "true" : "false",
        esp_app_get_description()->version,
        sd_ok ? "true" : "false",
        sd_ok ? (unsigned long long)(free_bytes / (64000ULL * 60)) : 0ULL,
        ap_ssid);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t h_save(httpd_req_t *req)
{
    char body[768];
    size_t total = req->content_len;
    if (total >= sizeof(body)) {
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_send(req, "{\"ok\":false,\"err\":\"参数过长\"}", HTTPD_RESP_USE_STRLEN);
    }
    size_t received = 0;
    while (received < total) {
        int r = httpd_req_recv(req, body + received, total - received);
        if (r <= 0) {
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_send(req, "{\"ok\":false,\"err\":\"接收中断\"}", HTTPD_RESP_USE_STRLEN);
        }
        received += r;
    }
    body[received] = 0;

    char val[192];
    int fail = 0;

    /* 明文回显字段: 空=清除回默认; 密钥类(pass/sk/ak): 空=保持不变 */
    if (form_get(body, "ssid", val, sizeof(val)) && val[0]) fail |= app_cfg_set("ssid", val);
    if (form_get(body, "pass", val, sizeof(val)) && val[0]) fail |= app_cfg_set("pass", val);

    if (form_get(body, "url",  val, sizeof(val))) fail |= app_cfg_set("url",  val);
    if (form_get(body, "ak",   val, sizeof(val)) && val[0]) fail |= app_cfg_set("ak", val);
    if (form_get(body, "sk",   val, sizeof(val)) && val[0]) fail |= app_cfg_set("sk", val);
    if (form_get(body, "uval", val, sizeof(val))) fail |= app_cfg_set("uval", val);
    if (form_get(body, "tmpl", val, sizeof(val))) fail |= app_cfg_set("tmpl", val);
    if (form_get(body, "upload", val, sizeof(val))) {
        fail |= app_cfg_set_upload(strcmp(val, "1") == 0);
    }

    httpd_resp_set_type(req, "application/json");
    if (fail) {
        return httpd_resp_send(req, "{\"ok\":false,\"err\":\"存储失败, 请重试\"}", HTTPD_RESP_USE_STRLEN);
    }
    esp_err_t r = httpd_resp_send(req, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
    if (r == ESP_OK) {
        ESP_LOGW(TAG, "配置已保存, 3 秒后重启生效...");
        vTaskDelay(pdMS_TO_TICKS(3000));
        esp_restart();
    }
    return r;
}

/* 手机强制弹窗: 常见 captive portal 探测路径 302 到主页 */
static esp_err_t h_redirect(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    return httpd_resp_send(req, "", 0);
}

/* ------------ 模块入口 ------------ */
void config_portal_start(void)
{
    /* SoftAP: MeetingRec-XXXX (XXXX=MAC后4位hex), 无密码, 信道1 */
    uint8_t mac[6] = { 0 };
    esp_wifi_get_mac(WIFI_IF_AP, mac);
    snprintf(ap_ssid, sizeof(ap_ssid), "MeetingRec-%02X%02X", mac[4], mac[5]);
    ESP_LOGW(TAG, "========================================");
    ESP_LOGW(TAG, "  配置模式启动");
    ESP_LOGW(TAG, "  热点: %s (无密码)", ap_ssid);
    ESP_LOGW(TAG, "  手机连上后弹出配置页, 或浏览器打开 http://192.168.4.1");
    ESP_LOGW(TAG, "========================================");

    /* STA 资源回收(可能来自连接失败现场), 切 AP */
    esp_wifi_stop();
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta) {
        esp_netif_destroy(sta);
    }
    esp_netif_create_default_wifi_ap();

    wifi_config_t wc = { 0 };
    strlcpy((char *)wc.ap.ssid, ap_ssid, sizeof(wc.ap.ssid));
    wc.ap.ssid_len = strlen(ap_ssid);
    wc.ap.channel = 1;
    wc.ap.max_connection = 2;
    wc.ap.authmode = WIFI_AUTH_OPEN;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());

    httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
    hc.max_open_sockets = 2;          /* 内存紧张, 够手机单个连接用 */
    hc.stack_size = 4096;
    hc.server_port = 80;
    httpd_handle_t server = NULL;
    if (httpd_start(&server, &hc) != ESP_OK) {
        ESP_LOGE(TAG, "Web 服务启动失败!");
        return;
    }

    httpd_uri_t u;
    /* 主页与状态/保存 */
    u.uri = "/";        u.method = HTTP_GET;  u.handler = h_index;  httpd_register_uri_handler(server, &u);
    u.uri = "/status";  u.method = HTTP_GET;  u.handler = h_status; httpd_register_uri_handler(server, &u);
    u.uri = "/save";    u.method = HTTP_POST; u.handler = h_save;   httpd_register_uri_handler(server, &u);
    /* 强制弹窗探测路径 */
    u.method = HTTP_GET; u.handler = h_redirect;
    u.uri = "/generate_204";                  httpd_register_uri_handler(server, &u);
    u.uri = "/hotspot-detect.html";           httpd_register_uri_handler(server, &u);
    u.uri = "/library/test/success.html";     httpd_register_uri_handler(server, &u);
    u.uri = "/connecttest.txt";               httpd_register_uri_handler(server, &u);

    /* 阻塞在此, 直到 save 触发 esp_restart() */
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
