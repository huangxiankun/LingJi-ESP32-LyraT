/*
 * ainote_api.c — 聆记(ai-note-data) API 全链路实现
 *
 * 依据《第三方系统接入指引》v1.0 (2026-08-25):
 *   - 两阶段鉴权: Basic(ak:sk) -> tokenC (缓存 240s, 官方建议 4 分钟)
 *   - x-office-sign = md5(aoneId+nid+fileMd5+fileSize+duration+fileType) 小写hex
 *   - S3 PUT 必带 Content-Type / x-amz-meta-file-md5 / x-amz-meta-duration
 *   - 聆记状态: 1新建 2转写中 3完成 4部分失败 5全部失败 6重新生成中
 */
#include <string.h>
#include <strings.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include "freertos/semphr.h"
#include <sys/stat.h>
#include "esp_log.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_http_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mini_json.h"
#include "mbedtls/base64.h"
#include "esp_rom_md5.h"    /* mbedTLS 已移除 MD5, 改用芯片 ROM 自带实现 */
#include "ainote_cert.h"   /* 私有部署服务端证书, 走正式 TLS 链校验 */
#include "ainote_api.h"

static const char *TAG = "ainote";

/* ETag 是否保留双引号: 文档 5.4.3.2 注明 "含双引号", 默认保留;
 * 若 statusNotify 返回 300012, 先切到 0 试 (服务端可能已 strip) */
#ifndef AINOTE_ETAG_KEEP_QUOTES
#define AINOTE_ETAG_KEEP_QUOTES 1
#endif

#define HTTP_BUF_SZ   (8 * 1024)

static ainote_cfg_t s_cfg;
static char s_token[2048];              /* tokenC 缓存 */
static int64_t s_token_expire_ms = 0;   /* 失效时间戳 */

static atomic_bool paused;
static SemaphoreHandle_t socket_lock;
static int active_socket = -1;

void ainote_pause(bool pause)
{
    paused = pause;
    if (pause && socket_lock) {
        xSemaphoreTake(socket_lock, portMAX_DELAY);
        if (active_socket >= 0) shutdown(active_socket, SHUT_RDWR);
        xSemaphoreGive(socket_lock);
    }
}

/* The upload worker owns cleanup. Control keys only interrupt socket I/O. */
static void close_client(esp_http_client_handle_t client)
{
    xSemaphoreTake(socket_lock, portMAX_DELAY);
    active_socket = -1;
    xSemaphoreGive(socket_lock);
    esp_http_client_cleanup(client);
}

/* ---------------- 基础 HTTP 封装 ---------------- */

static int64_t now_ms(void)
{
    return (int64_t)esp_timer_get_time() / 1000;   /* esp_timer 高精度 */
}

typedef struct {
    char *body;
    int   body_len;
    bool overflow;
    int   cap;
    char  etag[80];                      /* HTTP_CLIENT_EVENT_HEADER 截获 */
} http_ctx_t;

static esp_err_t http_evt(esp_http_client_event_t *evt)
{
    http_ctx_t *ctx = (http_ctx_t *)evt->user_data;
    switch (evt->event_id) {
    case HTTP_EVENT_ON_CONNECTED:
        xSemaphoreTake(socket_lock, portMAX_DELAY);
        active_socket = esp_http_client_get_socket(evt->client);
        if (paused && active_socket >= 0) shutdown(active_socket, SHUT_RDWR);
        xSemaphoreGive(socket_lock);
        break;
    case HTTP_EVENT_DISCONNECTED:
        xSemaphoreTake(socket_lock, portMAX_DELAY);
        active_socket = -1;
        xSemaphoreGive(socket_lock);
        break;
    case HTTP_EVENT_ON_HEADER:
        /* IDF v5.5: 响应头经 header_key/header_value 传递, evt->data 为 NULL */
        if (evt->header_key && evt->header_value &&
            strcasecmp(evt->header_key, "etag") == 0) {
            strlcpy(ctx->etag, evt->header_value, sizeof(ctx->etag));
        }
        break;
    case HTTP_EVENT_ON_DATA:
        if (ctx->body && evt->data_len > 0) {
            if (ctx->body_len + evt->data_len < ctx->cap) {
                memcpy(ctx->body + ctx->body_len, evt->data, evt->data_len);
                ctx->body_len += evt->data_len;
                ctx->body[ctx->body_len] = 0;
            } else {
                ctx->overflow = true;
                ESP_LOGW(TAG, "响应超长(%d+%d>%d)截断", ctx->body_len, evt->data_len, ctx->cap);
            }
        }
        break;
    default:
        break;
    }
    return ESP_OK;
}

/**
 * 通用请求
 * @param method   HTTP 方法
 * @param url      完整 URL
 * @param hdrs     附加头 (成对 key/value, NULL 结尾数组)
 * @param body     请求体(可为 NULL); form=true 时按 x-www-form-urlencoded 发
 * @param out_resp 响应体(JSON 字符串, 需 >=HTTP_BUF_SZ)
 * @param out_etag 截获的响应 ETag(可 NULL)
 */
