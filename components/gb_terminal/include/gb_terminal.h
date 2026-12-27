#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 2.4.1：配对/换令牌后语音链路会自己换端口重建，不用重启机器 */
/* 2.4.2：回包先认地址/端口再认令牌（令牌对不上也能被纠正），动态端口一律不认 */
/* 2.4.3：16px 字库补雨部 86 个二级字（霾/雯/霏/霰…），天气“霾”不再显方块；配对回包只在变化时打日志 */
/* 2.4.4：16px/20px 字库扩到 GB2312 全量 6763 字，小芽对话里的口语句（咦/嗯/呗/喽…）不再显方块 */
/* 2.4.5：自由文本（对话/提醒/格言/孩子名/天气）画之前先过字库，缺字形的字直接跳过，GBK 扩展字与 emoji 不再出方块 */
#define GB_TERMINAL_FW "2.4.5"

typedef struct {
    char id[64];
    char name[32];
} gb_child_t;

typedef struct {
    char child[32];
    char childId[64];
    char date[11];
    int64_t serverTime;
    int balanceFen;
    int medals;
    char quote[160];
    char quoteSource[80];
    bool weatherOk;
    int weatherTemp;
    char weatherText[24];
    char weatherCity[32];
    int64_t weatherAt;
    char remindersVersion[16];

    bool wifiConnected;
    bool bridgePaired;
    bool bridgeOnline;
    int batteryPercent;

    bool timeValid;
    struct tm time;
    bool sensorOk;
    int temperature;
    int humidity;

    int childCount;
    int childIndex;
    char childNames[8][32];
} gb_snapshot_t;

/** 启动顺序：NVS 已初始化、WiFi 服务已启动、显示与 LVGL 已可用后调用一次。 */
void gb_terminal_start(void);

/** 桌面 App 注册后告诉 UI 各 App 的 id；点击 Dock 时通过回调请求启动。 */
void gb_terminal_set_launcher(void (*launch)(int which));

/** which: 1=设置，2=小芽（语音助手）；0 原本是相册，模块已从固件移除 */
void gb_terminal_launch(int which);

void gb_ui_mount(lv_obj_t *parent);
void gb_ui_dump_tree(void);
void gb_ui_tick(void);

bool gb_terminal_cycle_child(int delta);
/** Tab 直接选中某个孩子（0..childCount-1），返回是否发生了变化。 */
bool gb_terminal_select_child(int index);
void gb_terminal_refresh_now(void);
void gb_terminal_reminder_action(bool snooze);
void gb_terminal_voice_test(void);

/**
 * 注册「让出音频会话」的回调，用于提醒播报与小芽常驻语音共用喇叭：
 * 小芽占着 XIAOZHI 会话时 gb_voice 打不开 Music 会话，会让它先释放 I2S。
 * 由 xiaozhi 的常驻服务在启动时注册，gb_terminal 不反向依赖 xiaozhi。
 */
void gb_terminal_set_audio_yield(bool (*fn)(bool yield));

/**
 * 提醒语音交给电脑端合成（P1）：小芽语音链路在线时，提醒不再自己 POST /voice
 * 抢 Music 会话，改成请电脑端合成后走 notify 下发。由 xiaozhi 常驻服务注册。
 */
void gb_terminal_set_remote_speak(bool (*fn)(const char *text));

/** 本地时间（RTC/SNTP 对过的）。返回 false 表示还没对时，别拿它做判断。 */
bool gb_terminal_now(struct tm *out);

void gb_terminal_copy_snapshot(gb_snapshot_t *out);
const char *gb_terminal_device_code(void);

/**
 * 小芽语音要连电脑端：取家庭桥地址、语音端口与配对令牌。
 * 返回 false 表示「还没配对」或「还没发现桥」，调用方据此显示等待文案。
 * voicePort = 家庭桥端口 + 1（8788 → 8789），与电脑端 voicebridge 一致。
 */
bool gb_terminal_voice_endpoint(char *host, uint32_t hostLen, uint16_t *voicePort, char *token,
                                uint32_t tokenLen);

#ifdef __cplusplus
}
#endif
