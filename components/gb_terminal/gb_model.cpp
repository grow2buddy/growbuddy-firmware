#include "gb_model.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "wifi_manager.h"

static const char *TAG = "gb_model";
gb_model_t g_model;
SemaphoreHandle_t g_modelLock = nullptr;

static nvs_handle_t s_nvs = 0;
static bool s_nvsOpen = false;
static void write_rtc_if_needed(struct tm *tm);

typedef struct {
    int count;
    gb_child_t items[GB_MAX_CHILDREN];
} gb_children_blob_t;

typedef struct {
    int count;
    gb_reminder_t items[GB_MAX_REMINDERS];
} gb_reminders_blob_t;

typedef struct {
    int count;
    gb_snooze_t items[GB_MAX_SNOOZE];
} gb_snooze_blob_t;

void gb_model_lock(void)
{
    if (g_modelLock) xSemaphoreTake(g_modelLock, portMAX_DELAY);
}

void gb_model_unlock(void)
{
    if (g_modelLock) xSemaphoreGive(g_modelLock);
}

static void copy_str(char *dst, size_t len, const char *src)
{
    if (!dst || len == 0) return;
    if (!src) src = "";
    if (src == dst) return;
    size_t n = strlen(src);
    if (n >= len) n = len - 1;
    memmove(dst, src, n);
    dst[n] = 0;
}

void gb_model_date(struct tm *tm, char out[GB_DATE_LEN])
{
    if (!tm || !out) return;
    if (strftime(out, GB_DATE_LEN, "%Y-%m-%d", tm) == 0) out[0] = 0;
}

int gb_model_minute(struct tm *tm)
{
    return tm ? tm->tm_hour * 60 + tm->tm_min : 0;
}

bool gb_date_valid(const char *date)
{
    if (!date || strlen(date) != 10 || date[4] != '-' || date[7] != '-') return false;
    for (int i = 0; i < 10; i++) {
        if (i == 4 || i == 7) continue;
        if (!isdigit((unsigned char)date[i])) return false;
    }
    return true;
}

bool gb_time_valid(const char *hhmm)
{
    if (!hhmm || strlen(hhmm) != 5 || hhmm[2] != ':') return false;
    if (!isdigit((unsigned char)hhmm[0]) || !isdigit((unsigned char)hhmm[1]) ||
        !isdigit((unsigned char)hhmm[3]) || !isdigit((unsigned char)hhmm[4])) return false;
    int h = (hhmm[0] - '0') * 10 + hhmm[1] - '0';
    int m = (hhmm[3] - '0') * 10 + hhmm[4] - '0';
    return h >= 0 && h <= 23 && m >= 0 && m <= 59;
}

gb_clip_id_t gb_clip_from_text(const char *clip)
{
    if (!clip) return GB_CLIP_NONE;
    if (!strcmp(clip, "homework")) return GB_CLIP_HOMEWORK;
    if (!strcmp(clip, "read")) return GB_CLIP_READ;
    if (!strcmp(clip, "out")) return GB_CLIP_OUT;
    if (!strcmp(clip, "break")) return GB_CLIP_BREAK;
    if (!strcmp(clip, "water")) return GB_CLIP_WATER;
    if (!strcmp(clip, "sleep")) return GB_CLIP_SLEEP;
    if (!strcmp(clip, "timeup")) return GB_CLIP_TIMEUP;
    return GB_CLIP_NONE;
}

const char *gb_clip_name(gb_clip_id_t id)
{
    switch (id) {
    case GB_CLIP_HOMEWORK: return "homework";
    case GB_CLIP_READ: return "read";
    case GB_CLIP_OUT: return "out";
    case GB_CLIP_BREAK: return "break";
    case GB_CLIP_WATER: return "water";
    case GB_CLIP_SLEEP: return "sleep";
    case GB_CLIP_TIMEUP: return "timeup";
    default: return "none";
    }
}

void gb_model_set_time_from_epoch(int64_t epoch)
{
    if (epoch <= 0) return;
    time_t value = (time_t)(epoch + 8 * 3600); // 设备固定东八区
    struct tm converted;
    gmtime_r(&value, &converted);
    g_model.now = converted;
    g_model.nowMs = (int64_t)esp_timer_get_time() / 1000;
    g_model.timeValid = true;
    gb_model_date(&converted, g_model.today);
    g_model.snapshot.time = converted;
    g_model.snapshot.timeValid = true;
    g_model.snapshot.serverTime = epoch;
    copy_str(g_model.snapshot.date, sizeof(g_model.snapshot.date), g_model.today);
    write_rtc_if_needed(&converted);
}

