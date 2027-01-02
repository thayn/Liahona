/*
 * Compass screen, drawn to match the Liahona concept renderings:
 *
 *  - gold rim, dark warm radial background, faint glow ring (drawn once
 *    into an image at start-up, with dithering so the gradient doesn't band)
 *  - a fixed dial (N at the top) with 36 ticks, as in the concept
 *  - thin cream spindle   -> north
 *  - gold glowing spindle -> the station (or a marked spot); with no station
 *    it rests on north
 *  - with a station but no GPS fix the gold spindle rests 30 deg off north, so
 *    it never looks like a second north needle
 *  - during a journey's travel task: the task heading, countdown, status and a
 *    Hint button sit on this screen too (no separate question screen)
 *  - distance in Cinzel ("340 ft", or metres with DISTANCE_IN_FEET 0) with a small caption ("TO MARKED SPOT")
 *
 * All sizes are the concept's 380 px drawing scaled to the 720 px screen.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "bsp/esp-bsp.h"
#include "board_pins.h"
#include "liahona.h"
#include "ui_fonts.h"
#include "journey_port.h"

#define W   720                    /* the dial is drawn for 720 px ... */
#define CX  (SCREEN_PX / 2)        /* ... and centred on the screen (800 px on the 3.4C) */
#define CY  (SCREEN_PX / 2)
#define BGC 360                    /* centre inside the 720 px background image */
#define DEG (float)(M_PI / 180.0)

/* The background is written straight into an image buffer. On this board the
 * image path shows red and blue swapped compared with LVGL-drawn colours
 * (seen on hardware 2026-11-09: brown came out navy), so swap them here.
 * Set to 0 if the background ever turns blue again. */
#define BG_SWAP_RB 1

/* concept palette */
#define C_GLOW      0xF2C766
#define C_CREAM     0xEDE3CC
#define C_SPINDLE_N 0xE9DFC6
#define C_MUTED     0xB8AB8F
#define C_HUB       0xF3D88F
#define C_HUB_EDGE  0x6B4A1B
#define C_WARN      0xE07A5F
#define C_GOOD      0x9BD18B

/* With a station but no fix, the gold spindle sits this far from north. */
#define NOFIX_OFFSET_DEG 30.0f

static lv_obj_t *s_overlay, *s_lbl_big, *s_lbl_small;
static lv_obj_t *s_lbl_jhead, *s_lbl_jstat, *s_btn_hint;
static bool s_journey;           /* journey info is showing */
static lv_draw_buf_t *s_bg;

/* animated state (degrees, screen angle clockwise from "up") */
static float s_heading = 0;      /* smoothed compass heading */
static float s_target  = 0;      /* smoothed gold-spindle angle */
static float s_drawn_heading = 999, s_drawn_target = 999;

/* intro mode (ui_intro.c): the dial draws itself, the spindles spin and settle */
static bool  s_intro;
static float s_reveal = 1;       /* 0..1: how much of the dial is drawn */
static float s_fade = 1;         /* 0..1: the whole dial's opacity (the intro fades it out at the end) */
#define FO(o) ((lv_opa_t)((o) * s_fade))
static float s_spin;             /* extra turn on both spindles, decays to 0 */
static bool  s_gold_free;        /* gold spindle released to point "the way" */
static float s_gold_bearing;     /* that way, true bearing in degrees */
static lv_obj_t *s_lbl_intro;
static char  s_cap_want[64];            /* the caption asked for; the shown one fades across to it */
static float s_cap_a;                   /* how far the shown caption is faded in, 0..1 */

/* ------------------------------------------------------------------ */
/* Background: rendered once, pixel by pixel                           */

static inline float clampf(float v, float a, float b) { return v < a ? a : v > b ? b : v; }
static inline float mixf(float a, float b, float t)   { return a + (b - a) * t; }

typedef struct { float r, g, b; } rgbf;
static rgbf hex(uint32_t h) { return (rgbf){ (h >> 16) & 0xFF, (h >> 8) & 0xFF, h & 0xFF }; }
static rgbf mixc(rgbf a, rgbf b, float t) { return (rgbf){ mixf(a.r, b.r, t), mixf(a.g, b.g, t), mixf(a.b, b.b, t) }; }

/* coverage of a ring edge at radius e (1 inside, 0 outside, 1-px soft edge) */
static inline float inside(float r, float e) { return clampf(e - r + 0.5f, 0, 1); }

