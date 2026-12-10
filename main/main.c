/*
 * main.c — LingJi-ESP32-LyraT 主程序
 *
 * 重写版: 音频链路全部使用 ESP-ADF v2.7 官方组件 (与出厂固件同源, 已在本板验证):
 *   [AUX-IN] -> [ES8388 (audio_hal 官方驱动)] -> i2s_stream(官方) -> wav_encoder(官方)
 *            -> fatfs_stream(官方) -> /sdcard/rec_YYYYMMDD_HHMMSS.wav
 *
 * 交互(板载 REC 实体按键, GPIO36, 低电平按下):
 *   待机中按一次 REC   -> 开始录音 (绿色 LED 常亮)
 *   录音中再按一次 REC -> 结束录音并自动: 上传 -> 触发转写 -> 轮询结果
 *                        (LED 快闪=上传/转写中, 完成/失败后熄灭回待机)
 *
 * 串口日志可看全过程; WAV 文件落盘在 /sdcard/rec_*.wav
 */
#include <string.h>
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include "upload_queue.h"
#include <time.h>
#include <sys/stat.h>
#include "esp_log.h"
#include "esp_check.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "driver/touch_sensor.h"
#include "esp_netif_sntp.h"

#include "audio_element.h"
#include "audio_pipeline.h"
#include "audio_common.h"
#include "audio_hal.h"
#include "board.h"                /* ESP32-LyraT v4.3 板级定义 (引脚/codec 句柄) */
#include "i2s_stream.h"
#include "fatfs_stream.h"
#include "wav_encoder.h"
#include "esp_peripherals.h"
#include "periph_sdcard.h"

#include "wifi_sta.h"
#include "ainote_api.h"
#include "app_config.h"
#include "web_config.h"

static const char *TAG = "main";

#define REC_SAMPLE_RATE   16000   /* 聆记转写标准采样率 */

/* 板载外设 (与 ADF lyrat_v4_3 板级定义一致) */
#define BTN_REC_GPIO      GPIO_NUM_36   /* REC 实体按键: 录音开始/结束 */
#define BTN_MODE_GPIO     GPIO_NUM_39   /* MODE 实体按键: 进入配置模式 */
#define LED_GREEN_GPIO    GPIO_NUM_22   /* 低电平点亮 */

typedef enum {
    ST_IDLE = 0,
    ST_STARTING,
    ST_FAULT,
    ST_RECORDING,
    ST_SETUP,         /* 配置模式: Web 配置热点运行中 */
} app_state_t;

static volatile app_state_t s_state = ST_IDLE;
static bool s_sd_ok = false;

static audio_pipeline_handle_t s_pipeline;
static audio_element_handle_t s_i2s_reader;
static audio_element_handle_t s_wav_enc;
static audio_element_handle_t s_fatfs_writer;
static audio_hal_handle_t s_codec_hal;
static SemaphoreHandle_t s_stop_sem;
static esp_periph_set_handle_t s_periph_set;

/* ---------- LED ---------- */
static void led_set(bool on) { gpio_set_level(LED_GREEN_GPIO, on ? 0 : 1); }

static void led_task(void *arg)
{
    while (1) {
        switch (s_state) {
        case ST_RECORDING:  led_set(true);  vTaskDelay(pdMS_TO_TICKS(500)); break;
        case ST_IDLE: if (!upload_queue_busy()) { led_set(false); vTaskDelay(pdMS_TO_TICKS(200)); break; }  led_set(true);  vTaskDelay(pdMS_TO_TICKS(120));
                            led_set(false); vTaskDelay(pdMS_TO_TICKS(120)); break;
        case ST_FAULT:      /* 三短闪: 无法录音，可按 REC 重试 */
            for (int i = 0; i < 3; i++) {
                led_set(true);  vTaskDelay(pdMS_TO_TICKS(100));
                led_set(false); vTaskDelay(pdMS_TO_TICKS(100));
            }
            vTaskDelay(pdMS_TO_TICKS(700));
            break;
        case ST_SETUP:      /* 配置模式: 双短闪-停顿循环 */
                            led_set(true);  vTaskDelay(pdMS_TO_TICKS(100));
                            led_set(false); vTaskDelay(pdMS_TO_TICKS(100));
                            led_set(true);  vTaskDelay(pdMS_TO_TICKS(100));
                            led_set(false); vTaskDelay(pdMS_TO_TICKS(700)); break;
        default:            led_set(false); vTaskDelay(pdMS_TO_TICKS(500)); break;
        }
    }
}

