#pragma once

#include "lvgl.h"
#include "xz_ui.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 小芽的 1bpp 表情：真·单色位图，画在 LVGL canvas（LV_COLOR_FORMAT_I1）里。
 *
 * 为什么不用 PNG/GIF 或彩色图片：ST7305 面板本身只有黑/白两色，任何彩图都要先
 * 转灰度再抖动，既费 Flash 又容易糊；这里用「位图 + 几何光栅化」——
 * 一张 120×120 的 1bpp canvas（1.8KB），脸、眼、嘴、声波都是代码画出来的，
 * 换状态就重画一遍，天然不会有残影，也便于以后加眨眼这类小动画。
 *
 * 状态 → 表情（与方案 12.4③ 的 7 个一致）：
 *   中性=圆眼平嘴 开心=弯眼笑嘴 聆听=圆眼+声波 说话=圆眼张嘴+声波
 *   思考=半闭眼+歪嘴+省略号 睡眠=闭眼+z 离线=叉眼+撇嘴 */

/* 在 400×300 小芽界面里挂一块 120×120 的表情；重复调用先销毁旧的。 */
void xz_face_mount(lv_obj_t *parent, int x, int y);
void xz_face_unmount(void);
/* 切换表情；同状态重复调用不会重画（省 CPU，也避免闪） */
void xz_face_set(xz_ui_state_t state);

#ifdef __cplusplus
}
#endif