static void build_background(void)
{
    s_bg = lv_draw_buf_create(W, W, LV_COLOR_FORMAT_RGB565, 0);
    if (!s_bg) return;
    const uint32_t stride = s_bg->header.stride;

    const rgbf gold = hex(0xB98F3E), black = hex(0x050403);
    const rgbf g0 = hex(0x2B1D0B), g1 = hex(0x090604), glow = hex(C_GLOW);
    static const uint8_t bayer[4][4] = { {0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5} };

    for (int y = 0; y < W; y++) {
        uint16_t *row = (uint16_t *)(s_bg->data + y * stride);
        for (int x = 0; x < W; x++) {
            float dx = x + 0.5f - BGC, dy = y + 0.5f - BGC;
            float r = sqrtf(dx * dx + dy * dy);

            /* warm radial gradient, centre a little above the middle */
            float gy = dy + 33.0f;
            float t = clampf(sqrtf(dx * dx + gy * gy) / 391.0f, 0, 1);
            rgbf c = mixc(g0, g1, t);

            /* faint glow ring */
            float ring = clampf(1.6f - fabsf(r - 296.0f), 0, 1) * 0.30f;
            c = mixc(c, glow, ring);

            /* black inner bezel, then the gold rim with a little metallic shading */
            c = mixc(black, c, inside(r, 326.0f));
            float shade = 0.85f + 0.25f * clampf(-(dx + dy) / (r * 1.4142f + 1.0f), -1, 1);
            rgbf rim = { gold.r * shade, gold.g * shade, gold.b * shade };
            c = mixc(rim, c, inside(r, 341.0f));
            c = mixc((rgbf){ 0, 0, 0 }, c, inside(r, 360.0f));

            /* ordered dither before cutting to 5-6-5 bits */
            float d = (bayer[y & 3][x & 3] / 16.0f - 0.5f);
            int R = (int)clampf(c.r + d * 8.0f, 0, 255);
            int G = (int)clampf(c.g + d * 4.0f, 0, 255);
            int B = (int)clampf(c.b + d * 8.0f, 0, 255);
#if BG_SWAP_RB
            int tmp = R; R = B; B = tmp;
#endif
            row[x] = (uint16_t)(((R & 0xF8) << 8) | ((G & 0xFC) << 3) | (B >> 3));
        }
    }
}

/* ------------------------------------------------------------------ */
/* Dynamic drawing                                                     */

static void pt(lv_point_precise_t *p, float ang_deg, float r)
{
    p->x = (lv_value_precise_t)(CX + sinf(ang_deg * DEG) * r);
    p->y = (lv_value_precise_t)(CY - cosf(ang_deg * DEG) * r);
}

static void tri(lv_layer_t *L, lv_point_precise_t a, lv_point_precise_t b, lv_point_precise_t c,
                uint32_t col, lv_opa_t opa)
{
    lv_draw_triangle_dsc_t d;
    lv_draw_triangle_dsc_init(&d);
    d.p[0] = a; d.p[1] = b; d.p[2] = c;
    d.color = lv_color_hex(col);
    d.opa = FO(opa);
    lv_draw_triangle(L, &d);
}

/* A spindle: a long thin diamond from `tail` (behind the centre) to `tip`. */
static void spindle(lv_layer_t *L, float ang, float tip, float half_w, float tail,
                    uint32_t col, lv_opa_t opa)
{
    lv_point_precise_t a, b, c, d;
    pt(&a, ang, tip);
    pt(&b, ang + 90, half_w);
    pt(&c, ang + 180, tail);
    pt(&d, ang - 90, half_w);
    tri(L, a, b, d, col, opa);
    tri(L, c, b, d, col, opa);
}

static void letter(lv_layer_t *L, const char *txt, const lv_font_t *f, uint32_t col, float ang, float r)
{
    lv_draw_label_dsc_t d;
    lv_draw_label_dsc_init(&d);
    d.font = f;
    d.color = lv_color_hex(col);
    d.text = txt;
    d.align = LV_TEXT_ALIGN_CENTER;
    d.opa = FO(LV_OPA_COVER);
    int x = (int)(CX + sinf(ang * DEG) * r);
    int y = (int)(CY - cosf(ang * DEG) * r);
    int h = lv_font_get_line_height(f);
    lv_area_t a = { x - 40, y - h / 2, x + 40, y + h / 2 };
    lv_draw_label(L, &d, &a);
}