/* ---------- 配置模式任务包装 ---------- */
static void portal_task(void *arg)
{
    upload_queue_setup(true);
    while (upload_queue_busy()) vTaskDelay(pdMS_TO_TICKS(50));
    config_portal_start();
    upload_queue_setup(false);
    s_state = ST_IDLE;
    vTaskDelete(NULL);
}

/* ---------- 录音会话任务: 录完自动上传+转写 ---------- */
static void session_task(void *arg)
{
    /* 文件名: rec_YYYYMMDD_HHMMSS.wav (无网时为 1970 时间戳, 同旧版) */
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    char stamp[24], fname[64];
    strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tmv);
    for (unsigned suffix = 0; ; ++suffix) {
        if (suffix) snprintf(fname, sizeof(fname), "/sdcard/rec_%s_%u.wav", stamp, suffix);
        else snprintf(fname, sizeof(fname), "/sdcard/rec_%s.wav", stamp);
        int fd = open(fname, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) {
            close(fd);
            break;
        }
        if (errno == EEXIST) continue;
        ESP_LOGE(TAG, "无法在 SD 卡上创建录音文件");
        s_state = ST_FAULT;
        vTaskDelete(NULL);
        return;
    }

    TickType_t t0 = xTaskGetTickCount();
    esp_err_t err = audio_element_set_uri(s_fatfs_writer, fname);
    if (err == ESP_OK) {
        err = audio_hal_ctrl_codec(s_codec_hal, AUDIO_HAL_CODEC_MODE_ENCODE, AUDIO_HAL_CTRL_START);
    }
    if (err == ESP_OK) {
        err = audio_pipeline_run(s_pipeline);
    }
    bool write_failed = err != ESP_OK;
    if (!write_failed) {
        TickType_t last_write = t0;
        int64_t last_pos = 0;
        while (xSemaphoreTake(s_stop_sem, pdMS_TO_TICKS(200)) != pdTRUE) {
            audio_element_info_t info = {0};
            audio_element_getinfo(s_fatfs_writer, &info);
            TickType_t now_tick = xTaskGetTickCount();
            if (info.byte_pos > last_pos) {
                if (last_pos == 0) {
                    ESP_LOGI(TAG, "开始写入录音 -> %s", fname);
                    s_state = ST_RECORDING;
                }
                last_pos = info.byte_pos;
                last_write = now_tick;
            } else if (audio_element_get_state(s_fatfs_writer) == AEL_STATE_ERROR ||
                       now_tick - last_write >= pdMS_TO_TICKS(5000)) {
                write_failed = true;
                break;
            }
        }
        audio_pipeline_stop(s_pipeline);
        audio_pipeline_wait_for_stop(s_pipeline);
    }
    audio_pipeline_terminate(s_pipeline);
    audio_pipeline_reset_ringbuffer(s_pipeline);
    audio_hal_ctrl_codec(s_codec_hal, AUDIO_HAL_CODEC_MODE_ENCODE, AUDIO_HAL_CTRL_STOP);

    uint32_t duration_sec = (uint32_t)((xTaskGetTickCount() - t0) * portTICK_PERIOD_MS / 1000);
    if (duration_sec == 0) {
        duration_sec = 1;
    }

    struct stat st = {0};
    uint32_t bytes = (stat(fname, &st) == 0) ? (uint32_t)st.st_size : 0;
    ESP_LOGI(TAG, "录音结束: %s, %u 字节, 约 %u 秒", fname, (unsigned)bytes, (unsigned)duration_sec);

    if (write_failed || bytes <= 44) {
        ESP_LOGE(TAG, "启动或写卡失败，本次录音不上传: %s", fname);
        s_state = ST_FAULT;
        vTaskDelete(NULL);
        return;
    }

    {
        if (!upload_queue_add(fname, now, duration_sec)) {
            ESP_LOGE(TAG, "无法登记待传任务，录音保留在 SD 卡");
        }
    }
    s_state = ST_IDLE;
    vTaskDelete(NULL);
}

/* LyraT PLAY/SET are capacitive pads, using board-defined touch channels. */
typedef struct {
    touch_pad_t pad;
    uint16_t baseline;
    unsigned held;
    bool down;
} control_key_t;

