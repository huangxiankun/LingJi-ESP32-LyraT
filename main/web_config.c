/*
 * web_config.c — SoftAP 配置热点 + 内置配置网页
 *
 * 交互: 手机连 "MeetingRec-XXXX" 热点(无密码) → 自动弹出(iOS/Android)
 *       或浏览器打开 http://192.168.4.1 → 表单保存 → 3 秒后重启生效
 */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include "esp_log.h"
#include "cJSON.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "esp_vfs_fat.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_app_desc.h"
#include "esp_http_server.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "app_config.h"
#include "wifi_sta.h"

static atomic_bool stop_requested;

void config_portal_stop(void) { stop_requested = true; }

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
".toggle{display:flex;justify-content:space-between;align-items:center;gap:12px;margin:14px 0}"
".toggle input{appearance:none;width:46px;height:26px;border-radius:15px;background:#9ca3af;position:relative;flex-shrink:0}"
".toggle input:checked{background:#2563eb}.toggle input:before{content:'';position:absolute;width:20px;height:20px;top:3px;left:3px;border-radius:50%;background:white;transition:transform .15s}"
".toggle input:checked:before{transform:translateX(20px)}.toggle input:focus-visible{outline:2px solid #1d4ed8;outline-offset:3px}"
"input:focus{outline:none;border-color:#2563eb}"
".row{display:flex;align-items:center;gap:8px;margin-top:12px}"
"button{background:#2563eb;color:#fff;border:none;border-radius:8px;"
"padding:13px 20px;font-size:16px;width:100%;font-weight:600}"
"button:active{background:#1d4ed8}.hint{font-size:12px;color:#9ca3af}"
"#msg{text-align:center;padding:14px;font-size:15px;border-radius:8px;display:none;margin-top:10px}"
"dl{display:grid;grid-template-columns:110px 1fr;gap:8px;margin:0;font-size:14px}"
"dt{color:#6b7280}dd{margin:0;overflow-wrap:anywhere}"
".ok{background:#ecfdf5;color:#065f46}.bad{background:#fef2f2;color:#991b1b}"
"</style></head><body>"

"<div class='card'><h1>🎙️ 会议录音盒</h1>"
"<p class='sub'>保存后设备将自动重启并连接新网络</p>"
"<div id='status' class='hint'>加载设备状态…</div></div>"

"<div class='card'><h2>当前配置</h2><p class='hint'>以下为设备当前已生效配置，修改表单并保存后重启生效。</p><dl><dt>WiFi 名称</dt><dd id='current_wifi'>加载中…</dd><dt>WiFi 密码</dt><dd id='current_password'>加载中…</dd><dt>聆记服务</dt><dd id='current_service'>加载中…</dd><dt>AK</dt><dd id='current_ak'>加载中…</dd><dt>SK</dt><dd id='current_sk'>加载中…</dd><dt>用户类型</dt><dd id='current_type'>加载中…</dd><dt>归属账号</dt><dd id='current_owner'>加载中…</dd><dt>纪要模板</dt><dd id='current_template'>加载中…</dd><dt>自动上传</dt><dd id='current_upload'>加载中…</dd><dt>成功后删除录音</dt><dd id='current_cleanup'>加载中…</dd></dl></div>"

"<div class='card'><h2>📶 会议现场 WiFi（2.4G）</h2>"
"<label>WiFi 名称</label><select id='wifi_list' onchange='chooseWifi()'><option value=''>正在读取…</option></select>"
"<button id='scan' type='button' onclick='scanWifi()' style='margin-top:8px'>刷新网络列表</button>"
"<p id='scan_status' class='hint' role='status'></p>"
"<input id='ssid' type='text' maxlength='32' placeholder='输入隐藏网络名称' hidden>"
"<label>WiFi 密码</label><input id='pass' type='password' maxlength='64' placeholder='留空表示不修改'>"
"<p class='hint'>注意：路由器需为 2.4G 频段（5G 的 WiFi 名称通常带 5G 字样）</p></div>"

