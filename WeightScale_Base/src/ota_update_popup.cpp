#include "config/app_config.h"

#if ENABLE_OTA_UPDATES

#include "ota_update_popup.h"
#include "devlog.h"

static lv_obj_t *g_backdrop = NULL;
static lv_obj_t *g_popup    = NULL;
static lv_obj_t *g_progress_bar   = NULL;
static lv_obj_t *g_progress_label = NULL;
static lv_obj_t *g_status_label   = NULL;
static lv_obj_t *g_action_row     = NULL;

static ota_update_popup_cb_t g_cb = NULL;

static void emit(int evt)
{
    /* Dismiss BEFORE firing callback so handlers can show a new screen. */
    ota_update_popup_dismiss();
    if (g_cb) g_cb(evt);
}

static void btn_install_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    emit(OTA_POPUP_INSTALL);
}

static void btn_postpone_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    emit(OTA_POPUP_POSTPONE);
}

static void btn_skip_cb(lv_event_t *e)
{
    if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    emit(OTA_POPUP_SKIP);
}

void ota_update_popup_register_callback(ota_update_popup_cb_t cb)
{
    g_cb = cb;
}

bool ota_update_popup_is_visible(void)
{
    return g_popup != NULL && lv_obj_is_valid(g_popup);
}

void ota_update_popup_dismiss(void)
{
    if (g_popup && lv_obj_is_valid(g_popup)) {
        lv_obj_del(g_popup);
    }
    if (g_backdrop && lv_obj_is_valid(g_backdrop)) {
        lv_obj_del(g_backdrop);
    }
    g_popup = NULL;
    g_backdrop = NULL;
    g_progress_bar   = NULL;
    g_progress_label = NULL;
    g_status_label   = NULL;
    g_action_row     = NULL;
}