static control_key_t control_keys[] = {
    { .pad = BUTTON_SET_ID }, { .pad = BUTTON_PLAY_ID },
};

static bool controls_init(void)
{
    esp_err_t ret = touch_pad_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "触摸驱动初始化失败: %s", esp_err_to_name(ret));
        return false;
    }
    /* Configure channels after selecting timer mode so the driver enables
     * their hardware scan masks. The default software mode clears those masks. */
    ESP_GOTO_ON_ERROR(touch_pad_set_fsm_mode(TOUCH_FSM_MODE_TIMER), fail, TAG, "设置触摸扫描模式");
    ESP_GOTO_ON_ERROR(touch_pad_config(BUTTON_SET_ID, 0), fail, TAG, "配置 SET 通道");
    ESP_GOTO_ON_ERROR(touch_pad_config(BUTTON_PLAY_ID, 0), fail, TAG, "配置 PLAY 通道");
    ESP_GOTO_ON_ERROR(touch_pad_filter_start(10), fail, TAG, "启动触摸滤波");

    for (unsigned i = 0; i < 2; ++i) {
        control_key_t *key = &control_keys[i];
        uint32_t total = 0;
        unsigned samples = 0;
        for (unsigned attempt = 0; attempt < 50 && samples < 5; ++attempt) {
            vTaskDelay(pdMS_TO_TICKS(20));
            uint16_t value = 0;
            ret = touch_pad_read_filtered(key->pad, &value);
            if (ret == ESP_OK && value) {
                total += value;
                ++samples;
            }
        }
        if (samples < 5) {
            ESP_LOGE(TAG, "%s 触摸校准失败 pad=%d samples=%u err=%s",
                     i == 0 ? "SET" : "PLAY", key->pad, samples, esp_err_to_name(ret));
            goto fail;
        }
        key->baseline = total / samples;
        key->held = 0;
        key->down = false;
        ESP_LOGI(TAG, "%s 触摸键就绪 pad=%d baseline=%u",
                 i == 0 ? "SET" : "PLAY", key->pad, key->baseline);
    }
    return true;
fail:
    touch_pad_deinit();
    return false;
}

static void poll_controls(void)
{
    for (unsigned i = 0; i < 2; ++i) {
        control_key_t *key = &control_keys[i];
        uint16_t value;
        if (touch_pad_read_filtered(key->pad, &value) != ESP_OK || !value) continue;
        bool touched = value < key->baseline * (key->down ? 85 : 70) / 100;
        if (touched) {
            if (!key->down && ++key->held >= 3) {
                key->down = true;
                if (i == 0) upload_queue_pause();
                else if (s_state != ST_SETUP) upload_queue_play();
            }
        } else {
            key->held = 0;
            key->down = false;
            key->baseline = (key->baseline * 31U + value) / 32U;
        }
    }
}

