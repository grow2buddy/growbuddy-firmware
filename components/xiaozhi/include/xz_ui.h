#pragma once

#include <stdbool.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 小芽界面状态：表情（M3）与状态文字共用这一套枚举。 */
typedef enum {
    XZ_UI_NEUTRAL = 0,
    XZ_UI_HAPPY,
    XZ_UI_LISTENING,
    XZ_UI_SPEAKING,
    XZ_UI_THINKING,
    XZ_UI_SLEEP,
    XZ_UI_OFFLINE,
} xz_ui_state_t;

/* 在给定区域（400x300）挂载小芽界面；parent 为 App 默认屏幕。 */
void xz_ui_mount(lv_obj_t *parent, int x, int y);
void xz_ui_unmount(void);
void xz_ui_set_state(xz_ui_state_t state);
/* 状态副标题（「正在连接电脑端…」这类），传 NULL 清空。 */
void xz_ui_set_detail(const char *utf8);
/* 对话区文字（M2 起显示识别结果/回应），传 NULL 清空。 */
void xz_ui_set_text(const char *utf8);
/* 麦克风电平 0..32767，画右下角音量条。 */
void xz_ui_set_level(int level);
/* 返回按钮回调，由 XzApp 注入（调用 back()）。 */
void xz_ui_set_back_cb(void (*cb)(void));
/* 按住说话：pressed=true 是按下，false 是松开/丢失焦点。 */
void xz_ui_set_ptt_cb(void (*cb)(bool pressed));
/* 置灰按住说话（电脑端离线、音频被占用时）。 */
void xz_ui_set_ptt_enabled(bool enabled);

#ifdef __cplusplus
}
#endif
