#include "xz_ui.h"

#include <stdio.h>

#include "esp_log.h"
#include "gb_text.h"
#include "xz_face.h"

LV_FONT_DECLARE(gb_font_16)
LV_FONT_DECLARE(gb_font_20)

static const char *TAG = "xz_ui";

static lv_obj_t *s_root = nullptr;
static lv_obj_t *s_state = nullptr;
static lv_obj_t *s_detail = nullptr;
static lv_obj_t *s_text = nullptr;
static lv_obj_t *s_ptt = nullptr;
static lv_obj_t *s_pttLabel = nullptr;
static lv_obj_t *s_levelBox = nullptr;
static lv_obj_t *s_levelFill = nullptr;
static void (*s_back)(void) = nullptr;
static void (*s_pttCb)(bool) = nullptr;
static int s_levelWidth = 0;
static bool s_pttEnabled = true;
static bool s_stateShown = false;

static void plain(lv_obj_t *obj)
{
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_radius(obj, 0, 0);
    lv_obj_set_style_bg_color(obj, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

static lv_obj_t *box(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *obj = lv_obj_create(parent);
    plain(obj);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    return obj;
}

static lv_obj_t *label(lv_obj_t *parent, const char *text, const lv_font_t *font,
                       int x, int y, int w, int h)
{
    lv_obj_t *obj = lv_label_create(parent);
    plain(obj);
    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_font(obj, font, 0);
    lv_obj_set_style_text_color(obj, lv_color_black(), 0);
    lv_label_set_text(obj, text ? text : "");
    lv_obj_set_pos(obj, x, y);
    if (w > 0) lv_obj_set_width(obj, w);
    if (h > 0) lv_obj_set_height(obj, h);
    return obj;
}

static void hline(lv_obj_t *parent, int x, int y, int w)
{
    lv_obj_t *l = box(parent, x, y, w, 1);
    lv_obj_set_style_bg_color(l, lv_color_black(), 0);
}

static void bordered(lv_obj_t *obj, int width)
{
    lv_obj_set_style_border_width(obj, width, 0);
    lv_obj_set_style_border_color(obj, lv_color_black(), 0);
    lv_obj_set_style_border_opa(obj, LV_OPA_COVER, 0);
}

static void back_cb(lv_event_t *event)
{
    (void)event;
    if (s_back) s_back();
}

static void ptt_event_cb(lv_event_t *event)
{
    const lv_event_code_t code = lv_event_get_code(event);
    if (!s_pttCb || !s_pttEnabled) return;
    if (code == LV_EVENT_PRESSED) {
        s_pttCb(true);
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_pttCb(false);
    }
}

static const char *state_text(xz_ui_state_t state)
{
    switch (state) {
    case XZ_UI_HAPPY: return "开心";
    case XZ_UI_LISTENING: return "我在听";
    case XZ_UI_SPEAKING: return "说话中";
    case XZ_UI_THINKING: return "想一想";
    case XZ_UI_SLEEP: return "待机";
    case XZ_UI_OFFLINE: return "电脑端未在线";
    case XZ_UI_NEUTRAL:
    default: return "准备好啦";
    }
}

void xz_ui_set_back_cb(void (*cb)(void))
{
    s_back = cb;
}

void xz_ui_set_ptt_cb(void (*cb)(bool))
{
    s_pttCb = cb;
}

void xz_ui_mount(lv_obj_t *parent, int x, int y)
{
    if (!parent) return;
    s_root = box(parent, x, y, 400, 300);
    lv_obj_set_style_bg_color(s_root, lv_color_white(), 0);

    label(s_root, "小芽", &gb_font_20, 16, 8, 120, 26);

    /* 返回按钮：右上角，与设置页一致的 1px 边框方块，不做圆角。 */
    lv_obj_t *back = box(s_root, 320, 6, 64, 26);
    bordered(back, 1);
    lv_obj_add_flag(back, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(back, back_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *backText = label(back, "返回", &gb_font_16, 0, 2, 64, 20);
    lv_obj_set_style_text_align(backText, LV_TEXT_ALIGN_CENTER, 0);

    hline(s_root, 12, 40, 376);

    /* 左侧 120×120 的 1bpp 表情（xz_face），右侧状态 + 对话文字。
     * 状态文字用 gb_font_20：montserrat 只有拉丁字形，中文会画成空白。 */
    xz_face_mount(s_root, 14, 50);
    s_state = label(s_root, state_text(XZ_UI_NEUTRAL), &gb_font_20, 150, 52, 236, 26);
    lv_obj_set_style_text_align(s_state, LV_TEXT_ALIGN_LEFT, 0);
    s_detail = label(s_root, "按住下面的方块说话", &gb_font_16, 150, 80, 236, 20);
    lv_obj_set_style_text_align(s_detail, LV_TEXT_ALIGN_LEFT, 0);

    s_text = label(s_root, "", &gb_font_16, 148, 106, 240, 76);
    lv_label_set_long_mode(s_text, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_line_space(s_text, 2, 0);
    lv_obj_set_style_text_align(s_text, LV_TEXT_ALIGN_LEFT, 0);

    hline(s_root, 12, 194, 376);

    /* 按住说话：180x70，够两个小学生一根手指按住 */
    s_ptt = box(s_root, 16, 208, 180, 70);
    bordered(s_ptt, 2);
    lv_obj_add_flag(s_ptt, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_ptt, ptt_event_cb, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(s_ptt, ptt_event_cb, LV_EVENT_RELEASED, nullptr);
    lv_obj_add_event_cb(s_ptt, ptt_event_cb, LV_EVENT_PRESS_LOST, nullptr);
    s_pttLabel = label(s_ptt, "按住说话", &gb_font_20, 0, 22, 180, 26);
    lv_obj_set_style_text_align(s_pttLabel, LV_TEXT_ALIGN_CENTER, 0);

    /* 右下角：麦克风电平条 + 说明 */
    label(s_root, "麦克风", &gb_font_16, 212, 210, 80, 18);
    s_levelBox = box(s_root, 212, 232, 172, 12);
    bordered(s_levelBox, 1);
    s_levelWidth = 170;
    s_levelFill = box(s_levelBox, 1, 1, 0, 10);
    lv_obj_set_style_bg_color(s_levelFill, lv_color_black(), 0);

    label(s_root, "松开后回放这段录音", &gb_font_16, 212, 252, 172, 20);

    /* 一次性把布局算完，避免 LVGL 任务在解锁后才去遍历刚建好的对象树 */
    lv_obj_update_layout(lv_screen_active());

    ESP_LOGI(TAG, "mounted");
}

void xz_ui_unmount(void)
{
    /* 先撤表情（它会删自己的 lv_timer），再删整棵界面树 */
    xz_face_unmount();
    if (s_root) lv_obj_delete(s_root);
    s_root = nullptr;
    s_state = nullptr;
    s_detail = nullptr;
    s_text = nullptr;
    s_ptt = nullptr;
    s_pttLabel = nullptr;
    s_levelBox = nullptr;
    s_levelFill = nullptr;
}

void xz_ui_set_state(xz_ui_state_t state)
{
    if (!s_state) return;
    static xz_ui_state_t last = XZ_UI_OFFLINE;
    if (state != last || !s_stateShown) {
        last = state;
        s_stateShown = true;
        ESP_LOGI(TAG, "state %d", (int)state);
    }
    lv_label_set_text(s_state, state_text(state));
    lv_obj_invalidate(s_state);
    /* 表情与状态文字同源，一起切 */
    xz_face_set(state);
}

void xz_ui_set_detail(const char *utf8)
{
    if (!s_detail) return;
    /* 识别/报错文案可能带字库没有的字，剔掉再交给 LVGL，免得画成方块 */
    static char safe[256];
    lv_label_set_text(s_detail, gb_text_safe(utf8, &gb_font_16, safe, sizeof(safe)));
    lv_obj_invalidate(s_detail);
}

void xz_ui_set_text(const char *utf8)
{
    if (!s_text) return;
    /* 对话正文是识别结果和模型回复，最可能出现二级字、emoji，统一过一遍字库 */
    static char safe[512];
    lv_label_set_text(s_text, gb_text_safe(utf8, &gb_font_16, safe, sizeof(safe)));
    lv_obj_invalidate(s_text);
}

void xz_ui_set_level(int level)
{
    if (!s_levelFill) return;
    if (level < 0) level = 0;
    if (level > 32767) level = 32767;
    /* 对数刻度看起来更像“音量”：说话声几十到几千都能看出变化 */
    int width = (int)((long)s_levelWidth * level / 32767);
    if (level > 0 && width < 2) width = 2;
    lv_obj_set_width(s_levelFill, width);
    lv_obj_invalidate(s_levelFill);
}

void xz_ui_set_ptt_enabled(bool enabled)
{
    s_pttEnabled = enabled;
    if (!s_ptt || !s_pttLabel) return;
    lv_label_set_text(s_pttLabel, enabled ? "按住说话" : "音频被占用");
    lv_obj_invalidate(s_ptt);
    lv_obj_invalidate(s_pttLabel);
}