/* ---------- 按键: REC=录音/停止, MODE=进配置模式 ---------- */
static void button_task(void *arg)
{
    bool controls_ready = controls_init();
    if (!controls_ready) ESP_LOGW(TAG, "PLAY/SET 触摸键初始化失败");
    int last_rec = 1, last_mode = 1;
    TickType_t last_act = 0;

    while (1) {
        TickType_t now = xTaskGetTickCount();
        if (controls_ready) poll_controls();

        /* REC 按下沿: 待机=开始录音, 录音中=结束 */
        int rec = gpio_get_level(BTN_REC_GPIO);
        if (last_rec == 1 && rec == 0 && (now - last_act) > pdMS_TO_TICKS(300)) {
            last_act = now;
            if (s_state == ST_IDLE || s_state == ST_FAULT) {
                if (s_sd_ok) {
                    ESP_LOGI(TAG, "[REC] 开始录音...");
                    xSemaphoreTake(s_stop_sem, 0);
                    s_state = ST_STARTING;
                    /* 录音任务仅负责写卡和登记待传文件 */
                    if (xTaskCreate(session_task, "session", 6 * 1024, NULL, 4, NULL) != pdPASS) {
                        ESP_LOGE(TAG, "录音任务创建失败");
                        s_state = ST_FAULT;
                    }
                } else {
                    s_state = ST_FAULT;
                    ESP_LOGE(TAG, "[REC] 无 SD 卡, 无法录音");
                }
            } else if (s_state == ST_RECORDING || s_state == ST_STARTING) {
                ESP_LOGI(TAG, "[REC] 结束");
                xSemaphoreGive(s_stop_sem);
            }
        }
        last_rec = rec;

        /* MODE 按下沿: 待机时进配置模式 */
        int mode = gpio_get_level(BTN_MODE_GPIO);
        if (last_mode == 1 && mode == 0 && (now - last_act) > pdMS_TO_TICKS(300)) {
            last_act = now;
            if (s_state == ST_IDLE || s_state == ST_FAULT) {
                ESP_LOGW(TAG, "[MODE] 进入配置模式 (手机/电脑连 MeetingRec 热点)");
                s_state = ST_SETUP;
                if (xTaskCreate(portal_task, "portal", 24 * 1024, NULL, 5, NULL) != pdPASS) {
                    s_state = ST_IDLE;
                    ESP_LOGE(TAG, "配置任务启动失败");
                }
            } else if (s_state == ST_SETUP) {
                config_portal_stop();
            } else {
                ESP_LOGW(TAG, "[MODE] 设备忙碌中(录音/上传), 结束后再按");
            }
        }
        last_mode = mode;

        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

/* ---------- 入口 ---------- */
void app_main(void)
{
    ESP_LOGI(TAG, "=== LingJi-ESP32-LyraT (ADF v2.7) 启动 ===");

    ESP_ERROR_CHECK(nvs_flash_init());

    /* LED / 按键 */
    gpio_config_t led_io = {
        .pin_bit_mask = BIT64(LED_GREEN_GPIO),
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&led_io);
    led_set(false);

    gpio_config_t btn_io = {
        .pin_bit_mask = BIT64(BTN_REC_GPIO) | BIT64(BTN_MODE_GPIO),
        .mode = GPIO_MODE_INPUT,          /* 板载外部上拉 */
        .pull_up_en = GPIO_PULLUP_DISABLE,
    };
    gpio_config(&btn_io);

    s_stop_sem = xSemaphoreCreateBinary();

    /* SD 卡: ADF 官方板级函数 (1-bit 模式, 挂载点 /sdcard) */
    esp_periph_config_t periph_cfg = DEFAULT_ESP_PERIPH_SET_CONFIG();
    s_periph_set = esp_periph_set_init(&periph_cfg);
    s_sd_ok = (audio_board_sdcard_init(s_periph_set, SD_MODE_1_LINE) == ESP_OK);
    if (!s_sd_ok) {
        ESP_LOGE(TAG, "SD 卡不可用: 录音无法落盘");
    }

    /* 编解码: ADF 官方 ES8388 驱动, 仅将录音输入覆盖为 AUX-IN (LINE2) */
    audio_hal_codec_config_t codec_cfg = AUDIO_CODEC_DEFAULT_CONFIG();
    codec_cfg.adc_input    = AUDIO_HAL_ADC_INPUT_LINE2;        /* AUX-IN = LINPUT2/RINPUT2 */
    codec_cfg.codec_mode   = AUDIO_HAL_CODEC_MODE_ENCODE;      /* 纯录音设备 */
    codec_cfg.i2s_iface.samples = AUDIO_HAL_16K_SAMPLES;
    s_codec_hal = audio_hal_init(&codec_cfg, &AUDIO_CODEC_ES8388_DEFAULT_HANDLE);
    if (s_codec_hal == NULL) {
        ESP_LOGE(TAG, "ES8388 初始化失败");
        return;
    }
    audio_hal_ctrl_codec(s_codec_hal, AUDIO_HAL_CODEC_MODE_ENCODE, AUDIO_HAL_CTRL_START);

    const app_cfg_t *cfg = app_cfg_get();

#if CONFIG_AINOTE_ENABLE_UPLOAD
    /* WiFi: 首次配网进入热点，已配置设备可离线录音(手机可直接配网) */
    if (app_cfg_wifi_ready()) {
        esp_err_t err = wifi_sta_start(cfg->wifi_ssid, cfg->wifi_pass, 20000);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "WiFi 暂不可用，进入离线录音待机");
        } else {
            /* SNTP 对时: 否则文件名日期与聆记 recordTime 时间戳全是 1970 */
            esp_sntp_config_t sntp_cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("ntp.aliyun.com");
            esp_netif_sntp_init(&sntp_cfg);
            if (esp_netif_sntp_sync_wait(pdMS_TO_TICKS(8000)) == ESP_OK) {
                ESP_LOGI(TAG, "时间同步完成");
            } else {
                ESP_LOGW(TAG, "SNTP 同步超时(8s), 时间戳将不准");
            }
            esp_netif_sntp_deinit();
        }
    } else {
        /* 无 WiFi 配置: 也要先把协议栈 init 好(配置页切 AP 模式需要), 再进配置模式 */
        wifi_sta_start("", "", 0);
        ESP_LOGW(TAG, "WiFi 未配置, 进入配置模式 (手机连设备热点设置)");
        s_state = ST_SETUP;
    }
    if (s_state == ST_SETUP) {
        xTaskCreate(portal_task, "portal", 24 * 1024, NULL, 5, NULL);
    }
#endif

    /* 服务配置注入 (运行时配置, 网页可改 */
    ainote_cfg_t acfg = { 0 };
    strlcpy(acfg.base_url,     cfg->base_url,      sizeof(acfg.base_url));
    strlcpy(acfg.ak,           cfg->ak,            sizeof(acfg.ak));
    strlcpy(acfg.sk,           cfg->sk,            sizeof(acfg.sk));
    strlcpy(acfg.user_type,    cfg->user_type,    sizeof(acfg.user_type));
    strlcpy(acfg.user_value,   cfg->user_value,   sizeof(acfg.user_value));
    strlcpy(acfg.template_code, cfg->template_code, sizeof(acfg.template_code));
    ainote_set_cfg(&acfg);

    /* 录音管线: [ES8388] -> i2s_stream -> wav_encoder -> fatfs_stream -> [SD 卡] */
    audio_pipeline_cfg_t pipeline_cfg = DEFAULT_AUDIO_PIPELINE_CONFIG();
    s_pipeline = audio_pipeline_init(&pipeline_cfg);

    /* 文件流: 写 SD 卡 */
    fatfs_stream_cfg_t fatfs_cfg = FATFS_STREAM_CFG_DEFAULT();
    fatfs_cfg.type = AUDIO_STREAM_WRITER;
    s_fatfs_writer = fatfs_stream_init(&fatfs_cfg);

    /* I2S 流: 从 ES8388 读音频 (16kHz/16bit/立体声, 引脚由 ADF 板级配置自动提供) */
    i2s_stream_cfg_t i2s_cfg = I2S_STREAM_CFG_DEFAULT();
    i2s_cfg.type = AUDIO_STREAM_READER;
    i2s_cfg.std_cfg.clk_cfg.sample_rate_hz = REC_SAMPLE_RATE;
    s_i2s_reader = i2s_stream_init(&i2s_cfg);

    /* WAV 编码器: fatfs_stream 据此写 WAV 头 */
    wav_encoder_cfg_t wav_cfg = DEFAULT_WAV_ENCODER_CONFIG();
    s_wav_enc = wav_encoder_init(&wav_cfg);

    audio_pipeline_register(s_pipeline, s_i2s_reader, "i2s");
    audio_pipeline_register(s_pipeline, s_wav_enc, "wav");
    audio_pipeline_register(s_pipeline, s_fatfs_writer, "file");
    const char *link_tag[3] = {"i2s", "wav", "file"};
    audio_pipeline_link(s_pipeline, &link_tag[0], 3);

    /* 把 i2s 音频参数(采样率/位深/声道)传给文件流, WAV 头要用 */
    audio_element_info_t info = {0};
    audio_element_getinfo(s_i2s_reader, &info);
    ESP_LOGI(TAG, "录音参数: %d Hz / %d bit / %d 声道",
             info.sample_rates, info.bits, info.channels);
    audio_element_setinfo(s_fatfs_writer, &info);

#if CONFIG_AINOTE_ENABLE_UPLOAD
    if (s_sd_ok && !upload_queue_start()) {
        ESP_LOGE(TAG, "上传任务未启动，待传文件保留在 SD 卡");
    }
#endif
    xTaskCreate(led_task,    "led",    2 * 1024, NULL, 2, NULL);
    xTaskCreate(button_task, "btn",    4 * 1024, NULL, 10, NULL);

    ESP_LOGI(TAG, "就绪: 按 REC 键开始/结束 (%s)", s_sd_ok ? "录音到 SD" : "未检测到 SD 卡");
}