void ota_update_popup_show(const String &current_ver, const String &new_ver)
{
    if (ota_update_popup_is_visible()) return;

    lv_obj_t *scr = lv_scr_act();
    if (!scr) return;

    /* ---- Backdrop ---- */
    g_backdrop = lv_obj_create(scr);
    lv_obj_remove_style_all(g_backdrop);
    lv_obj_set_size(g_backdrop, DISPLAY_WIDTH, DISPLAY_HEIGHT);
    lv_obj_set_style_bg_color(g_backdrop, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(g_backdrop, LV_OPA_70, 0);
    lv_obj_center(g_backdrop);
    lv_obj_clear_flag(g_backdrop, LV_OBJ_FLAG_SCROLLABLE);

    /* ---- Popup ---- */
    g_popup = lv_obj_create(scr);
    lv_obj_set_size(g_popup, 560, 320);
    lv_obj_center(g_popup);
    lv_obj_set_style_bg_color(g_popup, lv_color_hex(0x1E293B), 0);
    lv_obj_set_style_bg_opa(g_popup, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(g_popup, lv_color_hex(0x3B82F6), 0);
    lv_obj_set_style_border_width(g_popup, 2, 0);
    lv_obj_set_style_radius(g_popup, 14, 0);
    lv_obj_set_style_pad_all(g_popup, 24, 0);
    lv_obj_clear_flag(g_popup, LV_OBJ_FLAG_SCROLLABLE);

    /* Title */
    lv_obj_t *title = lv_label_create(g_popup);
    lv_obj_set_style_text_color(title, lv_color_hex(0x3B82F6), 0);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_label_set_text(title, LV_SYMBOL_DOWNLOAD "  Firmware Update Available");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 0);

    /* Version info */
    char buf[160];
    snprintf(buf, sizeof(buf),
             "A new firmware version is available.\n\n"
             "Installed:  %s\n"
             "Available:  %s",
             current_ver.c_str(), new_ver.c_str());

    lv_obj_t *body = lv_label_create(g_popup);
    lv_obj_set_style_text_color(body, lv_color_hex(0xCBD5E1), 0);
    lv_obj_set_style_text_font(body, &lv_font_montserrat_16, 0);
    lv_label_set_text(body, buf);
    lv_obj_set_style_text_align(body, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(body, LV_ALIGN_TOP_MID, 0, 50);

    /* Status / progress label (hidden until install starts) */
    g_status_label = lv_label_create(g_popup);
    lv_obj_set_style_text_color(g_status_label, lv_color_hex(0x94A3B8), 0);
    lv_obj_set_style_text_font(g_status_label, &lv_font_montserrat_16, 0);
    lv_label_set_text(g_status_label, "");
    lv_obj_align(g_status_label, LV_ALIGN_CENTER, 0, 30);

    /* Progress bar (hidden until install starts) */
    g_progress_bar = lv_bar_create(g_popup);
    lv_obj_set_size(g_progress_bar, 480, 16);
    lv_obj_align(g_progress_bar, LV_ALIGN_CENTER, 0, 60);
    lv_bar_set_range(g_progress_bar, 0, 100);
    lv_bar_set_value(g_progress_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(g_progress_bar, lv_color_hex(0x334155), 0);
    lv_obj_set_style_bg_color(g_progress_bar, lv_color_hex(0x3B82F6), LV_PART_INDICATOR);
    lv_obj_add_flag(g_progress_bar, LV_OBJ_FLAG_HIDDEN);

    g_progress_label = lv_label_create(g_popup);
    lv_obj_set_style_text_color(g_progress_label, lv_color_hex(0xCBD5E1), 0);
    lv_obj_set_style_text_font(g_progress_label, &lv_font_montserrat_16, 0);
    lv_label_set_text(g_progress_label, "0%");
    lv_obj_align(g_progress_label, LV_ALIGN_CENTER, 0, 86);
    lv_obj_add_flag(g_progress_label, LV_OBJ_FLAG_HIDDEN);

    /* Action button row */
    g_action_row = lv_obj_create(g_popup);
    lv_obj_remove_style_all(g_action_row);
    lv_obj_set_size(g_action_row, LV_PCT(100), 56);
    lv_obj_align(g_action_row, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_layout(g_action_row, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(g_action_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(g_action_row, LV_FLEX_ALIGN_SPACE_BETWEEN,
                          LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_clear_flag(g_action_row, LV_OBJ_FLAG_SCROLLABLE);

    /* Skip (left, muted) */
    lv_obj_t *skip_btn = lv_btn_create(g_action_row);
    lv_obj_set_size(skip_btn, 150, 50);
    lv_obj_set_style_bg_color(skip_btn, lv_color_hex(0x475569), 0);
    lv_obj_add_event_cb(skip_btn, btn_skip_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *skip_lbl = lv_label_create(skip_btn);
    lv_obj_set_style_text_font(skip_lbl, &lv_font_montserrat_16, 0);
    lv_label_set_text(skip_lbl, "Skip");
    lv_obj_center(skip_lbl);

    /* Postpone (middle, neutral) */
    lv_obj_t *later_btn = lv_btn_create(g_action_row);
    lv_obj_set_size(later_btn, 150, 50);
    lv_obj_set_style_bg_color(later_btn, lv_color_hex(0x334155), 0);
    lv_obj_add_event_cb(later_btn, btn_postpone_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *later_lbl = lv_label_create(later_btn);
    lv_obj_set_style_text_font(later_lbl, &lv_font_montserrat_16, 0);
    lv_label_set_text(later_lbl, "Later (24h)");
    lv_obj_center(later_lbl);

    /* Install (right, primary) */
    lv_obj_t *install_btn = lv_btn_create(g_action_row);
    lv_obj_set_size(install_btn, 170, 50);
    lv_obj_set_style_bg_color(install_btn, lv_color_hex(0x3B82F6), 0);
    lv_obj_add_event_cb(install_btn, btn_install_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *install_lbl = lv_label_create(install_btn);
    lv_obj_set_style_text_font(install_lbl, &lv_font_montserrat_16, 0);
    lv_label_set_text(install_lbl, LV_SYMBOL_DOWNLOAD " Install Now");
    lv_obj_center(install_lbl);

    devlog_printf("[OTA-POPUP] Shown for v%s", new_ver.c_str());
}

void ota_update_popup_set_progress(int percent, const char *status)
{
    if (!ota_update_popup_is_visible()) return;

    /* On first progress update, swap buttons for progress bar. */
    if (g_action_row && lv_obj_is_valid(g_action_row)
        && !(lv_obj_has_flag(g_action_row, LV_OBJ_FLAG_HIDDEN))) {
        lv_obj_add_flag(g_action_row, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(g_progress_bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(g_progress_label, LV_OBJ_FLAG_HIDDEN);
    }

    if (g_progress_bar && lv_obj_is_valid(g_progress_bar)) {
        if (percent < 0) percent = 0;
        if (percent > 100) percent = 100;
        lv_bar_set_value(g_progress_bar, percent, LV_ANIM_OFF);
    }

    if (g_progress_label && lv_obj_is_valid(g_progress_label)) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%d%%", percent);
        lv_label_set_text(g_progress_label, buf);
    }

    if (status && g_status_label && lv_obj_is_valid(g_status_label)) {
        lv_label_set_text(g_status_label, status);
    }
}

#endif