static bool rtc_now(struct tm *out)
{
    bsp_sensor_datetime_t rtc;
    if (bsp_sensor_read_datetime(&rtc) != ESP_OK) return false;
    if (rtc.year < 2024 || rtc.year > 2099 || rtc.month < 1 || rtc.month > 12) return false;
    if (rtc.day < 1 || rtc.day > 31 || rtc.hour > 23 || rtc.minute > 59 || rtc.second > 59) return false;
    memset(out, 0, sizeof(*out));
    out->tm_year = rtc.year - 1900;
    out->tm_mon = rtc.month - 1;
    out->tm_mday = rtc.day;
    out->tm_wday = rtc.weekday % 7;
    out->tm_hour = rtc.hour;
    out->tm_min = rtc.minute;
    out->tm_sec = rtc.second;
    out->tm_isdst = 0;
    return true;
}

static void write_rtc_if_needed(struct tm *tm)
{
    static int64_t lastWriteMs = -60000;
    int64_t nowMs = (int64_t)esp_timer_get_time() / 1000;
    if (nowMs - lastWriteMs < 3600 * 1000) return;
    bsp_sensor_datetime_t value = {
        .year = tm->tm_year + 1900,
        .month = tm->tm_mon + 1,
        .day = tm->tm_mday,
        .weekday = tm->tm_wday,
        .hour = tm->tm_hour,
        .minute = tm->tm_min,
        .second = tm->tm_sec,
    };
    if (bsp_sensor_set_datetime(&value) == ESP_OK) lastWriteMs = nowMs;
}

bool gb_model_now(struct tm *out)
{
    if (!out) return false;
    static int64_t lastRtcReadMs = -10000;
    static struct tm lastRtcTm;
    static bool lastRtcValid;
    int64_t nowMs = (int64_t)esp_timer_get_time() / 1000;

    struct tm wifiTm;
    if (wifi_manager_get_local_time(&wifiTm)) {
        g_model.now = wifiTm;
        g_model.nowMs = nowMs;
        g_model.timeValid = true;
        gb_model_date(&wifiTm, g_model.today);
        g_model.snapshot.time = wifiTm;
        g_model.snapshot.timeValid = true;
        write_rtc_if_needed(&wifiTm);
        *out = wifiTm;
        return true;
    }

    if (lastRtcValid && nowMs - lastRtcReadMs < 10000) {
        *out = lastRtcTm;
        g_model.now = lastRtcTm;
        g_model.nowMs = nowMs;
        g_model.timeValid = true;
        gb_model_date(&lastRtcTm, g_model.today);
        g_model.snapshot.time = lastRtcTm;
        g_model.snapshot.timeValid = true;
        return true;
    }
    lastRtcReadMs = nowMs;
    lastRtcValid = rtc_now(&lastRtcTm);
    if (lastRtcValid) {
        g_model.now = lastRtcTm;
        g_model.nowMs = nowMs;
        g_model.timeValid = true;
        gb_model_date(&lastRtcTm, g_model.today);
        g_model.snapshot.time = lastRtcTm;
        g_model.snapshot.timeValid = true;
        *out = lastRtcTm;
        return true;
    }

    if (g_model.snapshot.serverTime > 0) {
        int64_t epoch = g_model.snapshot.serverTime + (nowMs - g_model.nowMs) / 1000;
        gb_model_set_time_from_epoch(epoch);
        *out = g_model.now;
        return true;
    }
    return false;
}

bool gb_store_open(void)
{
    if (s_nvsOpen) return true;
    esp_err_t ret = nvs_open("gbterm", NVS_READWRITE, &s_nvs);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open failed: %s", esp_err_to_name(ret));
        return false;
    }
    s_nvsOpen = true;
    return true;
}

void gb_store_set_str(const char *key, const char *value)
{
    if (!gb_store_open() || !key || !value) return;
    nvs_set_str(s_nvs, key, value);
    nvs_commit(s_nvs);
}

