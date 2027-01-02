/*
 * Round 720x720 user interface (LVGL 9).
 *
 *  - Compass screen (ui_compass.c): concept-style dial and spindles.
 *    Press and hold anywhere to open the self-test.
 *  - Self-test screen: one row per part with PASS / FAIL / waiting.
 *
 * Everything stays inside the visible circle (~600 px usable).
 */
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "esp_log.h"
#include "bsp/esp-bsp.h"
#include "liahona.h"
#include "update.h"
#include "journey_port.h"
#include "logbuf.h"
#include "freeze_watch.h"
#include "video.h"
#include "liahona_proto.h"
#include "esp_timer.h"
#include "liahona_proto.h"
#include "ui_fonts.h"
#include "board_pins.h"

#define SCR_W SCREEN_PX
#define SCR_H SCREEN_PX
#define CX    (SCR_W / 2)
#define CY    (SCR_H / 2)

#define SELFTEST_HOLD_MS 3000   /* press and hold this long for the self-test */

#define COL_BG      lv_color_hex(0x0B0805)   /* near-black warm brown */
#define COL_GOLD    lv_color_hex(0xF2C766)
#define COL_TAN     lv_color_hex(0x6B4A1B)
#define COL_TEXT    lv_color_hex(0xEDE3CC)
#define COL_PASS    lv_color_hex(0x58C46B)
#define COL_FAIL    lv_color_hex(0xE0533D)
#define COL_WAIT    lv_color_hex(0x9C9184)

static lv_obj_t *scr_compass, *scr_test, *scr_boot;


/* self-test rows */
enum { R_TOUCH, R_I2C, R_MAG, R_GPS, R_NFC, R_LORA, R_LID, R_LEDS, R_BATT, R_SD, R_AUDIO, R_VOL, R_JOURNEY, R_FW, R_COUNT };
static const char *row_name[R_COUNT] = {
    "Touch", "I2C bus", "Compass", "GPS", "NFC", "LoRa", "Lid switch", "LEDs",
    "Battery", "SD card", "Speaker", "Volume", "Journey", "Firmware",
};
static lv_obj_t *row_dot[R_COUNT], *row_val[R_COUNT];

static int s_led_mode = 1;

/* ------------------------------------------------------------------ */

static lv_obj_t *make_screen(void)
{
    lv_obj_t *s = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s, COL_BG, 0);
    lv_obj_set_style_bg_opa(s, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s, LV_OBJ_FLAG_SCROLLABLE);
    return s;
}

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, lv_color_t col)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, col, 0);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    return l;
}

