#include "xz_afe.h"

#include <stdio.h>
#include <string.h>

#include "esp_afe_config.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_vad.h"
#include "esp_wn_iface.h"
#include "model_path.h"

static const char *TAG = "xz_afe";

/* model 分区的标签，和 partitions.csv 里的名字必须一致 */
#define XZ_AFE_PARTITION "model"

static const esp_afe_sr_iface_t *s_afe = nullptr;
static esp_afe_sr_data_t *s_data = nullptr;
static srmodel_list_t *s_models = nullptr;

static int s_chunk = 0;         /* 每声道每帧样本数 */
static int16_t *s_acc = nullptr;/* 攒帧缓冲，interleaved mic+ref */
static size_t s_accFrames = 0;
static char s_wakeWord[48] = {0};

esp_err_t xz_afe_start(void)
{
    if (s_afe && s_data) return ESP_OK;

    s_models = esp_srmodel_init(XZ_AFE_PARTITION);
    if (!s_models || s_models->num <= 0) {
        ESP_LOGE(TAG, "no models in partition \"%s\" (烧录时 model 分区是否带上 srmodels.bin)", XZ_AFE_PARTITION);
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "models=%d", s_models->num);

    /* "MR" = 一路麦克风 + 一路回声参考，对应 ES7210 的 MIC1 / MIC3 */
    afe_config_t *cfg = afe_config_init("MR", s_models, AFE_TYPE_SR, AFE_MODE_HIGH_PERF);
    if (!cfg) {
        ESP_LOGE(TAG, "afe_config_init failed");
        return ESP_ERR_INVALID_STATE;
    }

    cfg->aec_init = true;
    cfg->vad_init = true;
    /* 128ms 起判说话、500ms 静音才算说完：孩子说话中间要喘气，太灵敏会被切成两段 */
    cfg->vad_min_speech_ms = 128;
    cfg->vad_min_noise_ms = 500;
    /* AEC + VAD + 唤醒一起开要吃一百多 KB 内部 RAM，把大头挪到 PSRAM：
     * 默认的「多内部内存」会把内部堆啃到连 8KB 任务栈都开不出来（M4 首刷实测，
     * xz_link 任务创建失败）。 */
    cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;

    if (cfg->wakenet_model_name) {
        snprintf(s_wakeWord, sizeof(s_wakeWord), "%s", cfg->wakenet_model_name);
    }
    ESP_LOGI(TAG, "wakenet=%s vad=%s aec=%d mode=%d", cfg->wakenet_model_name ? cfg->wakenet_model_name : "-",
             cfg->vad_model_name ? cfg->vad_model_name : "webrtc", (int)cfg->aec_init, (int)cfg->afe_type);

    const esp_afe_sr_iface_t *afe = esp_afe_handle_from_config(cfg);
    if (!afe) {
        ESP_LOGE(TAG, "esp_afe_handle_from_config failed");
        afe_config_free(cfg);
        return ESP_ERR_INVALID_STATE;
    }
    esp_afe_sr_data_t *data = afe->create_from_config(cfg);
    afe_config_free(cfg);
    if (!data) {
        ESP_LOGE(TAG, "create_from_config failed (PSRAM 够不够？)");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "afe mem: internal free=%u largest=%u psram free=%u", 
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    const int chunk = afe->get_feed_chunksize(data);
    if (chunk <= 0) {
        ESP_LOGE(TAG, "bad feed chunk %d", chunk);
        afe->destroy(data);
        return ESP_ERR_INVALID_STATE;
    }
    int16_t *acc = (int16_t *)heap_caps_malloc((size_t)chunk * 2 * sizeof(int16_t),
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!acc) {
        ESP_LOGE(TAG, "no PSRAM for feed buffer");
        afe->destroy(data);
        return ESP_ERR_NO_MEM;
    }

    s_afe = afe;
    s_data = data;
    s_chunk = chunk;
    s_acc = acc;
    s_accFrames = 0;
    ESP_LOGI(TAG, "ready: chunk=%d rate=%d channels=%d", s_chunk, s_afe->get_samp_rate(s_data),
             s_afe->get_channel_num(s_data));
    return ESP_OK;
}

void xz_afe_stop(void)
{
    if (s_afe && s_data) s_afe->destroy(s_data);
    s_data = nullptr;
    s_afe = nullptr;
    if (s_acc) {
        heap_caps_free(s_acc);
        s_acc = nullptr;
    }
    if (s_models) {
        esp_srmodel_deinit(s_models);
        s_models = nullptr;
    }
    s_accFrames = 0;
    s_chunk = 0;
    s_wakeWord[0] = 0;
    ESP_LOGI(TAG, "stopped");
}

bool xz_afe_ready(void)
{
    return s_afe != nullptr && s_data != nullptr;
}

int xz_afe_chunk_samples(void)
{
    return s_chunk;
}

const char *xz_afe_wake_word(void)
{
    return s_wakeWord;
}

int xz_afe_feed(const int16_t *interleaved, size_t frames, xz_afe_result_t *out)
{
    if (!s_afe || !s_data || !s_acc || !out || !interleaved || frames == 0) return -1;

    size_t done = 0;
    while (done < frames) {
        size_t want = (size_t)s_chunk - s_accFrames;
        size_t take = frames - done;
        if (take > want) take = want;
        memcpy(s_acc + s_accFrames * 2, interleaved + done * 2, take * 2 * sizeof(int16_t));
        s_accFrames += take;
        done += take;
        if (s_accFrames < (size_t)s_chunk) continue;

        s_accFrames = 0;
        if (s_afe->feed(s_data, s_acc) < 0) return -1;
        afe_fetch_result_t *res = s_afe->fetch(s_data);
        if (!res || !res->data || res->data_size <= 0) continue;

        out->woke = (res->wakeup_state == WAKENET_DETECTED);
        out->wake_index = res->wake_word_index;
        out->speaking = (res->vad_state == VAD_SPEECH);
        out->mic = res->data;
        out->mic_samples = (size_t)res->data_size / sizeof(int16_t);
        return 1;
    }
    return 0;
}
