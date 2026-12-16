#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GB_TERMINAL_FW "2.4.0"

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

/** which: 0=照片，1=设置，2=小芽（语音助手） */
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
