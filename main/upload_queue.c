#include "upload_queue.h"
#include "ainote_api.h"
#include "app_config.h"
#include "wifi_sta.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <dirent.h>
#include <errno.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "esp_rom_crc.h"

enum stage { CREATE, UPLOAD, NOTIFY, POLL, DONE, SUCCEEDED };
typedef struct {
    uint32_t version, stage, seconds, destination;
    int64_t recorded_at;
    ainote_session_t session;
    uint32_t checksum;
} job_t;

static const char *const stage_name[] = { "建会", "上传", "通知转写", "查询转写" };
static const char *TAG = "upload_queue";
static TaskHandle_t worker;
static atomic_bool busy;
static atomic_bool paused, manual_run, setup_active;

void upload_queue_pause(void)
{
    paused = true;
    manual_run = false;
    ainote_pause(true);
    if (worker) xTaskNotifyGive(worker);
    ESP_LOGI(TAG, "上传已暂停，按 PLAY 恢复");
}

void upload_queue_play(void)
{
    if (setup_active) return;
    paused = false;
    manual_run = true;
    ainote_pause(false);
    if (worker) xTaskNotifyGive(worker);
    ESP_LOGI(TAG, "开始处理待传录音");
}

void upload_queue_setup(bool active)
{
    setup_active = active;
    ainote_pause(active || paused);
    if (worker) xTaskNotifyGive(worker);
}


static bool credentials_ready(void)
{
    const app_cfg_t *cfg = app_cfg_get();
    return cfg->base_url[0] && cfg->ak[0] && cfg->sk[0] && cfg->user_value[0];
}

bool upload_queue_enabled(void)
{
#if CONFIG_AINOTE_ENABLE_UPLOAD
    return !paused && !setup_active && (app_cfg_get()->upload_enable || manual_run) && credentials_ready();
#else
    return false;
#endif
}

/* A different deployment or owner must not receive previously queued audio. */
static uint32_t destination(void)
{
    const app_cfg_t *cfg = app_cfg_get();
    const char *fields[] = { cfg->base_url, cfg->ak, cfg->user_type, cfg->user_value };
    uint32_t crc = 0;
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        crc = esp_rom_crc32_le(crc, (const uint8_t *)fields[i], strlen(fields[i]) + 1);
    }
    return crc;
}

static uint32_t checksum(const job_t *job)
{
    return esp_rom_crc32_le(0, (const uint8_t *)job, offsetof(job_t, checksum));
}

/* The temporary file becomes visible to the scanner only after it is closed. */
bool upload_queue_add(const char *wav, time_t recorded_at, uint32_t seconds)
{
    char tmp[96], path[96];
    snprintf(tmp, sizeof(tmp), "%s.tmp", wav);
    snprintf(path, sizeof(path), "%s.job", wav);
    job_t job = { .version = 1, .stage = CREATE, .seconds = seconds,
                  .destination = credentials_ready() ? destination() : 0, .recorded_at = recorded_at };
    job.checksum = checksum(&job);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = fwrite(&job, sizeof(job), 1, f) == 1;
    if (fclose(f) || !ok || rename(tmp, path)) return false;
    if (worker) xTaskNotifyGive(worker);
    return true;
}

static void process_job(const char *wav, const char *path)
{
    FILE *f = fopen(path, "rb+");
    if (!f) return;
    job_t job, next;
    long offset = 0;
    while (fread(&next, sizeof(next), 1, f) == 1) {
        if (next.version != 1 || next.stage > SUCCEEDED || next.checksum != checksum(&next)) {
            ESP_LOGE(TAG, "待传记录损坏，已保留原文件");
            fclose(f);
            return;
        }
        job = next;
        offset += sizeof(job);
    }
    if (!offset || ferror(f) || (job.destination && job.destination != destination()) || fseek(f, offset, SEEK_SET)) {
        fclose(f);
        return;
    }

    if (!job.destination && upload_queue_enabled()) {
        job.destination = destination();
        job.checksum = checksum(&job);
        if (fwrite(&job, sizeof(job), 1, f) != 1 || fflush(f) || fsync(fileno(f))) {
            fclose(f);
            return;
        }
    }
    while (job.stage < DONE && upload_queue_enabled() && wifi_sta_connected()) {
        esp_err_t err;
        long status = 0;
        switch (job.stage) {
        case CREATE: err = ainote_create_recording(job.recorded_at, &job.session); break;
        case UPLOAD: err = ainote_upload_recording(wav, job.seconds, &job.session); break;
        case NOTIFY: err = ainote_notify_recording(&job.session); break;
        default: err = ainote_query_recording(job.session.nid, &status); break;
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "%s暂未完成 (%s)，稍后重试", stage_name[job.stage], esp_err_to_name(err));
            break;
        }
        if (job.stage == POLL && status != 3 && status != 4 && status != 5) break;
        job.stage = job.stage == POLL && status == 3 ? SUCCEEDED : job.stage + 1;
        job.checksum = checksum(&job);
        if (fwrite(&job, sizeof(job), 1, f) != 1 || fflush(f) || fsync(fileno(f))) {
            ESP_LOGE(TAG, "无法保存上传进度");
            fclose(f);
            return;
        }
        if (job.stage == POLL) {
            ESP_LOGI(TAG, "上传完成，已通知转写 nid=%s", job.session.nid);
            break;
        }
        if (job.stage >= DONE) ESP_LOGI(TAG, "转写结束 status=%ld nid=%s", status, job.session.nid);
    }
    fclose(f);
    if (paused || setup_active) return;
    if (job.stage == SUCCEEDED && app_cfg_get()->delete_after_success) {
        if (unlink(wav) != 0 && errno != ENOENT) {
            ESP_LOGE(TAG, "删除已完成的录音失败，稍后重试");
            return;
        }
    }
    if (job.stage >= DONE) unlink(path);
}

static void upload_task(void *arg)
{
    for (;;) {
        DIR *dir = upload_queue_enabled() && wifi_sta_connected() ? opendir("/sdcard") : NULL;
        if (dir) {
            struct dirent *entry;
            bool pending = false;
            while (upload_queue_enabled() && (entry = readdir(dir)) != NULL) {
                const char *name = entry->d_name;
                size_t n = strlen(name);
                if (n < 12 || n > 63 || strncmp(name, "rec_", 4) || strcmp(name + n - 8, ".wav.job")) continue;
                pending = true;
                char wav[80], path[80];
                snprintf(path, sizeof(path), "/sdcard/%.*s", (int)n, name);
                snprintf(wav, sizeof(wav), "/sdcard/%.*s", (int)n - 4, name);
                busy = true;
                process_job(wav, path);
                busy = false;
            }
            closedir(dir);
            if (!pending) manual_run = false;
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10000));
    }
}

bool upload_queue_start(void)
{
    return xTaskCreate(upload_task, "upload", 48 * 1024, NULL, 3, &worker) == pdPASS;
}

bool upload_queue_busy(void) { return busy; }