bool gb_store_get_str(const char *key, char *out, size_t len)
{
    if (!gb_store_open() || !key || !out || len == 0) return false;
    size_t size = len;
    if (nvs_get_str(s_nvs, key, out, &size) != ESP_OK) {
        out[0] = 0;
        return false;
    }
    return true;
}

static void load_blob(const char *key, void *out, size_t len)
{
    if (!gb_store_open()) return;
    size_t size = len;
    if (nvs_get_blob(s_nvs, key, out, &size) != ESP_OK || size != len) {
        memset(out, 0, len);
    }
}

void gb_store_load_all(void)
{
    memset(&g_model, 0, sizeof(g_model));
    g_model.bridgePort = 8787;
    g_model.childIndex = 0;
    g_model.remindersDirty = true;
    g_model.snapshot.batteryPercent = -1;

    gb_children_blob_t children = {};
    gb_reminders_blob_t reminders = {};
    gb_snooze_blob_t snooze = {};
    load_blob("snap", &g_model.snapshot, sizeof(g_model.snapshot));
    load_blob("kids", &children, sizeof(children));
    load_blob("rem", &reminders, sizeof(reminders));
    load_blob("snooze", &snooze, sizeof(snooze));

    g_model.childCount = children.count;
    if (g_model.childCount < 1 || g_model.childCount > GB_MAX_CHILDREN) {
        g_model.childCount = 1;
        copy_str(g_model.children[0].id, sizeof(g_model.children[0].id), "");
        copy_str(g_model.children[0].name, sizeof(g_model.children[0].name), "孩子");
    } else {
        memcpy(g_model.children, children.items, sizeof(g_model.children));
    }

    g_model.reminderCount = reminders.count;
    if (g_model.reminderCount < 0 || g_model.reminderCount > GB_MAX_REMINDERS) g_model.reminderCount = 0;
    else memcpy(g_model.reminders, reminders.items, sizeof(g_model.reminders));

    g_model.snoozeCount = snooze.count;
    if (g_model.snoozeCount < 0 || g_model.snoozeCount > GB_MAX_SNOOZE) g_model.snoozeCount = 0;
    else memcpy(g_model.snooze, snooze.items, sizeof(g_model.snooze));

    char selected[64] = {};
    gb_store_get_str("selected", selected, sizeof(selected));
    g_model.childIndex = 0;
    for (int i = 0; i < g_model.childCount; i++) {
        if (!strcmp(g_model.children[i].id, selected)) {
            g_model.childIndex = i;
            break;
        }
    }
    if (selected[0] && g_model.childCount > 0) {
        copy_str(g_model.snapshot.child, sizeof(g_model.snapshot.child),
                 g_model.children[g_model.childIndex].name);
        copy_str(g_model.snapshot.childId, sizeof(g_model.snapshot.childId),
                 g_model.children[g_model.childIndex].id);
        g_model.snapshot.childIndex = g_model.childIndex;
    } else if (g_model.snapshot.child[0] == 0) {
        copy_str(g_model.snapshot.child, sizeof(g_model.snapshot.child),
                 g_model.children[g_model.childIndex].name);
        copy_str(g_model.snapshot.childId, sizeof(g_model.snapshot.childId),
                 g_model.children[g_model.childIndex].id);
    }
    if (g_model.snapshot.quote[0] == 0) {
        copy_str(g_model.snapshot.quote, sizeof(g_model.snapshot.quote), "学而时习之，不亦说乎？");
        copy_str(g_model.snapshot.quoteSource, sizeof(g_model.snapshot.quoteSource), "孔子 · 论语·学而");
    }
    copy_str(g_model.cacheDate, sizeof(g_model.cacheDate), g_model.snapshot.date);

    gb_store_get_str("token", g_model.token, sizeof(g_model.token));
    gb_store_get_str("ip", g_model.bridgeIp, sizeof(g_model.bridgeIp));
    gb_store_get_str("code", g_model.pairCode, sizeof(g_model.pairCode));
    gb_store_get_str("dev", g_model.deviceCode, sizeof(g_model.deviceCode));
    char port[12] = {};
    if (gb_store_get_str("port", port, sizeof(port))) {
        int value = atoi(port);
        /* 只认固定端口：NVS 里要是躺着一个动态端口（49152~65535），
         * 多半是早前被临时实例写坏的，丢掉它、退回默认端口，等 hello 回包再纠正 */
        if (value >= 1024 && value < 49152) g_model.bridgePort = (uint16_t)value;
    }
    g_model.paired = g_model.token[0] != 0;

    g_model.snapshot.childCount = g_model.childCount;
    g_model.snapshot.childIndex = g_model.childIndex;
    for (int i = 0; i < g_model.childCount; i++) {
        copy_str(g_model.snapshot.childNames[i], sizeof(g_model.snapshot.childNames[i]),
                 g_model.children[i].name);
    }
    g_model.snapshot.batteryPercent = -1;
    ESP_LOGI(TAG, "loaded children=%d reminders=%d paired=%d", g_model.childCount,
             g_model.reminderCount, g_model.paired);
}