"<div class='card'><h2>📝 转写服务（聆记）</h2>"
"<label>服务地址</label><input id='url' type='text' maxlength='120' placeholder='https://192.168.x.x'>"
"<label>AK（访问密钥）</label><input id='ak' type='text' maxlength='120'>"
"<label>SK（签名密钥）</label><input id='sk' type='password' maxlength='120' placeholder='留空表示不修改'>"
"<label for='utype'>用户类型</label><select id='utype' onchange='updateUserType()'>"
"<option value='mobile'>手机号（mobile）</option><option value='username'>用户名（username）</option>"
"<option value='email'>邮箱（email）</option><option value='login'>登录账号（login）</option>"
"<option value='srcId'>来源用户 ID（srcId）</option></select>"
"<label id='owner_label' for='uval'>归属账号</label><input id='uval' type='text' maxlength='63' placeholder='转写结果归这个账号'>"
"<label>纪要模板</label><input id='tmpl' type='text' maxlength='63' placeholder='留空用默认模板'>"
"<label class='toggle'><span>自动上传录音</span><input type='checkbox' role='switch' id='upload' checked></label>"
"<p class='hint'>关闭后暂停上传，录音仍保存为待传任务，重新开启后自动补传。</p>"
"<label class='toggle'><span>转写成功后删除 SD 卡录音</span><input type='checkbox' role='switch' id='delete_done'></label></div>"

"<div class='card'><div class='row' style='margin:0'>"
"<button onclick='save()'>💾 保存并重启</button></div>"
"<div id='msg'></div>"
"<p class='hint' style='text-align:center;margin-top:12px'>REC 录音开始/结束 · MODE 开关配置热点 · SET 暂停上传 · PLAY 开始/恢复上传</p>"
"</div>"

"<script>"
"const $=i=>document.getElementById(i);let savedWifi='',savedUserType='',savedOwner='';"
"function chooseWifi(){const v=$('wifi_list').value;$('ssid').hidden=$('wifi_list').selectedIndex!==$('wifi_list').options.length-1;"
"if($('wifi_list').selectedIndex!==$('wifi_list').options.length-1)$('ssid').value=v;}"
"async function scanWifi(){"
"const selected=$('ssid').value||savedWifi;$('scan').disabled=true;$('scan_status').textContent='正在扫描附近的 2.4G 网络…';"
"try{const r=await fetch('/wifi/scan',{cache:'no-store'});if(!r.ok)throw new Error();const d=await r.json();"
"const list=$('wifi_list');list.replaceChildren();"
"const add=(value,label)=>{const o=document.createElement('option');o.value=value;o.textContent=label;list.appendChild(o);};"
"add('','请选择 WiFi');d.networks.forEach(n=>add(n.ssid,n.ssid+' · '+n.rssi+' dBm'));"
"if(selected&&!d.networks.some(n=>n.ssid===selected))add(selected,selected+'（已选择，当前未发现）');"
"add('manual','手动输入隐藏网络');list.value=selected;chooseWifi();"
"$('scan_status').textContent=d.networks.length?'请选择网络后填写密码':'未发现网络，可刷新或手动输入';"
"}catch(e){const list=$('wifi_list');list.replaceChildren();"
"if(selected){const o=document.createElement('option');o.value=selected;o.textContent=selected;list.appendChild(o);}"
"const o=document.createElement('option');o.value='manual';o.textContent='手动输入网络名称';list.appendChild(o);"
"list.value=selected||'manual';chooseWifi();$('scan_status').textContent='扫描失败，请刷新重试或手动输入';"
"}finally{$('scan').disabled=false;}}"