static void draw_cb(lv_event_t *e)
{
    lv_layer_t *L = lv_event_get_layer(e);
    const float north = -s_heading + s_spin; /* where north is on screen (plus the intro's spin) */
    const int ticks = (int)(s_reveal * 36 + 0.5f);

    /* Fixed dial, like the concept: N at the top, 36 ticks, longer every 30 deg.
     * Only the spindles turn. */
    lv_draw_line_dsc_t ln;
    lv_draw_line_dsc_init(&ln);
    ln.color = lv_color_hex(C_GLOW);
    ln.opa = FO(190);
    ln.width = 4;
    ln.round_start = ln.round_end = 1;
    for (int i = 0; i < ticks; i++) {
        float a = i * 10;
        pt(&ln.p1, a, (i % 3 == 0) ? 254 : 269);
        pt(&ln.p2, a, 284);
        lv_draw_line(L, &ln);
    }
    if (s_reveal < 1.0f) return;             /* the letters and spindles come once the dial is drawn */

    letter(L, "N", &font_cinzel_bold_46, C_GLOW,  0,   216);
    letter(L, "E", &font_cinzel_30,      C_MUTED, 90,  220);
    letter(L, "S", &font_cinzel_30,      C_MUTED, 180, 220);
    letter(L, "W", &font_cinzel_30,      C_MUTED, 270, 220);

    /* diamond on the ring marking the station direction */
    lv_point_precise_t a, b, c, d;
    float ta = s_target;
    pt(&a, ta, 277 + 15); pt(&c, ta, 277 - 15);
    pt(&b, ta + 3.1f, 277); pt(&d, ta - 3.1f, 277);
    tri(L, a, b, d, C_GLOW, LV_OPA_COVER);
    tri(L, c, b, d, C_GLOW, LV_OPA_COVER);

    /* thin north spindle (under the gold one) */
    spindle(L, north, 171, 9.5f, 45, C_SPINDLE_N, 215);

    /* gold spindle with a soft glow: a few widening, faint copies first */
    for (int k = 4; k >= 1; k--) {
        spindle(L, ta, 227 + k * 5, 15 + k * 5, 76 + k * 4, C_GLOW, 26);
    }
    spindle(L, ta, 227, 15, 76, C_GLOW, LV_OPA_COVER);

    /* hub */
    lv_draw_rect_dsc_t hub;
    lv_draw_rect_dsc_init(&hub);
    hub.radius = LV_RADIUS_CIRCLE;
    hub.bg_color = lv_color_hex(C_HUB);
    hub.border_color = lv_color_hex(C_HUB_EDGE);
    hub.border_width = 4;
    hub.bg_opa = FO(LV_OPA_COVER);
    hub.border_opa = FO(LV_OPA_COVER);
    lv_area_t ha = { CX - 17, CY - 17, CX + 17, CY + 17 };
    lv_draw_rect(L, &hub, &ha);
}

/* ------------------------------------------------------------------ */

static float wrap180(float a)
{
    while (a > 180) a -= 360;
    while (a < -180) a += 360;
    return a;
}

/* great-circle distance (m) and initial bearing (deg, true north) */
static void dist_bearing(double lat1, double lon1, double lat2, double lon2, double *dist, double *brg)
{
    const double R = 6371000.0, rad = M_PI / 180.0;
    double p1 = lat1 * rad, p2 = lat2 * rad, dl = (lon2 - lon1) * rad, dp = p2 - p1;
    double h = sin(dp / 2) * sin(dp / 2) + cos(p1) * cos(p2) * sin(dl / 2) * sin(dl / 2);
    *dist = 2 * R * atan2(sqrt(h), sqrt(1 - h));
    double y = sin(dl) * cos(p2), x = cos(p1) * sin(p2) - sin(p1) * cos(p2) * cos(dl);
    *brg = fmod(atan2(y, x) / rad + 360.0, 360.0);
}

