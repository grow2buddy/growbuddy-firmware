#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "gb_terminal.h"
#include "gb_voice_clips.h"

#define GB_MAX_CHILDREN 8
#define GB_MAX_REMINDERS 20
#define GB_MAX_SNOOZE 3
#define GB_REMINDER_TEXT 61
#define GB_REMINDER_ID 40
#define GB_DATE_LEN 11

typedef struct {
    char id[GB_REMINDER_ID];
    char time[6];
    uint8_t weekdays; // bit0=周日 ... bit6=周六；0=每天
    char date[GB_DATE_LEN];
    char text[GB_REMINDER_TEXT];
    char clip[10];
    bool voice;
    bool enabled;
    char lastFired[GB_DATE_LEN];
} gb_reminder_t;

typedef struct {
    int reminder;
    char date[GB_DATE_LEN];
    uint16_t minute;
    uint8_t count;
} gb_snooze_t;

typedef struct {
    gb_snapshot_t snapshot;
    gb_child_t children[GB_MAX_CHILDREN];
    int childCount;
    int childIndex;
    gb_reminder_t reminders[GB_MAX_REMINDERS];
    int reminderCount;
    gb_snooze_t snooze[GB_MAX_SNOOZE];
    int snoozeCount;
    char token[96];
    char bridgeIp[40];
    uint16_t bridgePort;
    char deviceCode[12];
    char pairCode[8];
    bool paired;
    bool wifiConnected;
    int64_t bridgeLastOkMs;
    int64_t stateLastOkMs;
    bool remindersDirty;
    bool timeValid;
    struct tm now;
    int64_t nowMs;
    char today[GB_DATE_LEN];
    char cacheDate[GB_DATE_LEN];
} gb_model_t;

extern gb_model_t g_model;
extern SemaphoreHandle_t g_modelLock;

void gb_model_init(void);
void gb_model_lock(void);
void gb_model_unlock(void);
void gb_model_copy_snapshot(gb_snapshot_t *out);
void gb_model_set_time_from_epoch(int64_t epoch);
bool gb_model_now(struct tm *out);
void gb_model_date(struct tm *tm, char out[GB_DATE_LEN]);
int gb_model_minute(struct tm *tm);
gb_clip_id_t gb_clip_from_text(const char *clip);
const char *gb_clip_name(gb_clip_id_t id);

/* NVS */
bool gb_store_open(void);
void gb_store_load_all(void);
void gb_store_save_snapshot(void);
void gb_store_save_children(void);
void gb_store_save_reminders(void);
void gb_store_save_snooze(void);
void gb_store_save_pairing(void);
void gb_store_clear_pairing(void);
void gb_store_set_str(const char *key, const char *value);
bool gb_store_get_str(const char *key, char *out, size_t len);

/* 供 net/ui 使用的小工具 */
bool gb_json_get_string(const char *json, const char *key, char *out, size_t len);
int gb_json_get_int(const char *json, const char *key, int fallback);
bool gb_date_valid(const char *date);
bool gb_time_valid(const char *hhmm);