"const userTypes={mobile:'手机号',username:'用户名',email:'邮箱',login:'登录账号',srcId:'来源用户 ID'};"
"function updateUserType(){const type=$('utype').value;const same=type===savedUserType;"
"$('owner_label').textContent='纪要归属'+(userTypes[type]||'账号');"
"$('uval').placeholder=same&&savedOwner?'已设置 '+savedOwner+'，留空不修改':'请输入'+(userTypes[type]||'账号');"
"$('uval').required=!same;$('uval').inputMode=type==='mobile'?'tel':type==='email'?'email':'text';}"
"fetch('/status').then(r=>r.json()).then(d=>{"
"$('ssid').value=d.ssid||'';savedWifi=d.ssid||'';scanWifi();"
"if(d.ssid){$('pass').placeholder='已保存（'+(d.pass_set?'********':'未设置密码')+'），留空不修改'}"
"$('url').value=d.url||'';"
"if(d.ak_set){$('ak').placeholder='已设置 '+d.ak_mask+'，输入新值以更换'}"
"if(d.sk_set){$('sk').placeholder='已设置，留空表示不修改'}"
"savedUserType=d.utype||'mobile';savedOwner=d.uval_mask||'';$('utype').value=savedUserType;updateUserType();$('tmpl').value=d.tmpl||'';"
"$('delete_done').checked=!!d.delete_done;$('upload').checked=!!d.upload;"
"const current={wifi:d.ssid||'未设置',password:d.pass_set?'已设置（********）':'未设置',"
"service:d.url||'未设置',ak:d.ak_mask||'未设置',sk:d.sk_set?'已设置（********）':'未设置',"
"type:userTypes[d.utype]||d.utype||'未设置',owner:d.uval_mask||'未设置',template:d.tmpl||'默认模板',"
"upload:d.upload?'已开启':'未开启',cleanup:d.delete_done?'已开启':'已关闭'};"
"Object.entries(current).forEach(([k,v])=>{$('current_'+k).textContent=v;});"
"$('status').innerText='设备版本 '+d.ver+' · '+(d.sd?'预计还可录 '+d.free_min+' 分钟':'SD 卡不可用')+' · '+d.ap;}).catch(()=>{$('status').textContent='读取配置失败，请刷新页面';document.querySelectorAll('dd').forEach(e=>e.textContent='读取失败');scanWifi();});"
"const esc=s=>encodeURIComponent(s);"
"function save(){"
"if($('utype').value!==savedUserType&&!$('uval').value.trim()){const m=$('msg');m.style.display='block';m.className='bad';m.textContent='更换用户类型后，请填写对应的归属账号';return;}"
"const b='ssid='+esc($('ssid').value)+'&pass='+esc($('pass').value)"
"+'&url='+esc($('url').value)+'&ak='+esc($('ak').value)"
"+'&sk='+esc($('sk').value)+'&uval='+esc($('uval').value)"
"+'&utype='+esc($('utype').value)+'&upload='+($('upload').checked?1:0)+'&tmpl='+esc($('tmpl').value)+'&delete_done='+($('delete_done').checked?1:0);"
"fetch('/save',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:b})"
".then(r=>r.json()).then(d=>{"
"const m=$('msg');m.style.display='block';"
"if(d.ok){m.className='ok';m.innerHTML='✅ 已保存，设备 3 秒后自动重启。<br>请等待 20 秒后查看设备指示灯变为待机';}"
"else{m.className='bad';m.textContent='❌ 保存失败：'+(d.err||'请重试')}}).catch(e=>{"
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

    char ak_mask[32] = "", owner_mask[32] = "";
    if (c->ak[0]) {
        size_t len = strlen(c->ak);
        if (len <= 8) snprintf(ak_mask, sizeof(ak_mask), "********");
        else snprintf(ak_mask, sizeof(ak_mask), "%.4s****%.4s", c->ak, c->ak + len - 4);
    }
    if (c->user_value[0]) {
        size_t len = strlen(c->user_value);
        if (len <= 4) snprintf(owner_mask, sizeof(owner_mask), "****");
        else snprintf(owner_mask, sizeof(owner_mask), "****%.4s", c->user_value + len - 4);
    }
    uint64_t total_bytes = 0, free_bytes = 0;
    bool sd_ok = esp_vfs_fat_info("/sdcard", &total_bytes, &free_bytes) == ESP_OK;
    cJSON *json = cJSON_CreateObject();
    if (!json) return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(json, "ssid", c->wifi_ssid);
    cJSON_AddBoolToObject(json, "pass_set", c->wifi_pass[0] != 0);
    cJSON_AddStringToObject(json, "url", c->base_url);
    cJSON_AddBoolToObject(json, "ak_set", c->ak[0] != 0);
    cJSON_AddStringToObject(json, "ak_mask", ak_mask);
    cJSON_AddBoolToObject(json, "sk_set", c->sk[0] != 0);
    cJSON_AddStringToObject(json, "uval_mask", owner_mask);
    cJSON_AddStringToObject(json, "utype", c->user_type);
    cJSON_AddStringToObject(json, "tmpl", c->template_code);
    cJSON_AddBoolToObject(json, "upload", c->upload_enable);
    cJSON_AddBoolToObject(json, "delete_done", c->delete_after_success);
    cJSON_AddStringToObject(json, "ver", esp_app_get_description()->version);
    cJSON_AddBoolToObject(json, "sd", sd_ok);
    cJSON_AddNumberToObject(json, "free_min", sd_ok ? free_bytes / (64000ULL * 60) : 0);
    cJSON_AddStringToObject(json, "ap", ap_ssid);
    char *body = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    if (!body) return ESP_ERR_NO_MEM;
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
    cJSON_free(body);
    return err;
}