/* Called by the UI timer (~30 times a second) inside the LVGL task. */
void ui_compass_tick(const liahona_state_t *s)
{
    /* magnetic -> true heading, then smooth (handles the 359 -> 0 wrap) */
    float h = s->heading_deg + MAG_DECLINATION_DEG;
    s_heading += wrap180(h - s_heading) * 0.18f;
    s_heading = fmodf(s_heading + 360.0f, 360.0f);

    char big[24], small[32];
    float want;
    if (s_intro) {
        /* the intro drives the spindles; captions are the intro's own label */
        if (s_reveal >= 1.0f) {                    /* spin down once the dial is drawn */
            s_spin *= 0.95f;
            if (fabsf(s_spin) < 0.3f) s_spin = 0;
        }
        want = s_gold_free ? s_gold_bearing - s_heading : -s_heading - 1.3f * s_spin;   /* counter-spin */
        s_target += wrap180(want - s_target) * (s_gold_free ? 0.06f : 0.5f);   /* the release swings slowly */
        if (lv_label_get_text(s_lbl_big)[0]) lv_label_set_text(s_lbl_big, "");
        if (lv_label_get_text(s_lbl_small)[0]) lv_label_set_text(s_lbl_small, "");
        lv_area_t a = { CX - 300, CY - 300, CX + 300, CY + 300 };
        lv_obj_invalidate_area(s_overlay, &a);
        return;
    }
    if (s->target_set && s->gps_fix) {
        double dist, brg;
        dist_bearing(s->gps_lat, s->gps_lon, s->target_lat, s->target_lon, &dist, &brg);
        want = (float)brg - s_heading;
#if DISTANCE_IN_FEET
        double ft = dist * 3.28084;
        if (ft < 1000) snprintf(big, sizeof(big), "%d ft", (int)(ft + 0.5));
        else snprintf(big, sizeof(big), "%.1f mi", ft / 5280.0);
#else
        if (dist < 1000) snprintf(big, sizeof(big), "%d m", (int)(dist + 0.5));
        else snprintf(big, sizeof(big), "%.1f km", dist / 1000.0);
#endif
        snprintf(small, sizeof(small), "TO MARKED SPOT");
    } else {
        /* no station: the gold spindle rests on north (no drifting, which
         * on the bench looked like the dial was out of step with the spindles).
         * Station but no fix: rest a little off north so the two needles don't
         * sit on top of each other and look like one compass. */
        want = -s_heading + (s->target_set ? NOFIX_OFFSET_DEG : 0.0f);
        if (s->mag == TEST_PASS) snprintf(big, sizeof(big), "%d\xC2\xB0", (int)(s_heading + 0.5f) % 360);
        else snprintf(big, sizeof(big), "--");
        snprintf(small, sizeof(small), s->target_set ? "WAITING FOR GPS" : "NO STATION SET");
    }
    s_target += wrap180(want - s_target) * 0.15f;

    if (strcmp(lv_label_get_text(s_lbl_big), big)) lv_label_set_text(s_lbl_big, big);
    if (strcmp(lv_label_get_text(s_lbl_small), small)) lv_label_set_text(s_lbl_small, small);

    /* only redraw the dial when something visibly moved */
    if (fabsf(wrap180(s_heading - s_drawn_heading)) > 0.25f ||
        fabsf(wrap180(s_target - s_drawn_target)) > 0.25f) {
        s_drawn_heading = s_heading;
        s_drawn_target = s_target;
        lv_area_t a = { CX - 300, CY - 300, CX + 300, CY + 300 };
        lv_obj_invalidate_area(s_overlay, &a);
    }
}

static void set_text(lv_obj_t *l, const char *t)
{
    if (strcmp(lv_label_get_text(l), t)) lv_label_set_text(l, t);
}

static void hint_cb(lv_event_t *e) { journey_ui_hint(); }