static esp_err_t http_req(esp_http_client_method_t method, const char *url,
                          const char **hdrs, const char *body, bool form,
                          char *out_resp, char *out_etag)
{
    http_ctx_t ctx = { .body = out_resp, .body_len = 0, .cap = HTTP_BUF_SZ, .etag = {0} };
    out_resp[0] = 0;

    esp_http_client_config_t cfg = {
        .url = url,
        .method = method,
        .event_handler = http_evt,
        .user_data = &ctx,
        .timeout_ms = 30000,
        .cert_pem = AINOTE_SERVER_CERT_PEM,   /* 私有部署自签证书, TLS 链校验 */
        .skip_cert_common_name_check = true,  /* 证书 CN≠IP, 仅跳过主机名匹配 */
        .keep_alive_enable = true,
        .buffer_size = 4096,      /* 默认 512 太小: 响应头解析溢出 */
        .buffer_size_tx = 4096,   /* 默认 1024 太小: Bearer JWT 头>1KB 会截断请求 */
    };
    if (paused) return ESP_ERR_INVALID_STATE;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    ESP_RETURN_ON_FALSE(c != NULL, ESP_FAIL, TAG, "client init");

    if (form) esp_http_client_set_header(c, "Content-Type", "application/x-www-form-urlencoded");
    else      esp_http_client_set_header(c, "Content-Type", "application/json");

    for (int i = 0; hdrs && hdrs[i] && hdrs[i + 1]; i += 2) {
        esp_http_client_set_header(c, hdrs[i], hdrs[i + 1]);
    }

    esp_err_t err = ESP_OK;
    if (body) {
        err = esp_http_client_set_post_field(c, body, strlen(body));
    }
    if (err == ESP_OK) {
        err = esp_http_client_perform(c);
    }
    if (ctx.overflow) {
        close_client(c);
        return ESP_ERR_INVALID_SIZE;
    }
    int status = esp_http_client_get_status_code(c);
    if (err == ESP_OK) {
        if (out_etag) strlcpy(out_etag, ctx.etag, 80);
        if (status >= 200 && status < 300 && ctx.body_len > 0) {
            ESP_LOGD(TAG, "HTTP %d", status);
            close_client(c);
            return ESP_OK;
        }
        ESP_LOGE(TAG, "HTTP %d", status);
        close_client(c);
        return ESP_ERR_INVALID_RESPONSE;      /* 业务错误码已在响应体里, 由调用方解析 */
    }
    ESP_LOGE(TAG, "HTTP err %s", esp_err_to_name(err));
    close_client(c);
    return err;
}

/* ---------------- 工具 ---------------- */

/** JSON 字符串转义 (ETag 带双引号, 直接拼接会产生非法 JSON) */
static void json_escape(const char *in, char *out, size_t cap)
{
    size_t o = 0;
    for (const char *p = in; *p && o + 2 < cap; p++) {
        if (*p == '"' || *p == '\\') {
            out[o++] = '\\';
        }
        out[o++] = *p;
    }
    out[o] = 0;
}

/** 还原 JSON 转义 (服务器返回的 eTag 可能是 \"abc\" 形式) */
static void json_unescape(char *s)
{
    char *d = s;
    for (const char *p = s; *p; p++) {
        if (*p == '\\' && (p[1] == '"' || p[1] == '\\')) {
            p++;
        }
        *d++ = *p;
    }
    *d = 0;
}

static void md5_hex(const unsigned char in[16], char out[33])
{
    for (int i = 0; i < 16; i++) sprintf(out + i * 2, "%02x", in[i]);
    out[32] = 0;
}

/** x-office-sign = md5(aoneId + nid + fileMd5 + fileSize + duration + fileType) */
static void office_sign(const char *aone_id, const char *nid, const char *file_md5,
                        long file_size, long duration, int file_type, char out[33])
{
    char src[512];
    snprintf(src, sizeof(src), "%s%s%s%ld%ld%d", aone_id, nid, file_md5,
             file_size, duration, file_type);
    unsigned char d[16];
    {
        md5_context_t md;
        esp_rom_md5_init(&md);
        esp_rom_md5_update(&md, src, (uint32_t)strlen(src));
        esp_rom_md5_final(d, &md);
    }
    md5_hex(d, out);
}

/** 流式计算文件 MD5 (8KB 分块, 兼容无 PSRAM 小堆设备) */
static esp_err_t file_md5(const char *path, char out[33])
{
    FILE *f = fopen(path, "rb");
    ESP_RETURN_ON_FALSE(f != NULL, ESP_FAIL, TAG, "open %s", path);
    md5_context_t md;
    esp_rom_md5_init(&md);
    char *buf = malloc(8 * 1024);
    if (buf == NULL) {
        fclose(f);
        ESP_LOGE(TAG, "MD5 缓冲分配失败(8KB), 空闲堆不足");
        return ESP_ERR_NO_MEM;
    }
    size_t n, bytes = 0;
    int64_t report_at = now_ms();
    ESP_LOGI(TAG, "开始校验录音文件 MD5");
    while (!paused && (n = fread(buf, 1, 8 * 1024, f)) > 0) {
        esp_rom_md5_update(&md, buf, (uint32_t)n);
        bytes += n;
        if (now_ms() - report_at >= 5000) {
            ESP_LOGI(TAG, "文件校验进度 %u KiB", (unsigned)(bytes / 1024));
            report_at = now_ms();
        }
    }
    bool read_failed = ferror(f);
    free(buf);
    fclose(f);
    if (paused) return ESP_ERR_INVALID_STATE;
    if (read_failed) return ESP_FAIL;
    ESP_LOGI(TAG, "录音文件校验完成");
    unsigned char d[16];
    esp_rom_md5_final(d, &md);
    md5_hex(d, out);
    return ESP_OK;
}