static esp_err_t h_wifi_scan(httpd_req_t *req)
{
    wifi_scan_config_t config = {
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active = { .min = 100, .max = 150 },
    };
    uint16_t count = 32;
    wifi_ap_record_t *records = calloc(count, sizeof(*records));
    if (!records) return ESP_ERR_NO_MEM;
    esp_err_t err = esp_wifi_scan_start(&config, true);
    if (err == ESP_OK) err = esp_wifi_scan_get_ap_records(&count, records);
    if (err != ESP_OK) {
        esp_wifi_clear_ap_list();
        free(records);
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_send(req, "Scan failed", HTTPD_RESP_USE_STRLEN);
    }
    cJSON *root = cJSON_CreateObject();
    cJSON *networks = root ? cJSON_AddArrayToObject(root, "networks") : NULL;
    if (!networks) {
        cJSON_Delete(root);
        free(records);
        return ESP_ERR_NO_MEM;
    }
    for (uint16_t i = 0; i < count; ++i) {
        if (!records[i].ssid[0] || strcmp((char *)records[i].ssid, ap_ssid) == 0) continue;
        bool duplicate = false;
        for (uint16_t j = 0; j < i; ++j) {
            if (strcmp((char *)records[i].ssid, (char *)records[j].ssid) == 0) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) continue;
        cJSON *network = cJSON_CreateObject();
        if (!network) continue;
        cJSON_AddStringToObject(network, "ssid", (char *)records[i].ssid);
        cJSON_AddNumberToObject(network, "rssi", records[i].rssi);
        cJSON_AddItemToArray(networks, network);
    }
    free(records);
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) return ESP_ERR_NO_MEM;
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    err = httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
    cJSON_free(body);
    return err;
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

    char user_type[16], user_value[192];
    bool has_type = form_get(body, "utype", user_type, sizeof(user_type));
    bool has_value = form_get(body, "uval", user_value, sizeof(user_value)) && user_value[0];
    if (has_type) {
        bool valid = strcmp(user_type, "mobile") == 0 || strcmp(user_type, "username") == 0 ||
                     strcmp(user_type, "email") == 0 || strcmp(user_type, "login") == 0 ||
                     strcmp(user_type, "srcId") == 0;
        if (!valid || (strcmp(user_type, app_cfg_get()->user_type) != 0 && !has_value)) {
            httpd_resp_set_type(req, "application/json");
            return httpd_resp_send(req, "{\"ok\":false,\"err\":\"用户类型无效或缺少对应归属账号\"}", HTTPD_RESP_USE_STRLEN);
        }
    }

    /* 明文回显字段: 空=清除回默认; 密钥类(pass/sk/ak): 空=保持不变 */
    if (form_get(body, "ssid", val, sizeof(val)) && val[0]) fail |= app_cfg_set("ssid", val);
    if (form_get(body, "pass", val, sizeof(val)) && val[0]) fail |= app_cfg_set("pass", val);

    if (form_get(body, "url",  val, sizeof(val))) fail |= app_cfg_set("url",  val);
    if (form_get(body, "ak",   val, sizeof(val)) && val[0]) fail |= app_cfg_set("ak", val);
    if (form_get(body, "sk",   val, sizeof(val)) && val[0]) fail |= app_cfg_set("sk", val);
    if (has_type) fail |= app_cfg_set("utype", user_type);
    if (form_get(body, "uval", val, sizeof(val)) && val[0]) fail |= app_cfg_set("uval", val);
    if (form_get(body, "tmpl", val, sizeof(val))) fail |= app_cfg_set("tmpl", val);
    if (form_get(body, "upload", val, sizeof(val))) fail |= app_cfg_set_upload(strcmp(val, "1") == 0);
    if (form_get(body, "delete_done", val, sizeof(val))) {
        fail |= app_cfg_set_delete_after_success(strcmp(val, "1") == 0);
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

    /* 扫描需要保留 STA 接口，配置期间暂停自动重连。 */
    wifi_sta_pause_reconnect();
    esp_wifi_stop();
    esp_netif_t *ap = esp_netif_create_default_wifi_ap();

    wifi_config_t wc = { 0 };
    strlcpy((char *)wc.ap.ssid, ap_ssid, sizeof(wc.ap.ssid));
    wc.ap.ssid_len = strlen(ap_ssid);
    wc.ap.channel = 1;
    wc.ap.max_connection = 2;
    wc.ap.authmode = WIFI_AUTH_OPEN;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());

    httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
    hc.max_open_sockets = 2;          /* 内存紧张, 够手机单个连接用 */
    hc.stack_size = 4096;
    hc.server_port = 80;
    httpd_handle_t server = NULL;
    if (httpd_start(&server, &hc) != ESP_OK) {
        ESP_LOGE(TAG, "Web 服务启动失败!");
        goto cleanup;
    }

    httpd_uri_t u;
    /* 主页与状态/保存 */
    u.uri = "/";        u.method = HTTP_GET;  u.handler = h_index;  httpd_register_uri_handler(server, &u);
    u.uri = "/status";  u.method = HTTP_GET;  u.handler = h_status; httpd_register_uri_handler(server, &u);
    u.uri = "/save";    u.method = HTTP_POST; u.handler = h_save;   httpd_register_uri_handler(server, &u);
    u.uri = "/wifi/scan"; u.method = HTTP_GET; u.handler = h_wifi_scan; httpd_register_uri_handler(server, &u);
    /* 强制弹窗探测路径 */
    u.method = HTTP_GET; u.handler = h_redirect;
    u.uri = "/generate_204";                  httpd_register_uri_handler(server, &u);
    u.uri = "/hotspot-detect.html";           httpd_register_uri_handler(server, &u);
    u.uri = "/library/test/success.html";     httpd_register_uri_handler(server, &u);
    u.uri = "/connecttest.txt";               httpd_register_uri_handler(server, &u);

    /* 阻塞在此, 直到 save 触发 esp_restart() */
    while (!stop_requested) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    httpd_stop(server);
cleanup:
    esp_wifi_scan_stop();
    esp_wifi_stop();
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_netif_destroy_default_wifi(ap);
    esp_wifi_start();
    wifi_sta_resume_reconnect();
    stop_requested = false;
}