static lv_obj_t *make_button(lv_obj_t *parent, const char *text, lv_event_cb_t cb)
{
    lv_obj_t *b = lv_button_create(parent);
    lv_obj_set_size(b, 124, 56);
    lv_obj_set_style_border_color(b, COL_GOLD, 0);
    lv_obj_set_style_border_width(b, 2, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_bg_color(b, COL_TAN, 0);
    lv_obj_set_style_radius(b, 28, 0);
    if (cb) lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *l = make_label(b, &lv_font_montserrat_20, COL_TEXT);
    lv_label_set_text(l, text);
    lv_obj_center(l);
    return b;
}

static void any_touch_cb(lv_event_t *e)
{
    STATE_LOCK(); g_state.touch = TEST_PASS; STATE_UNLOCK();
}

static void go_test_cb(lv_event_t *e)    { intro_abort(); lv_screen_load_anim(scr_test, LV_SCR_LOAD_ANIM_FADE_IN, 200, 0, false); }
static void go_compass_cb(lv_event_t *e) { lv_screen_load_anim(scr_compass, LV_SCR_LOAD_ANIM_FADE_IN, 200, 0, false); }
/* "Back" from the self-test: to the journey when one is running, else the compass */
static void back_cb(lv_event_t *e)
{
    bool j;
    STATE_LOCK(); j = g_state.journey_active; STATE_UNLOCK();
    if (j) ui_journey_show(); else go_compass_cb(e);
}
void ui_show_test(void)    { go_test_cb(NULL); }

/* The way into settings, from anywhere: one watcher on the touch screen and the NFC
 * reader instead of a long-press handler on each screen (those missed presses that
 * landed on a button, a label, a scrolling list or the video).
 *   - hold: a finger down and (nearly) still for 3 s, if access allows it
 *   - a settings medallion tapped on the reader
 * Whatever is playing stops. */
#define HOLD_MS    3000
#define HOLD_SLOP  50                    /* px the finger may wander */
static void open_settings(void)
{
    if (lv_screen_active() == scr_test) return;
    if (video_busy()) video_stop();
    ui_show_test();
}
static void settings_watch_cb(lv_timer_t *t)
{
    static lv_indev_t *touch;
    static int64_t down_at;
    static lv_point_t p0;
    static bool fired;
    static uint32_t tap_seen;
    static bool tap_init;

    uint32_t seq;
    STATE_LOCK(); seq = g_state.settings_tap_seq; STATE_UNLOCK();
    if (!tap_init) { tap_seen = seq; tap_init = true; }
    if (seq != tap_seen) { tap_seen = seq; ESP_LOGI("ui", "settings medallion"); open_settings(); return; }

    if (!touch) {
        for (lv_indev_t *i = lv_indev_get_next(NULL); i; i = lv_indev_get_next(i))
            if (lv_indev_get_type(i) == LV_INDEV_TYPE_POINTER) { touch = i; break; }
        if (!touch) return;
    }
    if (lv_indev_get_state(touch) != LV_INDEV_STATE_PRESSED) { down_at = 0; return; }
    lv_point_t p;
    lv_indev_get_point(touch, &p);
    int64_t now = esp_timer_get_time() / 1000;
    if (!down_at || abs(p.x - p0.x) > HOLD_SLOP || abs(p.y - p0.y) > HOLD_SLOP) {
        down_at = now; p0 = p; fired = false;     /* a new press, or it moved: start again */
        return;
    }
    if (!fired && now - down_at >= HOLD_MS && access_hold_ok() && lv_screen_active() != scr_test) {
        fired = true;
        lv_indev_reset(touch, NULL);              /* this press won't also click what's under it */
        ESP_LOGI("ui", "held %d ms: settings", HOLD_MS);
        open_settings();
    }
}

/* Update-only start: a ring round the edge that fills as the update goes, the percentage
 * in the middle and what it's doing now. While there's no amount to show (joining Wi-Fi,
 * asking the Manager) a short piece of the ring goes round instead. */
static lv_obj_t *s_upd_lbl, *s_upd_title, *s_upd_pct, *s_upd_arc;
static void upd_refresh_cb(lv_timer_t *t)
{
    static int spin, shown_pct = -2, shown_state = -1;
    char buf[sizeof(g_state.update_text)];
    int pct, state;
    STATE_LOCK();
    strlcpy(buf, g_state.update_text, sizeof(buf));
    pct = g_state.update_pct;
    state = g_state.update_state;
    STATE_UNLOCK();
    if (buf[0] && strcmp(lv_label_get_text(s_upd_lbl), buf)) lv_label_set_text(s_upd_lbl, buf);

    const bool failed = state == LP_UPD_FAILED, ended = failed || state == LP_UPD_DONE || state == LP_UPD_CURRENT;
    const bool new_state = state != shown_state;
    if (new_state) {
        shown_state = state;
        lv_label_set_text(s_upd_title, failed ? "Update failed" : ended ? "Finished" : "Updating");
        lv_obj_set_style_arc_color(s_upd_arc, failed ? COL_FAIL : COL_GOLD, LV_PART_INDICATOR);
    }
    if (pct < 0 && !ended) {
        spin = (spin + 12) % 360;
        lv_arc_set_angles(s_upd_arc, spin, (spin + 50) % 360);
    } else if (pct != shown_pct || new_state) {
        lv_arc_set_angles(s_upd_arc, 0, pct < 0 ? 360 : pct * 360 / 100);   /* failed before any amount: all red */
    }
    if (pct != shown_pct) {
        shown_pct = pct;
        if (pct < 0) lv_label_set_text(s_upd_pct, "");
        else lv_label_set_text_fmt(s_upd_pct, "%d%%", pct);
    }
}
void ui_show_update(void)
{
    STATE_LOCK(); g_state.update_pct = -1; STATE_UNLOCK();
    bsp_display_lock(-1);
    lv_obj_t *scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    s_upd_arc = lv_arc_create(scr);
    lv_obj_remove_style(s_upd_arc, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(s_upd_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(s_upd_arc, SCREEN_PX - 60, SCREEN_PX - 60);
    lv_obj_center(s_upd_arc);
    lv_arc_set_rotation(s_upd_arc, 270);             /* starts at the top */
    lv_arc_set_bg_angles(s_upd_arc, 0, 360);
    lv_arc_set_angles(s_upd_arc, 0, 0);
    lv_obj_set_style_arc_width(s_upd_arc, 22, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_upd_arc, 22, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_upd_arc, lv_color_hex(0x2E2212), LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_upd_arc, COL_GOLD, LV_PART_INDICATOR);

    s_upd_title = make_label(scr, &font_cinzel_30, lv_color_hex(0xD9A441));
    lv_label_set_text(s_upd_title, "Updating");
    lv_obj_align(s_upd_title, LV_ALIGN_CENTER, 0, -110);
    s_upd_pct = make_label(scr, &font_cinzel_56, COL_GOLD);
    lv_label_set_text(s_upd_pct, "");
    lv_obj_align(s_upd_pct, LV_ALIGN_CENTER, 0, -25);
    s_upd_lbl = make_label(scr, &font_inter_22, lv_color_hex(0xF3E6C4));
    lv_obj_set_width(s_upd_lbl, 480);
    lv_label_set_long_mode(s_upd_lbl, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s_upd_lbl, "Starting Wi-Fi...");
    lv_obj_align(s_upd_lbl, LV_ALIGN_TOP_MID, 0, SCREEN_PX / 2 + 45);
    lv_timer_create(upd_refresh_cb, 100, NULL);
    lv_screen_load(scr);
    bsp_display_unlock();
}
void ui_show_compass(void) { go_compass_cb(NULL); }
void ui_show_compass_plain(void) { lv_screen_load(scr_compass); }
void ui_boot_done(void)
{
    bsp_display_lock(-1);
    if (lv_screen_active() == scr_boot && !intro_running()) lv_screen_load(scr_compass);
    bsp_display_unlock();
}
bool ui_compass_is_active(void) { return scr_compass && lv_screen_active() == scr_compass; }
static void beep_cb(lv_event_t *e)       { audio_test_beep(); }

/* GPS noise test: screen dark for 60 s, GPS keeps listening (watch the log). */
static lv_timer_t *s_quiet_timer;
static void quiet_end(lv_timer_t *t)
{
    bsp_display_backlight_on();
    STATE_LOCK(); g_state.quiet_mode = false; STATE_UNLOCK();
    lv_timer_delete(t);
    s_quiet_timer = NULL;
}
static void quiet_cb(lv_event_t *e)
{
    if (s_quiet_timer) return;
    STATE_LOCK(); g_state.quiet_mode = true; STATE_UNLOCK();
    bsp_display_backlight_off();
    s_quiet_timer = lv_timer_create(quiet_end, 60000, NULL);
}
static void mark_cb(lv_event_t *e)
{
    /* Bench demo: remember where you are standing as "the station",
     * then walk away and the gold spindle points back here. */
    STATE_LOCK();
    bool fix = g_state.gps_fix;
    if (fix) {
        g_state.target_lat = g_state.gps_lat;
        g_state.target_lon = g_state.gps_lon;
        g_state.target_set = true;
    }
    STATE_UNLOCK();
    if (fix) go_compass_cb(e);
    else audio_test_beep();
}
static void lora_tap_cb(lv_event_t *e)
{
    lora_send_status_now();
    audio_test_beep();
}

/* the Update button = Wi-Fi update now (same as Update on the Field dashboard) */
static void update_tap_cb(lv_event_t *e)
{
    audio_test_beep();
    update_start();
}

/* Skip step button: tap twice (within 4 s) = skip this step, like a leader's Skip.
 * Hold it 3 s = back to step 1, progress cleared. */
static int64_t s_skip_armed_until;
static lv_obj_t *s_skip_btn;
static bool journey_ok(void)
{
    bool active;
    STATE_LOCK(); active = g_state.journey_active; STATE_UNLOCK();
    return active;
}
static void journey_tap_cb(lv_event_t *e)
{
    if (!journey_ok()) return;
    int64_t now = esp_timer_get_time() / 1000;
    if (now < s_skip_armed_until) {
        s_skip_armed_until = 0;
        journey_ui_skip();
        audio_test_beep();
        ESP_LOGI("ui", "step skipped from the self-test");
    } else {
        s_skip_armed_until = now + 4000;
    }
}
static void journey_hold_cb(lv_event_t *e)
{
    if (!journey_ok()) return;
    s_skip_armed_until = 0;
    journey_ui_restart();
    audio_test_beep();
    ESP_LOGI("ui", "journey restarted from the self-test");
}

static lv_obj_t *vol_slider, *vol_label;
static void vol_cb(lv_event_t *e)
{
    audio_set_volume(lv_slider_get_value(vol_slider));
    audio_test_beep();
}

/* tap the Compass row = calibration screen (ui_cal.c) */
static void cal_tap_cb(lv_event_t *e) { ui_cal_show(); }

static void leds_cb(lv_event_t *e)
{
    /* Each tap: test cycle -> off -> gold glow -> test cycle ... */
    s_led_mode = (s_led_mode == 1) ? 2 : (s_led_mode == 2) ? 0 : 1;
    leds_set_mode(s_led_mode);
}

static void intro_cb(lv_event_t *e) { intro_play(); }

static void build_test(void)
{
    scr_test = make_screen();
    lv_obj_add_event_cb(scr_test, any_touch_cb, LV_EVENT_PRESSED, NULL);

    lv_obj_t *title = make_label(scr_test, &font_cinzel_30, COL_GOLD);
    lv_obj_set_style_text_letter_space(title, 4, 0);
    lv_label_set_text(title, "SELF-TEST");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 70);

    const int top = 108 + UI_OFS, step = 29, x_dot = 140 + UI_OFS, x_name = 165 + UI_OFS, x_val = 330 + UI_OFS;
    for (int i = 0; i < R_COUNT; i++) {
        int y = top + i * step;
        row_dot[i] = lv_obj_create(scr_test);
        lv_obj_set_size(row_dot[i], 16, 16);
        lv_obj_set_style_radius(row_dot[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(row_dot[i], 0, 0);
        lv_obj_set_pos(row_dot[i], x_dot, y + 5);
        lv_obj_remove_flag(row_dot[i], LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *n = make_label(scr_test, &lv_font_montserrat_20, COL_TEXT);
        lv_label_set_text(n, row_name[i]);
        lv_obj_set_pos(n, x_name, y);

        row_val[i] = make_label(scr_test, &lv_font_montserrat_20, COL_WAIT);
        lv_obj_set_style_text_align(row_val[i], LV_TEXT_ALIGN_LEFT, 0);
        lv_obj_set_width(row_val[i], 290);
        lv_label_set_long_mode(row_val[i], LV_LABEL_LONG_CLIP);
        lv_obj_set_pos(row_val[i], x_val, y);
    }

    /* Volume: a slider in place of the value; saved when you let go, with a beep */
    lv_obj_add_flag(row_val[R_VOL], LV_OBJ_FLAG_HIDDEN);
    vol_slider = lv_slider_create(scr_test);
    lv_slider_set_range(vol_slider, 20, 100);
    lv_slider_set_value(vol_slider, audio_get_volume(), LV_ANIM_OFF);
    lv_obj_set_size(vol_slider, 200, 14);
    lv_obj_set_pos(vol_slider, x_val + 6, top + R_VOL * step + 6);
    lv_obj_set_ext_click_area(vol_slider, 14);
    lv_obj_set_style_bg_color(vol_slider, COL_GOLD, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(vol_slider, COL_GOLD, LV_PART_KNOB);
    lv_obj_add_event_cb(vol_slider, vol_cb, LV_EVENT_RELEASED, NULL);
    vol_label = make_label(scr_test, &lv_font_montserrat_20, COL_TEXT);
    lv_obj_set_pos(vol_label, x_val + 222, top + R_VOL * step);

    /* tap the LoRa row = send a status report now (only if TX is enabled) */
    lv_obj_add_flag(row_val[R_LORA], LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row_val[R_LORA], lora_tap_cb, LV_EVENT_CLICKED, NULL);

    /* update messages are longer than the row: let that one scroll */
    lv_label_set_long_mode(row_val[R_FW], LV_LABEL_LONG_SCROLL_CIRCULAR);

    lv_obj_add_flag(row_val[R_MAG], LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row_val[R_MAG], cal_tap_cb, LV_EVENT_CLICKED, NULL);

    /* tap the GPS row = screen-off noise test */
    lv_obj_add_flag(row_val[R_GPS], LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(row_val[R_GPS], quiet_cb, LV_EVENT_CLICKED, NULL);

    static const char *names[5] = { "Beep", "LEDs", "Mark", "Intro", "Back" };
    lv_event_cb_t cbs[5] = { beep_cb, leds_cb, mark_cb, intro_cb, back_cb };
    for (int i = 0; i < 5; i++) {
        lv_obj_t *b = make_button(scr_test, names[i], cbs[i]);
        lv_obj_set_width(b, 100);                     /* five across still clear the round edge */
        lv_obj_align(b, LV_ALIGN_TOP_MID, -220 + i * 110, 518 + UI_OFS);
    }

    /* The two that matter most get big buttons of their own, well apart (they used to be
     * taps on the Journey and Firmware rows, 29 px tall and touching). */
    s_skip_btn = make_button(scr_test, "Skip step", NULL);
    lv_obj_add_event_cb(s_skip_btn, journey_tap_cb, LV_EVENT_SHORT_CLICKED, NULL);
    lv_obj_add_event_cb(s_skip_btn, journey_hold_cb, LV_EVENT_LONG_PRESSED, NULL);
    lv_obj_t *upd = make_button(scr_test, "Update", update_tap_cb);
    lv_obj_t *big[2] = { s_skip_btn, upd };
    for (int i = 0; i < 2; i++) {
        lv_obj_set_size(big[i], 176, 72);
        lv_obj_set_style_radius(big[i], 36, 0);
        lv_obj_align(big[i], LV_ALIGN_TOP_MID, i ? 104 : -104, 586 + UI_OFS);
    }
}

/* ------------------------------------------------------------------ */

static void set_row(int r, test_result_t res, const char *text)
{
    lv_color_t c = res == TEST_PASS ? COL_PASS : res == TEST_FAIL ? COL_FAIL : COL_WAIT;
    lv_obj_set_style_bg_color(row_dot[r], c, 0);
    lv_obj_set_style_text_color(row_val[r], res == TEST_FAIL ? COL_FAIL : COL_TEXT, 0);
    lv_label_set_text(row_val[r], text);
}

static const char *res_word(test_result_t r)
{
    return r == TEST_PASS ? "PASS" : r == TEST_FAIL ? "FAIL" : r == TEST_NA ? "n/a" : "...";
}

static void refresh_cb(lv_timer_t *t)
{
    intro_lid_check();
    liahona_state_t s;
    STATE_LOCK(); s = g_state; STATE_UNLOCK();
    char buf[128];

    if (lv_screen_active() != scr_test) return;

    /* --- self-test --- */
    set_row(R_TOUCH, s.touch, s.touch == TEST_PASS ? "PASS" : "tap the screen");

    {
        char a[48] = "";
        for (int i = 0; i < s.i2c_count && strlen(a) < 40; i++) {
            char h[6]; snprintf(h, sizeof(h), "%s%02X", i ? " " : "", s.i2c_addrs[i]); strlcat(a, h, sizeof(a));
        }
        set_row(R_I2C, s.i2c_count ? TEST_PASS : TEST_PENDING, s.i2c_count ? a : "scanning");
    }

    if (s.mag == TEST_PASS) snprintf(buf, sizeof(buf), "%d°  %s", (int)s.heading_deg,
                                     s.mag_cal_valid ? "calibrated" : "tap to calibrate");
    else snprintf(buf, sizeof(buf), "%s", res_word(s.mag));
    set_row(R_MAG, s.mag, buf);

    if (s.gps != TEST_PASS) snprintf(buf, sizeof(buf), "%s", res_word(s.gps));
    else if (s.gps_fix) snprintf(buf, sizeof(buf), "%.5f %.5f  %d sats", s.gps_lat, s.gps_lon, s.gps_sats);
    else snprintf(buf, sizeof(buf), "no fix, %d in view (%s)", s.gps_in_view, s.gps_time[0] ? s.gps_time : "--");
    set_row(R_GPS, s.gps, buf);

    if (s.nfc != TEST_PASS) snprintf(buf, sizeof(buf), "%s", res_word(s.nfc));
    else if (s.nfc_tag_present) snprintf(buf, sizeof(buf), "tag %s", s.nfc_uid);
    else snprintf(buf, sizeof(buf), "PASS - hold a tag near");
    set_row(R_NFC, s.nfc, buf);

    /* LoRa: found -> listening -> what it heard. Tap the row to send a status report. */
    if (s.lora == TEST_PENDING) snprintf(buf, sizeof(buf), "...");
    else if (s.lora != TEST_PASS) snprintf(buf, sizeof(buf), "%s  (sync %02X %02X)", res_word(s.lora), s.lora_sync[0], s.lora_sync[1]);
    else if (!s.lora_ready) snprintf(buf, sizeof(buf), "found, setup err %d", s.lora_err);
    else if (s.lora_rx_count == 0) snprintf(buf, sizeof(buf), "#%u listening, TX %s%s", s.ball_id,
                                            s.lora_tx_enabled ? "on" : "off", s.lora_tcxo ? "" : " (xtal)");
    else snprintf(buf, sizeof(buf), "#%u rx %lu tx %lu  %d dBm", s.ball_id, (unsigned long)s.lora_rx_count,
                  (unsigned long)s.lora_tx_count, s.lora_last_rssi);
    {   /* show a new leader message / command on the row for 10 s */
        static uint32_t seen_msg, seen_cmd;
        static int64_t show_until;
        static char note[64];
        int64_t now = esp_timer_get_time() / 1000;
        if (s.leader_msg_count != seen_msg) {
            seen_msg = s.leader_msg_count;
            snprintf(note, sizeof(note), "msg: %s", s.leader_msg);
            show_until = now + 10000;
        }
        if (s.leader_cmd_count != seen_cmd) {
            seen_cmd = s.leader_cmd_count;
            snprintf(note, sizeof(note), "cmd: %s %u", lp_cmd_name(s.leader_cmd), s.leader_cmd_arg);
            show_until = now + 10000;
        }
        if (now < show_until) strlcpy(buf, note, sizeof(buf));
    }
    set_row(R_LORA, s.lora, buf);

    snprintf(buf, sizeof(buf), "%s  (%d changes)", s.lid_closed ? "CLOSED" : "OPEN", s.lid_changes);
    set_row(R_LID, s.lid_changes > 0 ? TEST_PASS : TEST_PENDING, buf);

    set_row(R_LEDS, s.leds, s.leds == TEST_PASS ? "check colours by eye" : res_word(s.leds));

    if (s.batt == TEST_PASS) snprintf(buf, sizeof(buf), "%d%%  (%.2f V)", s.batt_pct, s.batt_v);
    else snprintf(buf, sizeof(buf), "not wired");
    set_row(R_BATT, s.batt, buf);

    if (s.sd == TEST_PASS) snprintf(buf, sizeof(buf), "%llu MB free, %s", s.sd_free_mb,
                                    s.manifest_found ? "journey found" : "no journey");
    else snprintf(buf, sizeof(buf), "%s", s.sd == TEST_FAIL ? "FAIL - FAT32 card?" : "...");
    set_row(R_SD, s.sd, buf);

    if (vol_label) {
        snprintf(buf, sizeof(buf), "%d%%", (int)lv_slider_get_value(vol_slider));
        lv_label_set_text(vol_label, buf);
        lv_obj_set_style_bg_color(row_dot[R_VOL], COL_GOLD, 0);
    }
    set_row(R_AUDIO, s.audio, s.audio == TEST_PASS ? "PASS" : s.audio == TEST_FAIL ? "FAIL" : "press Beep");

    if (!s.journey_active) snprintf(buf, sizeof(buf), "none loaded");
    else if (esp_timer_get_time() / 1000 < s_skip_armed_until) snprintf(buf, sizeof(buf), "tap again to skip step %d", s.stage);
    else if (s.stage) snprintf(buf, sizeof(buf), "step %d  (hold Skip: restart)", s.stage);
    else snprintf(buf, sizeof(buf), "not started");
    set_row(R_JOURNEY, s.journey_active ? TEST_PASS : TEST_PENDING, buf);
    {
        const char *w = esp_timer_get_time() / 1000 < s_skip_armed_until ? "Tap again" : "Skip step";
        lv_obj_t *l = lv_obj_get_child(s_skip_btn, 0);
        if (strcmp(lv_label_get_text(l), w)) lv_label_set_text(l, w);
        lv_obj_set_style_opa(s_skip_btn, s.journey_active ? LV_OPA_COVER : LV_OPA_50, 0);
    }

    if (s.update_text[0])
        snprintf(buf, sizeof(buf), "%s: %s", s.fw_version, s.update_text);
    else
        snprintf(buf, sizeof(buf), "%s %s  [%s]  last reset: %s", s.fw_version, BOARD_NAME, s.ota_partition, logbuf_last_reset());
    set_row(R_FW, s.update_state == LP_UPD_FAILED ? TEST_FAIL : TEST_PASS, buf);
}

static void compass_timer_cb(lv_timer_t *t)
{
    if (lv_screen_active() != scr_compass) return;
    liahona_state_t s;
    STATE_LOCK(); s = g_state; STATE_UNLOCK();
    ui_compass_tick(&s);
}

/* a short tap on the compass goes back to the journey, if one is running,
 * except during a travel task, which stays on the compass until it's done */
static void compass_click_cb(lv_event_t *e)
{
    if (intro_running()) { intro_tap(); return; }
    bool j;
    STATE_LOCK(); j = g_state.journey_active; STATE_UNLOCK();
    if (j && !ui_compass_in_journey()) ui_journey_show();
}

void ui_start(void)
{
    /* Wait as long as it takes for the LVGL lock (-1 = forever). A timeout of 0 means
     * "don't wait" with this BSP, and it returns esp_err_t (ESP_OK = 0), not bool. */
    bsp_display_lock(-1);
    /* Hold 3 s to open the self-test, so campers don't open it by accident
     * (LVGL's default long press is 0.4 s). Long press is only used for that. */
    for (lv_indev_t *in = lv_indev_get_next(NULL); in; in = lv_indev_get_next(in))
        if (lv_indev_get_type(in) == LV_INDEV_TYPE_POINTER) lv_indev_set_long_press_time(in, SELFTEST_HOLD_MS);
    scr_compass = make_screen();
    ui_compass_build(scr_compass);
    lv_obj_add_event_cb(scr_compass, any_touch_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(scr_compass, compass_click_cb, LV_EVENT_SHORT_CLICKED, NULL);
    build_test();
    ui_journey_build();
    ui_cal_build();
    ui_intro_build();
    freeze_watch_start();
    /* Black while the hardware starts, so the compass doesn't show before the intro.
     * Hold 3 s still opens the self-test, in case something hangs at start. */
    scr_boot = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(scr_boot, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(scr_boot, LV_OPA_COVER, 0);
    lv_obj_remove_flag(scr_boot, LV_OBJ_FLAG_SCROLLABLE);
    lv_screen_load(scr_boot);
    lv_timer_create(refresh_cb, 200, NULL);
    lv_timer_create(settings_watch_cb, 50, NULL);
    lv_timer_create(compass_timer_cb, 33, NULL);
    bsp_display_unlock();
}