/** 从响应 JSON 提取 code 字段; 200 返回 ESP_OK */
static esp_err_t check_code(const char *resp)
{
    char code[16];
    if (!mj_get_string(resp, "code", code, sizeof(code))) {
        ESP_LOGE(TAG, "响应无 code 字段");
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (strcmp(code, "200") == 0) return ESP_OK;

    ESP_LOGE(TAG, "服务返回业务错误");
    return ESP_ERR_INVALID_RESPONSE;
}

/* ---------------- 鉴权 ---------------- */

/** Basic Base64(ak:sk) */
static void basic_auth(char *out, size_t cap)
{
    char pair[256];
    snprintf(pair, sizeof(pair), "%s:%s", s_cfg.ak, s_cfg.sk);
    size_t olen = 0;
    unsigned char b64[192];
    mbedtls_base64_encode(b64, sizeof(b64), &olen, (const unsigned char *)pair, strlen(pair));
    b64[olen] = 0;
    snprintf(out, cap, "Basic %s", (char *)b64);
}

/** 获取 tokenC (240s 缓存, 官方建议 TTL 4 分钟) */
static esp_err_t get_token(char *token, size_t cap)
{
    if (s_token[0] && now_ms() < s_token_expire_ms) {
        strlcpy(token, s_token, cap);
        return ESP_OK;
    }

    char url[256], body[128], auth[256], resp[HTTP_BUF_SZ];
    snprintf(url, sizeof(url), "%s/ai-note-data%s", s_cfg.base_url, AINOTE_PATH_GET_TOKEN);
    snprintf(body, sizeof(body), "userType=%s&userValue=%s", s_cfg.user_type, s_cfg.user_value);
    basic_auth(auth, sizeof(auth));

    const char *hdrs[] = { "Authorization", auth, NULL };
    ESP_RETURN_ON_ERROR(http_req(HTTP_METHOD_POST, url, hdrs, body, true, resp, NULL),
                        TAG, "getTokenC");

    if (!mj_get_string(resp, "tokenC", s_token, sizeof(s_token))) {
        ESP_LOGE(TAG, "tokenC 解析失败");
        return ESP_FAIL;
    }
    strlcpy(token, s_token, cap);
    s_token_expire_ms = now_ms() + 240 * 1000;
    ESP_LOGI(TAG, "tokenC 获取成功(缓存240s)");
    return ESP_OK;
}

/** 取(缓存内)token 并重拼 Bearer 头。
 *  tokenC 仅 5 分钟有效: 长录音+慢速上传场景下, 各业务步骤调用前必须刷新,
 *  否则到 statusNotify/complete 时 token 已过期(800007) */
static esp_err_t fresh_auth(char *auth, size_t cap)
{
    char tok[2048];
    ESP_RETURN_ON_ERROR(get_token(tok, sizeof(tok)), TAG, "tokenC 刷新");
    snprintf(auth, cap, "Bearer %s", tok);
    return ESP_OK;
}

/* ---------------- 业务接口 ---------------- */

/** 从 JWT(tokenC) payload 解出指定字段 (如文档 0.7: 签名用 aoneId = payload 的 id 字段) */
static bool jwt_payload_get(const char *jwt, const char *key, char *out, size_t cap)
{
    const char *p1 = strchr(jwt, '.');
    const char *p2 = p1 ? strchr(p1 + 1, '.') : NULL;
    if (!p1 || !p2) {
        return false;
    }
    size_t seg = (size_t)(p2 - (p1 + 1));
    if (seg == 0 || seg > 1023) {
        return false;
    }
    char b64[1028] = { 0 };
    memcpy(b64, p1 + 1, seg);
    for (char *q = b64; *q; q++) {          /* base64url -> base64 */
        if (*q == '-') *q = '+';
        else if (*q == '_') *q = '/';
    }
    size_t l = strlen(b64);
    while (l % 4) {
        b64[l++] = '=';
    }
    unsigned char payload[1024];
    size_t olen = 0;
    if (mbedtls_base64_decode(payload, sizeof(payload) - 1, &olen,
                               (const unsigned char *)b64, strlen(b64)) != 0) {
        return false;
    }
    payload[olen] = 0;
    return mj_get_string((const char *)payload, key, out, cap);
}

static esp_err_t create_note(const char *token, const char *title, long long rec_time_ms,
                             char *nid, size_t nid_cap, char *aone_id, size_t aone_cap)
{
    char url[256], body[320], resp[HTTP_BUF_SZ], auth[2200];
    snprintf(url, sizeof(url), "%s/ai-note-data%s", s_cfg.base_url, AINOTE_PATH_CREATE);
    snprintf(auth, sizeof(auth), "Bearer %s", token);

    int pos = snprintf(body, sizeof(body), "{\"title\":\"%s\"", title);
    if (rec_time_ms > 0) {
        pos += snprintf(body + pos, sizeof(body) - pos, ",\"recordTime\":%lld", rec_time_ms);
    }
    if (s_cfg.template_code[0]) {
        pos += snprintf(body + pos, sizeof(body) - pos,
                        ",\"templateCode\":\"%s\"", s_cfg.template_code);
    }
    snprintf(body + pos, sizeof(body) - pos, "}");

    const char *hdrs[] = { "Authorization", auth, NULL };
    ESP_RETURN_ON_ERROR(http_req(HTTP_METHOD_POST, url, hdrs, body, false, resp, NULL),
                        TAG, "create");

    if (!mj_get_string(resp, "nid", nid, nid_cap) || !nid[0]) {
        ESP_LOGE(TAG, "nid 缺失");
        return ESP_FAIL;
    }
    /* 实测部分部署 create 不回 aoneId(null), 允许为空, 由调用方从 tokenC 解 */
    if (!mj_get_string(resp, "aoneId", aone_id, aone_cap)) {
        aone_id[0] = 0;
    }
    ESP_LOGI(TAG, "聆记创建成功 nid=%s", nid);
    return ESP_OK;
}

/** PUT 文件的一个区间到预签名 URL (流式: 8KB 边读边发, 无 PSRAM 小堆可用)
 *  签名在 URL 内, 不带 Authorization; 必带 3 个 meta 头
 *  @param f   已打开的文件指针, 调用前需 fseek 到起始偏移
 */
static esp_err_t put_presigned_stream(const char *url, FILE *f, size_t len,
                                      const char *content_type, const char *file_md5, long duration,
                                      char *etag_out, size_t etag_cap);

/* Only numerical diagnostics: never log signed URLs, headers or response bodies. */
static void log_upload_network(void)
{
    wifi_ap_record_t ap;
    esp_err_t err = esp_wifi_sta_get_ap_info(&ap);
    ESP_LOGI(TAG, "上传网络 connected=%d rssi=%d channel=%u heap=%u largest=%u",
             err == ESP_OK, err == ESP_OK ? ap.rssi : 0,
             err == ESP_OK ? (unsigned)ap.primary : 0,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    wifi_mode_t mode = WIFI_MODE_NULL;
    wifi_ps_type_t ps = WIFI_PS_NONE;
    wifi_phy_mode_t phy;
    wifi_bandwidth_t bandwidth;
    int8_t power = 0;
    esp_err_t mode_err = esp_wifi_get_mode(&mode);
    esp_err_t ps_err = esp_wifi_get_ps(&ps);
    esp_err_t phy_err = esp_wifi_sta_get_negotiated_phymode(&phy);
    esp_err_t bw_err = esp_wifi_get_bandwidth(WIFI_IF_STA, &bandwidth);
    esp_err_t power_err = esp_wifi_get_max_tx_power(&power);
    const char *phy_name = "unknown";
    if (phy_err == ESP_OK) {
        switch (phy) {
        case WIFI_PHY_MODE_11B: phy_name = "11b"; break;
        case WIFI_PHY_MODE_11G: phy_name = "11g"; break;
        case WIFI_PHY_MODE_HT20: phy_name = "11n-20MHz"; break;
        case WIFI_PHY_MODE_HT40: phy_name = "11n-40MHz"; break;
        default: break;
        }
    }
    ESP_LOGI(TAG, "上传链路 mode=%d power_save=%d phy=%s bandwidth=%d tx_power_qdbm=%d min_heap=%u stack_free=%u",
             mode_err == ESP_OK ? (int)mode : -1,
             ps_err == ESP_OK ? (int)ps : -1, phy_name,
             bw_err == ESP_OK ? (int)bandwidth : -1,
             power_err == ESP_OK ? (int)power : -1,
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
}

static void log_upload_route(esp_http_client_handle_t client)
{
    struct sockaddr_in peer;
    socklen_t size = sizeof(peer);
    if (getpeername(esp_http_client_get_socket(client), (struct sockaddr *)&peer, &size) != 0 ||
        peer.sin_family != AF_INET) return;
    esp_netif_ip_info_t local;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!sta || esp_netif_get_ip_info(sta, &local) != ESP_OK) return;
    uint32_t ip = ntohl(peer.sin_addr.s_addr);
    bool same_subnet = (peer.sin_addr.s_addr & local.netmask.addr) == (local.ip.addr & local.netmask.addr);
    bool private_ip = (ip >> 24) == 10 || (ip >> 20) == 0xac1 || (ip >> 16) == 0xc0a8;
    ESP_LOGI(TAG, "上传目标 route=%s port=%u",
             same_subnet ? "same_subnet" : private_ip ? "private_routed" : "public_or_other",
             (unsigned)ntohs(peer.sin_port));
}

/** 单次 PUT 尝试 (8KB 边读边发, 带进度日志) */
static esp_err_t put_once(const char *url, FILE *f, size_t len,
                           const char *content_type, const char *file_md5, long duration,
                           char *etag_out, size_t etag_cap)
{
    http_ctx_t ctx = { .body = NULL, .body_len = 0, .cap = 0, .etag = {0} };
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_PUT,
        .event_handler = http_evt,
        .user_data = &ctx,
        .timeout_ms = 30000,
        .cert_pem = AINOTE_SERVER_CERT_PEM,   /* 同一私有部署域, 链校验 */
        .skip_cert_common_name_check = true,
        .buffer_size = 4096,      /* S3 预签名 URL 请求行近千字符, 默认 1024 会截断 */
        .buffer_size_tx = 4096,
    };
    if (paused) return ESP_ERR_INVALID_STATE;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    ESP_RETURN_ON_FALSE(c != NULL, ESP_FAIL, TAG, "init");

    esp_http_client_set_header(c, "Content-Type", content_type);
    char md5_hdr[64], dur_hdr[16];
    strlcpy(md5_hdr, file_md5, sizeof(md5_hdr));
    snprintf(dur_hdr, sizeof(dur_hdr), "%ld", duration);
    esp_http_client_set_header(c, "x-amz-meta-file-md5", md5_hdr);
    esp_http_client_set_header(c, "x-amz-meta-duration", dur_hdr);

    char *chunk = malloc(8 * 1024);
    if (chunk == NULL) {
        close_client(c);
        ESP_LOGE(TAG, "上传缓冲分配失败(8KB), 空闲堆不足");
        return ESP_ERR_NO_MEM;
    }

    const int64_t started = now_ms();
    int64_t last_progress = started, sd_ms = 0, send_ms = 0;
    size_t done = 0, last_bytes = 0;
    const char *stage = "connect";
    log_upload_network();
    ESP_LOGI(TAG, "S3 PUT 开始 bytes=%u connect_timeout_ms=30000 io_timeout_ms=120000", (unsigned)len);
    esp_err_t err = esp_http_client_open(c, len);
    int write_result = 0;
    if (err == ESP_OK) {
        esp_http_client_set_timeout_ms(c, 120000);
        log_upload_route(c);
        ESP_LOGI(TAG, "S3 PUT 已连接，开始发送，连接耗时=%lldms",
                 (long long)(now_ms() - started));
        stage = "read_sd";
        while (done < len && !paused) {
            size_t want = len - done > 8192 ? 8192 : len - done;
            int64_t before = now_ms();
            size_t got = fread(chunk, 1, want, f);
            sd_ms += now_ms() - before;
            if (!got) {
                err = ESP_FAIL;
                break;
            }
            stage = "send";
            size_t off = 0;
            while (off < got) {
                before = now_ms();
                write_result = esp_http_client_write(c, chunk + off, got - off);
                send_ms += now_ms() - before;
                if (write_result <= 0) {
                    err = ESP_ERR_HTTP_WRITE_DATA;
                    break;
                }
                off += write_result;
                done += write_result;
            }
            if (err != ESP_OK) break;
            int64_t current = now_ms();
            if (current - last_progress >= 10000 || done == len) {
                ESP_LOGI(TAG, "S3 发送进度 %u/%u bytes，区间速度=%u B/s，SD=%lldms send=%lldms",
                         (unsigned)done, (unsigned)len,
                         (unsigned)((done - last_bytes) * 1000ULL / (current - last_progress + 1)),
                         (long long)sd_ms, (long long)send_ms);
                log_upload_network();
                last_progress = current;
                last_bytes = done;
            }
            stage = "read_sd";
        }
        if (paused) err = ESP_ERR_INVALID_STATE;
        if (err == ESP_OK) {
            stage = "response_headers";
            ESP_LOGI(TAG, "S3 数据发送结束，等待响应");
            if (esp_http_client_fetch_headers(c) < 0) err = ESP_ERR_HTTP_FETCH_HEADER;
        }
    }
    free(chunk);
    int status = esp_http_client_get_status_code(c);
    if (err == ESP_OK && (status < 200 || status >= 300)) err = ESP_ERR_INVALID_RESPONSE;
    if (err != ESP_OK) {
        int tls_code = 0, tls_flags = 0;
        esp_err_t tls_err = esp_http_client_get_and_clear_last_tls_error(c, &tls_code, &tls_flags);
        ESP_LOGE(TAG, "S3 PUT 失败 stage=%s sent=%u/%u elapsed=%lldms err=%s status=%d write_ret=%d socket_errno=%d tls_err=%d tls_code=%d tls_flags=%d",
                 stage, (unsigned)done, (unsigned)len, (long long)(now_ms() - started),
                 esp_err_to_name(err), status, write_result, esp_http_client_get_errno(c),
                 (int)tls_err, tls_code, tls_flags);
        log_upload_network();
    }
    close_client(c);
    if (err != ESP_OK) return err;
    strlcpy(etag_out, ctx.etag, etag_cap);
#if !AINOTE_ETAG_KEEP_QUOTES
    /* 去掉首尾引号 */
    size_t l = strlen(etag_out);
    if (l >= 2 && etag_out[0] == '"' && etag_out[l-1] == '"') {
        memmove(etag_out, etag_out + 1, l - 2);
        etag_out[l - 2] = 0;
    }
#endif
    ESP_RETURN_ON_FALSE(etag_out[0], ESP_FAIL, TAG, "PUT 未拿到 ETag");
    return ESP_OK;
}

/** PUT 到预签名 URL, 带重试:
 *  弱网(2.4G 拥挤)下偶发 TCP reset / 超时, 预签名 URL 有效期内可复用, 重传幂等 */
static esp_err_t put_presigned_stream(const char *url, FILE *f, size_t len,
                                      const char *content_type, const char *file_md5, long duration,
                                      char *etag_out, size_t etag_cap)
{
    long start = ftell(f);
    esp_err_t ret = ESP_FAIL;
    for (int attempt = 1; attempt <= 3 && !paused; attempt++) {
        if (attempt > 1) {
            ESP_LOGW(TAG, "PUT 第 %d/3 次尝试(等 2s 重传)", attempt);
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
        if (paused) return ESP_ERR_INVALID_STATE;
        if (start < 0 || fseek(f, start, SEEK_SET) != 0) return ESP_FAIL;
        ret = put_once(url, f, len, content_type, file_md5, duration, etag_out, etag_cap);
        if (ret == ESP_OK) {
            return ESP_OK;
        }
    }
    return ret;
}

/* ---------------- 主流程 ---------------- */

void ainote_set_cfg(const ainote_cfg_t *cfg)
{
    if (!socket_lock) socket_lock = xSemaphoreCreateMutex();
    configASSERT(socket_lock);
    /* IDF DEBUG/VERBOSE 将请求头写入串口，包括 Authorization。 */
    esp_log_level_set("HTTP_CLIENT", ESP_LOG_NONE);
    esp_log_level_set("HTTP_HEADER", ESP_LOG_NONE);
    esp_log_level_set("HTTP_AUTH", ESP_LOG_NONE);
    memcpy(&s_cfg, cfg, sizeof(s_cfg));
    s_token[0] = 0;    /* 换配置则清 token */
}

esp_err_t ainote_create_recording(time_t wall, ainote_session_t *out)
{
    memset(out, 0, sizeof(*out));
    ESP_RETURN_ON_FALSE(s_cfg.base_url[0] && s_cfg.ak[0], ESP_ERR_INVALID_STATE,
                        TAG, "未注入服务配置(ainote_set_cfg)");

    char token[2048];
    ESP_RETURN_ON_ERROR(get_token(token, sizeof(token)), TAG, "tokenC");

    /* 1. 创建聆记 (recordTime 用真实 Unix 毫秒时间戳; 未对时则省略) */
    long long rec_time_ms = (wall > 1600000000) ? (long long)wall * 1000 : 0;
    ESP_RETURN_ON_ERROR(create_note(token, "会议录音", rec_time_ms,
                                    out->nid, sizeof(out->nid),
                                    out->aone_id, sizeof(out->aone_id)), TAG, "create");

    /* aoneId 兼容: create 未返回时从 tokenC JWT payload 的 id 字段解出 (文档 0.7) */
    if (!out->aone_id[0]) {
        if (!jwt_payload_get(token, "id", out->aone_id, sizeof(out->aone_id))) {
            ESP_LOGE(TAG, "tokenC payload 无 id 字段, 无法计算 x-office-sign");
            return ESP_FAIL;
        }
    }

    return ESP_OK;
}

esp_err_t ainote_upload_recording(const char *wav_path, uint32_t duration_s, ainote_session_t *out)
{
    /* 2. 文件元数据 */
    struct stat st;
    ESP_RETURN_ON_FALSE(stat(wav_path, &st) == 0, ESP_FAIL, TAG, "stat %s", wav_path);
    char wav_md5[33];
    ESP_RETURN_ON_ERROR(file_md5(wav_path, wav_md5), TAG, "md5");

    const char *fname = strrchr(wav_path, '/');
    fname = fname ? fname + 1 : wav_path;
    const char *ctype = "audio/wav";
    long fsize = (long)st.st_size;
    int  ftype = 1;                    /* 1=音频 */
    char sign[33];
    office_sign(out->aone_id, out->nid, wav_md5, fsize, (long)duration_s, ftype, sign);

    char auth[2200], url[512], body[1024], resp[HTTP_BUF_SZ];
    ESP_RETURN_ON_ERROR(fresh_auth(auth, sizeof(auth)), TAG, "上传鉴权");

    if (fsize < AINOTE_SIMPLE_UPLOAD_LIMIT) {
        /* ---- 简单上传 (<5MB) ---- */
        if (fresh_auth(auth, sizeof(auth)) != ESP_OK) {
            ESP_LOGW(TAG, "token 刷新失败, 用现有头继续");
        }
        snprintf(url, sizeof(url), "%s/ai-note-data%s", s_cfg.base_url, AINOTE_PATH_GET_URL);
        snprintf(body, sizeof(body),
                 "{\"nid\":\"%s\",\"fileName\":\"%s\",\"contentType\":\"%s\","
                 "\"fileMd5\":\"%s\",\"duration\":%lu,\"fileType\":%d,\"fileSize\":\"%ld\"}",
                 out->nid, fname, ctype, wav_md5, (unsigned long)duration_s, ftype, fsize);
        const char *hdrs[] = { "Authorization", auth, "x-office-sign", sign, NULL };
        ESP_RETURN_ON_ERROR(http_req(HTTP_METHOD_POST, url, hdrs, body, false, resp, NULL),
                            TAG, "getUrl");
        ESP_RETURN_ON_ERROR(check_code(resp), TAG, "getUrl 业务错误(100703=签名错)");

        /* uploadUrl 是长预签名 URL, 动态分配 */
        char *up = malloc(4096);
        ESP_RETURN_ON_FALSE(up != NULL, ESP_ERR_NO_MEM, TAG, "up url 分配失败");
        if (!mj_get_string(resp, "uploadUrl", up, 4096) ||
            !mj_get_string(resp, "uploadId", out->upload_id, sizeof(out->upload_id)) ||
            !out->upload_id[0]) {
            free(up);
            ESP_LOGE(TAG, "uploadUrl/uploadId 缺失");
            return ESP_FAIL;
        }

        /* 流式 PUT: 不再把整个文件读进内存(无 PSRAM 小堆设备) */
        FILE *f = fopen(wav_path, "rb");
        if (f == NULL) {
            free(up);
            ESP_LOGE(TAG, "open %s 失败", wav_path);
            return ESP_FAIL;
        }
        {
            esp_err_t ret = put_presigned_stream(up, f, fsize, ctype, wav_md5, duration_s,
                                                  out->etag, sizeof(out->etag));
            fclose(f);
            free(up);
            ESP_RETURN_ON_ERROR(ret, TAG, "简单上传 PUT");
        }
        ESP_LOGI(TAG, "简单上传完成");
    } else {
        /* ---- 分片上传 (>=5MB) ---- */
        if (fresh_auth(auth, sizeof(auth)) != ESP_OK) {
            ESP_LOGW(TAG, "token 刷新失败, 用现有头继续");
        }
        snprintf(url, sizeof(url), "%s/ai-note-data%s", s_cfg.base_url, AINOTE_PATH_MP_INITIATE);
        snprintf(body, sizeof(body),
                 "{\"nid\":\"%s\",\"fileName\":\"%s\",\"fileMd5\":\"%s\","
                 "\"fileSize\":%ld,\"duration\":%lu,\"fileType\":%d,"
                 "\"contentType\":\"%s\",\"chunkSize\":%d}",
                 out->nid, fname, wav_md5, fsize, (unsigned long)duration_s, ftype,
                 ctype, AINOTE_CHUNK_SIZE);
        const char *hdrs[] = { "Authorization", auth, "x-office-sign", sign, NULL };
        ESP_RETURN_ON_ERROR(http_req(HTTP_METHOD_POST, url, hdrs, body, false, resp, NULL),
                            TAG, "initiate");
        ESP_RETURN_ON_ERROR(check_code(resp), TAG, "initiate 业务错误(100703=签名错)");

        if (!mj_get_string(resp, "uploadId", out->upload_id, sizeof(out->upload_id))) {
            ESP_LOGE(TAG, "uploadId 缺失");
            return ESP_FAIL;
        }
        long total_l = 0;
        if (!mj_get_int(resp, "totalChunks", &total_l) || total_l <= 0 || total_l > 4096) {
            ESP_LOGE(TAG, "totalChunks 异常");
            return ESP_FAIL;
        }
        int total = (int)total_l;
        ESP_LOGI(TAG, "分片上传初始化: %d 片", total);

        /* 每次只取即将上传的一片，响应大小与会议长度无关。 */
        ESP_RETURN_ON_FALSE(fsize > 0 && total == 1 + (fsize - 1) / AINOTE_CHUNK_SIZE,
                            ESP_ERR_INVALID_SIZE, TAG, "文件大小与分片数不一致");
        FILE *f = fopen(wav_path, "rb");
        ESP_RETURN_ON_FALSE(f != NULL, ESP_FAIL, TAG, "open");
        char (*etags)[64] = calloc(total, sizeof(*etags));
        char *purl = malloc(4096);
        esp_err_t ret = etags && purl ? ESP_OK : ESP_ERR_NO_MEM;
        snprintf(url, sizeof(url), "%s/ai-note-data%s", s_cfg.base_url, AINOTE_PATH_MP_BATCH_URLS);
        const char *hdrs2[] = { "Authorization", auth, NULL };
        for (int part = 1; ret == ESP_OK && part <= total; part++) {
            if (paused) { ret = ESP_ERR_INVALID_STATE; break; }
            snprintf(body, sizeof(body),
                     "{\"nid\":\"%s\",\"uploadId\":\"%s\",\"fileName\":\"%s\","
                     "\"partRange\":\"%d-%d\",\"totalChunks\":%d}",
                     out->nid, out->upload_id, fname, part, part, total);
            ret = fresh_auth(auth, sizeof(auth));
            if (ret != ESP_OK) break;
            ret = http_req(HTTP_METHOD_POST, url, hdrs2, body, false, resp, NULL);
            if (ret != ESP_OK) break;
            ret = check_code(resp);
            if (ret != ESP_OK) break;
            const char *parts = mj_find(resp, "partInfos");
            long number = 0;
            if (!parts || *parts != '[' || !mj_get_int(parts, "partCount", &number) ||
                number != part || !mj_get_string(parts, "partUrl", purl, 4096) ||
                strlen(purl) >= 4095) {
                ret = ESP_ERR_INVALID_RESPONSE;
                break;
            }
            long offset = (long)(part - 1) * AINOTE_CHUNK_SIZE;
            long len = fsize - offset;
            if (len > AINOTE_CHUNK_SIZE) len = AINOTE_CHUNK_SIZE;
            ret = put_presigned_stream(purl, f, len, ctype, wav_md5, duration_s,
                                       etags[part - 1], sizeof(*etags));
            if (ret == ESP_OK) ESP_LOGI(TAG, "分片 %d/%d 上传完成", part, total);
        }
        free(purl);
        fclose(f);
        if (ret != ESP_OK) {
            free(etags);
            ESP_RETURN_ON_ERROR(ret, TAG, "分片上传中断");
        }

        /* 与服务端对账: 查询已登记分片, 以服务端记录的 eTag 为准。
         * 若本地截获值与服务端不一致, 直接采用服务端值, 消除 complete 因
         * eTag 不匹配被包装成 500 系统异常的情况 */
        {
            snprintf(url, sizeof(url), "%s/ai-note-data%s", s_cfg.base_url, AINOTE_PATH_MP_UPLOADED);
            snprintf(body, sizeof(body),
                     "{\"nid\":\"%s\",\"uploadId\":\"%s\",\"fileName\":\"%s\"}",
                     out->nid, out->upload_id, fname);
            if (fresh_auth(auth, sizeof(auth)) != ESP_OK) {
                ESP_LOGW(TAG, "token 刷新失败, 用现有头继续");
            }
            const char *hdrs_up[] = { "Authorization", auth, NULL };
            if (http_req(HTTP_METHOD_POST, url, hdrs_up, body, false, resp, NULL) == ESP_OK &&
                check_code(resp) == ESP_OK) {
                const char *up_arr = mj_find(resp, "uploadedParts");
                if (up_arr && *up_arr == '[') {
                    int matched = 0;
                    const char *p = up_arr + 1;
                    char uobj[512];
                    while (mj_array_next(&p, uobj, sizeof(uobj))) {
                        long pn = 0;
                        char ue[80];
                        if (mj_get_int(uobj, "partNumber", &pn) &&
                            pn >= 1 && pn <= total &&
                            mj_get_string(uobj, "eTag", ue, sizeof(ue))) {
                            json_unescape(ue);
                            if (strcmp(ue, etags[pn - 1]) != 0) {
                                ESP_LOGW(TAG, "分片%ld 采用服务端登记的 eTag", pn);
                                strlcpy(etags[pn - 1], ue, 64);
                            }
                            matched++;
                        }
                    }
                    ESP_LOGI(TAG, "服务端已登记 %d/%d 个分片", matched, total);
                    if (matched < total) {
                        ESP_LOGE(TAG, "服务端分片登记不全(%d/%d)!", matched, total);
                    }
                } else {
                    ESP_LOGW(TAG, "uploaded 响应无 uploadedParts");
                }
            } else {
                ESP_LOGW(TAG, "uploaded 对账查询失败, 用本地截获的 eTag 继续");
            }
        }

        /* complete: eTagList 按分片编号顺序; 引号格式两种变体自动兼容
         * (服务端 S3 网关约定未知: 带引号被拒时换去引号重试, 兼偶发 500) */
        snprintf(url, sizeof(url), "%s/ai-note-data%s", s_cfg.base_url, AINOTE_PATH_MP_COMPLETE);
        size_t ebody_cap = strlen(out->nid) + strlen(out->upload_id) + strlen(fname) + 96 + (size_t)total * 132;
        char *ebody = malloc(ebody_cap);
        if (!ebody) {
            free(etags);
            return ESP_ERR_NO_MEM;
        }
        esp_err_t cret = ESP_FAIL;
        for (int variant = 0; variant < 2 && cret != ESP_OK; variant++) {
            int pos = snprintf(ebody, ebody_cap,
                               "{\"nid\":\"%s\",\"uploadId\":\"%s\",\"fileName\":\"%s\",\"eTagList\":[",
                               out->nid, out->upload_id, fname);
            for (int i = 0; i < total; i++) {
                char esc[160];
                if (variant == 0) {
                    json_escape(etags[i], esc, sizeof(esc));   /* 带引号(JSON转义) */
                } else {                                       /* 去引号 */
                    strlcpy(esc, etags[i], sizeof(esc));
                    size_t el = strlen(esc);
                    if (el >= 2 && esc[0] == '"' && esc[el - 1] == '"') {
                        memmove(esc, esc + 1, el - 2);
                        esc[el - 2] = 0;
                    }
                }
                pos += snprintf(ebody + pos, ebody_cap - pos, "%s\"%s\"",
                                i ? "," : "", esc);
            }
            snprintf(ebody + pos, ebody_cap - pos, "]}");

            if (fresh_auth(auth, sizeof(auth)) != ESP_OK) {
                ESP_LOGW(TAG, "token 刷新失败, 用现有头继续");
            }
            const char *hdrs3[] = { "Authorization", auth, NULL };
            cret = http_req(HTTP_METHOD_POST, url, hdrs3, ebody, false, resp, NULL);
            if (cret == ESP_OK) {
                cret = check_code(resp);
            }
            if (cret != ESP_OK && variant == 0) {
                ESP_LOGW(TAG, "complete 带引号格式被拒, 换去引号格式重试");
            }
        }
        free(etags);
        free(ebody);
        ESP_RETURN_ON_ERROR(cret, TAG, "complete 业务错误");
        if (!mj_get_string(resp, "eTag", out->etag, sizeof(out->etag)) || !out->etag[0]) {
            ESP_LOGE(TAG, "complete 未返回 eTag");
            return ESP_FAIL;
        }
        json_unescape(out->etag);   /* 若服务器返回 \"abc\" 形式, 还原为 "abc" */
        ESP_LOGI(TAG, "分片合并完成");
    }

    return ESP_OK;
}

esp_err_t ainote_notify_recording(ainote_session_t *out)
{
    char auth[2200], url[512], body[1024], resp[HTTP_BUF_SZ] = {0};
    /* 3. 通知转写 (eTag 兼容"带引号"与"去引号"两种服务端约定, 300012 时自动换)
     *    eTag 原始值来自 HTTP 响应头, 形如 "abc123" (含双引号),
     *    塞进 JSON 前必须转义, 否则生成非法 JSON */
    snprintf(url, sizeof(url), "%s/ai-note-data%s", s_cfg.base_url, AINOTE_PATH_STATUS_NOTIFY);
    char etag_esc[160], etag_plain[160];
    json_escape(out->etag, etag_esc, sizeof(etag_esc));
    strlcpy(etag_plain, out->etag, sizeof(etag_plain));
    {
        size_t el = strlen(etag_plain);
        if (el >= 2 && etag_plain[0] == '"' && etag_plain[el - 1] == '"') {
            memmove(etag_plain, etag_plain + 1, el - 2);
            etag_plain[el - 2] = 0;
        }
    }

    /* statusNotify 前 token 可能已过期(长录音+慢上传): 刷新 */
    ESP_RETURN_ON_ERROR(fresh_auth(auth, sizeof(auth)), TAG, "通知鉴权");
    const char *hdrs4[] = { "Authorization", auth, NULL };
    esp_err_t nret = ESP_FAIL;
    for (int variant = 0; variant < 2; variant++) {
        const char *et = (variant == 0) ? etag_esc : etag_plain;
        snprintf(body, sizeof(body),
                 "{\"nid\":\"%s\",\"uploadId\":\"%s\",\"eTag\":\"%s\"%s%s%s}",
                 out->nid, out->upload_id, et,
                 s_cfg.template_code[0] ? ",\"templateCode\":\"" : "",
                 s_cfg.template_code[0] ? s_cfg.template_code : "",
                 s_cfg.template_code[0] ? "\"" : "");
        nret = http_req(HTTP_METHOD_POST, url, hdrs4, body, false, resp, NULL);
        if (nret == ESP_OK) {
            nret = check_code(resp);
            if (nret == ESP_OK) break;
        }
        if (strstr(resp, "300012") == NULL) break;   /* 不是 eTag 不匹配就不重试 */
        ESP_LOGW(TAG, "statusNotify eTag 变体%d 被拒(300012), 换引号格式重试", variant);
    }
    ESP_RETURN_ON_ERROR(nret, TAG, "statusNotify 被拒");
    ESP_LOGI(TAG, "转写已触发, 轮询状态...");

    return ESP_OK;
}

esp_err_t ainote_query_recording(const char *nid, long *status)
{
    char auth[2200], url[512], body[128], resp[HTTP_BUF_SZ];
    ESP_RETURN_ON_ERROR(fresh_auth(auth, sizeof(auth)), TAG, "查询鉴权");
    snprintf(url, sizeof(url), "%s/ai-note-data%s", s_cfg.base_url, AINOTE_PATH_DETAIL);
    snprintf(body, sizeof(body), "{\"nid\":\"%s\"}", nid);
    const char *headers[] = { "Authorization", auth, NULL };
    ESP_RETURN_ON_ERROR(http_req(HTTP_METHOD_POST, url, headers, body, false, resp, NULL), TAG, "查询转写");
    ESP_RETURN_ON_ERROR(check_code(resp), TAG, "转写状态");
    return mj_get_int(resp, "status", status) ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}
