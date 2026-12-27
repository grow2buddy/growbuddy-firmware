#pragma once

#include <stddef.h>

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 把字体里没有字形的字符剔掉，返回可安全丢给 lv_label_set_text 的串。
 *
 * 终端上的自由文本来自语音识别、大模型回复、家长填的提醒和名字，随时可能冒出
 * GBK 扩展字或 emoji。LVGL 查不到字形就画一个空心方块，家长看到的就是「乱码」。
 * 这里按 UTF-8 逐字查字形，查不到的直接跳过；坏字节也跳过，不会截出半个字符。
 *
 * @param utf8     输入串（可为 NULL，按空串处理）
 * @param font     目标字体（一般是 gb_font_16 / gb_font_20）
 * @param out      输出缓冲，必须由调用方提供（LVGL 上下文里用 static 即可）
 * @param out_cap  输出缓冲大小（含结尾 0）
 * @return         过滤后的串；入参不合法时原样返回 utf8
 */
const char *gb_text_safe(const char *utf8, const lv_font_t *font, char *out, size_t out_cap);

#ifdef __cplusplus
}
#endif