void ui_compass_journey(const jv_view_t *v)
{
    if (!s_lbl_jhead) return;
    s_journey = v != NULL;
    if (!v) {
        lv_obj_add_flag(s_lbl_jhead, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_lbl_jstat, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_btn_hint, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    char head[96];
    if (v->countdown_s >= 0) snprintf(head, sizeof(head), "%s  %d:%02d", v->heading, v->countdown_s / 60, v->countdown_s % 60);
    else snprintf(head, sizeof(head), "%s", v->heading);
    set_text(s_lbl_jhead, head);
    const char *st = v->status[0] ? v->status : v->hint;   /* a flash first, else the last hint */
    set_text(s_lbl_jstat, st);
    lv_obj_set_style_text_color(s_lbl_jstat, lv_color_hex(
        !v->status[0] ? C_CREAM :
        strstr(v->status, "Not") || strstr(v->status, "ran out") ? C_WARN :
        strstr(v->status, "arrived") || strstr(v->status, "Found") ? C_GOOD : C_GLOW), 0);
    lv_obj_remove_flag(s_lbl_jhead, LV_OBJ_FLAG_HIDDEN);
    if (st[0]) lv_obj_remove_flag(s_lbl_jstat, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(s_lbl_jstat, LV_OBJ_FLAG_HIDDEN);
    if (v->can_hint) lv_obj_remove_flag(s_btn_hint, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(s_btn_hint, LV_OBJ_FLAG_HIDDEN);
}

bool ui_compass_in_journey(void) { return s_journey; }

float ui_compass_heading(void) { return s_heading; }

void ui_compass_intro(bool on)
{
    s_intro = on;
    s_gold_free = false;
    s_spin = on ? 1080.0f : 0;                 /* three fast turns, slowing to a stop */
    s_reveal = on ? 0 : 1;
    s_fade = 1;
    s_target = -s_heading;
    s_cap_want[0] = 0;
    s_cap_a = 0;
    if (s_lbl_intro) {
        lv_label_set_text(s_lbl_intro, "");
        lv_obj_set_style_opa(s_lbl_intro, LV_OPA_COVER, 0);
        if (on) lv_obj_remove_flag(s_lbl_intro, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(s_lbl_intro, LV_OBJ_FLAG_HIDDEN);
    }
    if (on) ui_compass_journey(NULL);
}

void ui_compass_intro_fade(float a) { s_fade = a < 0 ? 0 : a > 1 ? 1 : a; }
const void *ui_compass_bg(void) { return s_bg; }

void ui_compass_intro_set(float reveal, bool gold_free, float gold_bearing, const char *caption)
{
    s_reveal = reveal < 0 ? 0 : reveal > 1 ? 1 : reveal;
    if (gold_free && !s_gold_free) s_gold_bearing = gold_bearing;
    s_gold_free = gold_free;
    if (!s_lbl_intro) return;
    if (caption) strlcpy(s_cap_want, caption, sizeof s_cap_want);
    /* crossfade: the old caption fades out (~250 ms), then the new one fades in (~400 ms) */
    const char *shown = lv_label_get_text(s_lbl_intro);
    if (strcmp(shown, s_cap_want)) {
        s_cap_a -= 0.14f;
        if (s_cap_a <= 0) { s_cap_a = 0; lv_label_set_text(s_lbl_intro, s_cap_want); }
    } else if (s_cap_want[0]) {
        s_cap_a += 0.09f;
        if (s_cap_a > 1) s_cap_a = 1;
    }
    float a = s_cap_a * s_reveal * s_fade;
    if (!lv_label_get_text(s_lbl_intro)[0] || a <= 0.01f) { lv_obj_add_flag(s_lbl_intro, LV_OBJ_FLAG_HIDDEN); return; }
    lv_obj_remove_flag(s_lbl_intro, LV_OBJ_FLAG_HIDDEN);
    /* per-part opacity (cheap), not whole-object opacity (slow in software) */
    lv_obj_set_style_text_opa(s_lbl_intro, (lv_opa_t)(255 * a), 0);
    lv_obj_set_style_bg_opa(s_lbl_intro, (lv_opa_t)(215 * a), 0);
    lv_obj_set_style_border_opa(s_lbl_intro, (lv_opa_t)(110 * a), 0);
}

void ui_compass_build(lv_obj_t *scr)
{
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);

    build_background();
    if (s_bg) {
        lv_obj_t *img = lv_image_create(scr);
        lv_image_set_src(img, s_bg);
        lv_obj_set_pos(img, UI_OFS, UI_OFS);
    }

    s_lbl_big = lv_label_create(scr);
    lv_obj_set_style_text_font(s_lbl_big, &font_cinzel_56, 0);
    lv_obj_set_style_text_color(s_lbl_big, lv_color_hex(C_CREAM), 0);
    lv_label_set_text(s_lbl_big, "");
    lv_obj_align(s_lbl_big, LV_ALIGN_CENTER, 0, 112);

    s_lbl_small = lv_label_create(scr);
    lv_obj_set_style_text_font(s_lbl_small, &font_inter_22, 0);
    lv_obj_set_style_text_color(s_lbl_small, lv_color_hex(C_MUTED), 0);
    lv_obj_set_style_text_letter_space(s_lbl_small, 5, 0);
    lv_label_set_text(s_lbl_small, "");
    lv_obj_align(s_lbl_small, LV_ALIGN_CENTER, 0, 166);

    s_overlay = lv_obj_create(scr);
    lv_obj_remove_style_all(s_overlay);
    lv_obj_set_size(s_overlay, SCREEN_PX, SCREEN_PX);
    lv_obj_set_pos(s_overlay, 0, 0);
    lv_obj_remove_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(s_overlay, draw_cb, LV_EVENT_DRAW_MAIN_END, NULL);

    /* journey info, above the overlay so it reads over the needles */
    s_lbl_jhead = lv_label_create(scr);
    lv_obj_set_style_text_font(s_lbl_jhead, &font_cinzel_30, 0);
    lv_obj_set_style_text_color(s_lbl_jhead, lv_color_hex(C_GLOW), 0);
    lv_label_set_text(s_lbl_jhead, "");
    lv_obj_align(s_lbl_jhead, LV_ALIGN_CENTER, 0, -150);

    s_lbl_jstat = lv_label_create(scr);
    lv_obj_set_style_text_font(s_lbl_jstat, &font_inter_22, 0);
    lv_obj_set_width(s_lbl_jstat, 400);
    lv_obj_set_style_text_align(s_lbl_jstat, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(s_lbl_jstat, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_bg_color(s_lbl_jstat, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_lbl_jstat, LV_OPA_60, 0);
    lv_obj_set_style_radius(s_lbl_jstat, 10, 0);
    lv_obj_set_style_pad_all(s_lbl_jstat, 6, 0);
    lv_label_set_text(s_lbl_jstat, "");
    lv_obj_align(s_lbl_jstat, LV_ALIGN_TOP_MID, 0, 230);

    /* intro captions, on a dark pill over the needles so a passing needle never
     * crosses the words; low on the dial, below the hub */
    s_lbl_intro = lv_label_create(scr);
    lv_obj_set_style_text_font(s_lbl_intro, &font_cinzel_30, 0);
    lv_obj_set_style_text_color(s_lbl_intro, lv_color_hex(C_CREAM), 0);
    lv_obj_set_style_text_align(s_lbl_intro, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_bg_color(s_lbl_intro, lv_color_hex(0x070B14), 0);
    lv_obj_set_style_bg_opa(s_lbl_intro, 0, 0);
    lv_obj_set_style_border_color(s_lbl_intro, lv_color_hex(C_GLOW), 0);
    lv_obj_set_style_border_width(s_lbl_intro, 1, 0);
    lv_obj_set_style_border_opa(s_lbl_intro, 0, 0);
    lv_obj_set_style_radius(s_lbl_intro, 30, 0);
    lv_obj_set_style_pad_hor(s_lbl_intro, 26, 0);
    lv_obj_set_style_pad_ver(s_lbl_intro, 12, 0);
    lv_obj_set_width(s_lbl_intro, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(s_lbl_intro, 560, 0);
    lv_label_set_long_mode(s_lbl_intro, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s_lbl_intro, "");
    lv_obj_align(s_lbl_intro, LV_ALIGN_CENTER, 0, 170);
    lv_obj_add_flag(s_lbl_intro, LV_OBJ_FLAG_HIDDEN);

    s_btn_hint = lv_button_create(scr);
    lv_obj_set_size(s_btn_hint, 140, 52);
    lv_obj_set_style_bg_color(s_btn_hint, lv_color_hex(0x2A1E10), 0);
    lv_obj_set_style_border_color(s_btn_hint, lv_color_hex(C_GLOW), 0);
    lv_obj_set_style_border_width(s_btn_hint, 2, 0);
    lv_obj_set_style_radius(s_btn_hint, 26, 0);
    lv_obj_t *t = lv_label_create(s_btn_hint);
    lv_obj_set_style_text_font(t, &font_inter_22, 0);
    lv_obj_set_style_text_color(t, lv_color_hex(C_CREAM), 0);
    lv_label_set_text(t, "Hint");
    lv_obj_center(t);
    lv_obj_align(s_btn_hint, LV_ALIGN_CENTER, 0, 224);
    lv_obj_add_event_cb(s_btn_hint, hint_cb, LV_EVENT_CLICKED, NULL);
    ui_compass_journey(NULL);
}
