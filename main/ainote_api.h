/*
 * ainote_api.h — 聆记(ai-note-data) 私有化服务 API 封装
 *
 * 完整链路(按官方《第三方系统接入指引》v1.0):
 *   1. getTokenC     Basic(ak:sk) 换 tokenC (5 分钟有效, 内部缓存 4 分钟)
 *   2. create/v2     创建聆记 -> nid + aoneId
 *   3. x-office-sign md5(aoneId + nid + fileMd5 + fileSize + duration + fileType)
 *   4. 上传          <5MB: storage/getUrl 单 PUT
 *                    >=5MB: multipart/initiate -> batchUrls -> 分片 PUT -> complete
 *                    PUT 必带: Content-Type / x-amz-meta-file-md5 / x-amz-meta-duration
 *   5. statusNotify/v2  触发转写
 *   6. detail/v2 轮询 status==3 (转写完成)
 *
 * 注意: 所有接口 URL 前缀 = {base_url}/ai-note-data
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 路径常量 (拼在 base_url/ai-note-data 之后) */
#define AINOTE_PATH_GET_TOKEN       "/client/auth/getTokenC"
#define AINOTE_PATH_CREATE          "/v4/client/aiNote/create/v2"
#define AINOTE_PATH_GET_URL         "/v4/client/storage/getUrl"
#define AINOTE_PATH_MP_INITIATE     "/v4/client/storage/multipart/initiate"
#define AINOTE_PATH_MP_BATCH_URLS   "/v4/client/storage/multipart/batchUrls"
#define AINOTE_PATH_MP_UPLOADED     "/v4/client/storage/multipart/uploaded"
#define AINOTE_PATH_MP_COMPLETE     "/v4/client/storage/multipart/complete"
#define AINOTE_PATH_MP_ABORT        "/v4/client/storage/multipart/abort"
#define AINOTE_PATH_STATUS_NOTIFY   "/v4/client/aiNote/statusNotify/v2"
#define AINOTE_PATH_DETAIL          "/v4/client/aiNote/detail/v2"
#define AINOTE_PATH_GET_FILE        "/v4/client/aiNote/getFileContent"

#define AINOTE_CHUNK_SIZE           (5 * 1024 * 1024)   /* 分片 5MB (S3 要求每片>=5MB) */
#define AINOTE_SIMPLE_UPLOAD_LIMIT  (5 * 1024 * 1024)   /* <5MB 走简单上传 */

/* 服务与凭证配置 (由调用方注入, 也可从 Kconfig 读取) */
typedef struct {
    char base_url[128];     /* 如 https://lingji.example.internal (不带 /ai-note-data) */
    char ak[128];
    char sk[128];
    char user_type[16];     /* mobile / username / email / login / srcId */
    char user_value[64];    /* 用户标识, 推荐手机号 */
    char template_code[64]; /* 会议纪要模板编码, 留空用默认 */
} ainote_cfg_t;

/** 一次完整上传+转写的结果 */
typedef struct {
    char nid[64];
    char aone_id[64];
    char upload_id[128];
    char etag[64];
    int  final_status;      /* 聆记状态: 3=转写完成 */
    bool ok;
} ainote_session_t;

/** 注入服务配置 */
void ainote_set_cfg(const ainote_cfg_t *cfg);

/**
 * 一站式: 录音文件 -> 创建聆记 -> 上传 -> 通知转写 -> 轮询结果
 * @param wav_path    SD 卡上的录音文件路径
 * @param title       聆记标题
 * @param duration_s  录音时长(秒)
 * @param out         会话结果(含 nid, 最终状态)
 */
esp_err_t ainote_upload_and_transcribe(const char *wav_path, const char *title,
                                       uint32_t duration_s, ainote_session_t *out);

#ifdef __cplusplus
}
#endif