void gb_store_save_snapshot(void)
{
    if (!gb_store_open()) return;
    nvs_set_blob(s_nvs, "snap", &g_model.snapshot, sizeof(g_model.snapshot));
    nvs_commit(s_nvs);
}

void gb_store_save_children(void)
{
    if (!gb_store_open()) return;
    gb_children_blob_t blob = {.count = g_model.childCount};
    memcpy(blob.items, g_model.children, sizeof(g_model.children));
    nvs_set_blob(s_nvs, "kids", &blob, sizeof(blob));
    nvs_set_str(s_nvs, "selected", g_model.children[g_model.childIndex].id);
    nvs_commit(s_nvs);
}

void gb_store_save_reminders(void)
{
    if (!gb_store_open()) return;
    gb_reminders_blob_t blob = {.count = g_model.reminderCount};
    memcpy(blob.items, g_model.reminders, sizeof(g_model.reminders));
    nvs_set_blob(s_nvs, "rem", &blob, sizeof(blob));
    nvs_commit(s_nvs);
}

void gb_store_save_snooze(void)
{
    if (!gb_store_open()) return;
    gb_snooze_blob_t blob = {.count = g_model.snoozeCount};
    memcpy(blob.items, g_model.snooze, sizeof(g_model.snooze));
    nvs_set_blob(s_nvs, "snooze", &blob, sizeof(blob));
    nvs_commit(s_nvs);
}

void gb_store_save_pairing(void)
{
    gb_store_set_str("token", g_model.token);
    gb_store_set_str("ip", g_model.bridgeIp);
    char port[12];
    snprintf(port, sizeof(port), "%u", g_model.bridgePort);
    gb_store_set_str("port", port);
    gb_store_set_str("dev", g_model.deviceCode);
}

void gb_store_clear_pairing(void)
{
    g_model.token[0] = 0;
    g_model.bridgeIp[0] = 0;
    g_model.paired = false;
    g_model.snapshot.bridgePaired = false;
    g_model.snapshot.bridgeOnline = false;
    gb_store_set_str("token", "");
    gb_store_set_str("ip", "");
}

void gb_model_init(void)
{
    g_modelLock = xSemaphoreCreateMutex();
    gb_store_load_all();
}

void gb_model_copy_snapshot(gb_snapshot_t *out)
{
    if (!out) return;
    gb_model_lock();
    *out = g_model.snapshot;
    gb_model_unlock();
}

/* 只在 net 的 cJSON 不可用时给简单字段兜底；正式解析在 gb_net.cpp。 */
bool gb_json_get_string(const char *json, const char *key, char *out, size_t len)
{
    if (!json || !key || !out || len == 0) return false;
    char pattern[48];
    snprintf(pattern, sizeof(pattern), "\"%s\":\"", key);
    const char *start = strstr(json, pattern);
    if (!start) return false;
    start += strlen(pattern);
    const char *end = strchr(start, '"');
    if (!end) return false;
    size_t size = (size_t)(end - start);
    if (size >= len) size = len - 1;
    memcpy(out, start, size);
    out[size] = 0;
    return true;
}

int gb_json_get_int(const char *json, const char *key, int fallback)
{
    if (!json || !key) return fallback;
    char pattern[48];
    snprintf(pattern, sizeof(pattern), "\"%s\":", key);
    const char *start = strstr(json, pattern);
    if (!start) return fallback;
    start += strlen(pattern);
    while (*start == ' ') start++;
    if (*start != '-' && !isdigit((unsigned char)*start)) return fallback;
    return atoi(start);
}
