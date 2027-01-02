/* The intro: what the ball does the first time it wakes up.
 *
 *   1. Awakening  - dark, a gold spark, ripples, the LED band lights all the way round, a rising chime,
 *                   "THE LIAHONA".
 *   2. The record - 1 Nephi 16:10, a phrase at a time.
 *   3. The clip   - media/intro.lmv (the manager makes it from intro.mp4), skipped if it isn't there.
 *   4. The compass- the dial draws itself, the spindles spin and settle: one points north, the other
 *                   "the way". Turn the ball and it keeps pointing.
 *   5. Faith      - 1 Nephi 16:28, then "Hold your token to the Liahona". Any tag will do: the roster
 *                   name if it has one, else "traveler". After 20 s a quiet "continue without a token".
 *   6. Finale     - "Your journey begins", then the journey (or the compass if none is loaded).
 *
 * A tap on the screen moves on to the next part. Holding for the self-test stops it.
 *
 * It only ever plays ahead of step 1: at the start of the journey (or with no journey
 * loaded), never when the ball restarts part-way through. When is set by liahona/intro.txt
 * on the SD card (no file = "start"):
 *     when=start       play when the ball starts (or the journey is restarted) at step 1
 *                      ("boot" means the same)
 *     when=lid         play the first time the lid is opened, at step 1 (the camp morning)
 *     when=off         never (the Intro button on the self-test page still plays it)
 *     clip=intro.mp4   the clip to show (from the journey's media)
 *
 * Runs in the LVGL task (its own lv_timer); the journey leaves taps and the screen alone while
 * g_state.intro_active is set. */
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <sys/stat.h>
#include "esp_log.h"
#include "bsp/esp-bsp.h"
#include "liahona.h"
#include "ui_fonts.h"
#include "board_pins.h"
#include "video.h"

static const char *TAG = "intro";

#define C_BLACK 0x000000
#define C_GOLD  0xD9A441
#define C_GLOW  0xFFD27A
#define C_CREAM 0xF3E6C4
#define C_DIM   0x8A7A5A

enum { S_IDLE, S_WAKE, S_RECORD, S_CLIP, S_COMPASS, S_FAITH, S_WELCOME, S_FINALE };
enum { MODE_BOOT, MODE_LID, MODE_OFF };

static int  s_mode = MODE_BOOT;
static char s_clip[64] = "intro.mp4";
static bool s_played;             /* this boot (lid mode plays once) */
static int  s_lid_seen = -1;      /* lid_changes when we last looked */
static bool s_lid_was_closed;

static lv_obj_t *scr, *s_prev;
static lv_obj_t *s_spark, *s_halo[3], *s_ring[3], *s_title, *s_text, *s_ref, *s_prompt, *s_skip, *s_big;
static lv_timer_t *s_timer;
static int  s_state = S_IDLE;
static int  s_t;                  /* ms since this part started */
static int  s_jump;               /* a tap asks to move to the next milestone */

/* per-part working values */
static bool  s_clip_started, s_compass_released, s_turned, s_prompting;
static float s_h0;
static lv_obj_t *s_bgimg;          /* the dial's background, faded up at the start */
static int   s_page;              /* which half of 1 Nephi 16:10 is up */
static int   s_turn_at, s_prompt_at, s_pulse_at;
static uint32_t s_tap_seq;
static char  s_name[48];

/* ------------------------------------------------------------------ helpers */

static float ramp(int t, int from, int dur)           /* 0 before, 1 after, linear between */
{
    if (t <= from) return 0;
    if (t >= from + dur) return 1;
    return (float)(t - from) / dur;
}

static float ease(float x) { return x * x * (3 - 2 * x); }

/* Fade by the part's own opacity (text, border or fill), never the whole-object opacity,
 * which makes LVGL draw the object into an off-screen layer every frame. A fill's full
 * opacity is kept in the object's user data (255 if not set). */
static void fade(lv_obj_t *o, float a)
{
    if (a < 0) a = 0;
    if (a > 1) a = 1;
    if (lv_obj_check_type(o, &lv_label_class)) { lv_obj_set_style_text_opa(o, (lv_opa_t)(255 * a), 0); return; }
    if (lv_obj_get_style_border_width(o, 0) > 0) { lv_obj_set_style_border_opa(o, (lv_opa_t)(255 * a), 0); return; }
    uintptr_t full = (uintptr_t)lv_obj_get_user_data(o);
    lv_obj_set_style_bg_opa(o, (lv_opa_t)((full ? full : 255) * a), 0);
}

/* The spark: a bright dot with three soft rings of light round it (plain translucent
 * circles: box shadows are far too slow to redraw every frame in software). */
static void spark(int d, int glow, float a, int dy)
{
    if (a <= 0.01f) {
        lv_obj_add_flag(s_spark, LV_OBJ_FLAG_HIDDEN);
        for (int i = 0; i < 3; i++) lv_obj_add_flag(s_halo[i], LV_OBJ_FLAG_HIDDEN);
        return;
    }
    for (int i = 2; i >= 0; i--) {
        int hd = d + glow * (i + 1) * 2 / 3;
        lv_obj_remove_flag(s_halo[i], LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(s_halo[i], hd, hd);
        lv_obj_align(s_halo[i], LV_ALIGN_CENTER, 0, dy);
        fade(s_halo[i], a);
    }
    lv_obj_remove_flag(s_spark, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_size(s_spark, d, d);
    lv_obj_align(s_spark, LV_ALIGN_CENTER, 0, dy);
    fade(s_spark, a);
}

static void ring(lv_obj_t *o, int d, float a, int width)
{
    if (a <= 0.01f || d < 4) { lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN); return; }
    lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_size(o, d, d);
    lv_obj_center(o);
    lv_obj_set_style_border_width(o, width, 0);
    fade(o, a);
}

static void hide_all(void)
{
    lv_obj_t *all[] = { s_spark, s_halo[0], s_halo[1], s_halo[2], s_ring[0], s_ring[1], s_ring[2], s_title, s_text, s_ref, s_prompt, s_skip, s_big };
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) lv_obj_add_flag(all[i], LV_OBJ_FLAG_HIDDEN);
}

static void show(lv_obj_t *o, float a) { lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN); fade(o, a); }

/* Scripture revealed a phrase at a time. The whole text is always laid out (unrevealed words in black)
 * so lines never re-wrap as it appears. */
static const char *V10[] = {
    "And it came to pass that as my father arose in the morning,",
    " and went forth to the tent door,",
    " to his great astonishment he beheld upon the ground",
    " a round ball of curious workmanship;",
    " and it was of fine brass.",
    " And within the ball were two spindles;",
    " and the one pointed the way",
    " whither we should go into the wilderness.",
};
static const char *V28[] = {
    "And I, Nephi, beheld the pointers which were in the ball,",
    " that they did work according to",
    " the faith and diligence and heed",
    " which we did give unto them.",
};
#define PHRASE_MS 1500

/* Scripture a phrase at a time, one phrase per line, each fading in on its own. (No
 * colour tags: LVGL's tags break when a coloured run wraps onto the next line.)
 * `a` fades the whole verse in and out. */
#define MAX_LINES 4                /* a screenful at this size; longer verses take two pages */
static lv_obj_t *s_line[MAX_LINES];

static void reveal(const char **ph, int n, int t, float a)     /* t: ms into the reveal */
{
    lv_obj_remove_flag(s_text, LV_OBJ_FLAG_HIDDEN);
    for (int i = 0; i < MAX_LINES; i++) {
        if (i >= n) { lv_obj_add_flag(s_line[i], LV_OBJ_FLAG_HIDDEN); continue; }
        const char *txt = ph[i] + strspn(ph[i], " ");
        if (strcmp(lv_label_get_text(s_line[i]), txt)) lv_label_set_text(s_line[i], txt);
        lv_obj_remove_flag(s_line[i], LV_OBJ_FLAG_HIDDEN);
        fade(s_line[i], ease(ramp(t, i * PHRASE_MS, PHRASE_MS)) * a);
    }
}

static void go(int state)
{
    s_state = state;
    s_t = -33;                    /* the tick adds 33 after this, so the part's first frame sees t == 0 */
    s_jump = 0;
    hide_all();
    ESP_LOGI(TAG, "part %d", state);
}

static void finish(void)
{
    ui_compass_intro(false);
    s_state = S_IDLE;
    lv_timer_pause(s_timer);
    STATE_LOCK(); g_state.intro_active = false; bool j = g_state.journey_active; STATE_UNLOCK();
    leds_set_mode(0);
    ESP_LOGI(TAG, "done");
    if (j) ui_journey_show();
    else ui_show_compass();
}

static bool clip_exists(void)
{
    char path[160], base[64];
    strlcpy(base, s_clip, sizeof base);
    char *dot = strrchr(base, '.');
    if (dot) *dot = 0;
    snprintf(path, sizeof path, CONTENT_MEDIA_DIR "/%s.lmv", base);
    struct stat st;
    return stat(path, &st) == 0 && st.st_size > 64;
}

/* ------------------------------------------------------------------ the parts */

static void part_wake(void)
{
    const int t = s_t;
    if (t == 0) leds_set_mode(2);
    if (s_bgimg && t <= 1040) lv_obj_set_style_image_opa(s_bgimg, (lv_opa_t)(255 * ease(ramp(t, 0, 1000))), 0);
    if (t >= 800 && t - 33 < 800) { leds_set_mode(5); audio_intro_sound(0); }

    /* the spark: grows, glows, then settles to a small light */
    float g = ramp(t, 800, 900);
    float shrink = ramp(t, 3000, 1200);
    int d = (int)(6 + 34 * ease(g) - 18 * ease(shrink));
    if (t >= 800) spark(d, (int)(10 + 70 * g * (1 - 0.6f * shrink)), g, 0);
    /* three ripples running out to the rim */
    for (int i = 0; i < 3; i++) {
        float r = ramp(t, 1300 + i * 450, 2200);
        ring(s_ring[i], (int)(40 + 600 * ease(r)), r > 0 && r < 1 ? 0.8f * (1 - r) : 0, 3);
    }
    /* the name, then away */
    if (t >= 3000) {
        float a = ease(ramp(t, 3000, 1200)) * (1 - ramp(t, 7000, 800));
        show(s_title, a);
        lv_obj_set_style_text_letter_space(s_title, (int)(4 + 10 * (1 - ease(ramp(t, 3000, 2500)))), 0);
    }
    if (s_jump || t >= 7800) go(S_RECORD);
}

static void part_record(void)
{
    /* two pages of four phrases, so the text can be big enough to read at arm's length */
    const int n = MAX_LINES, pages = sizeof V10 / sizeof V10[0] / MAX_LINES, all = n * PHRASE_MS;
    if (s_t == 0) s_page = 0;
    const bool last = s_page == pages - 1;
    const int hold = last ? 4000 : 2000;                           /* after the last phrase is up */
    if (s_jump == 1 && s_t < all) { s_t = all; s_jump = 0; }       /* first tap: show the whole page */
    const float away = 1 - ramp(s_t, all + hold, 700);
    reveal(V10 + s_page * n, n, s_t, away);
    if (last && s_t >= all) show(s_ref, ramp(s_t, all, 800) * away);
    if (!last && (s_jump || s_t >= all + hold + 700)) {
        s_page++;
        s_jump = 0;
        s_t = 0;                                                   /* the tick makes it 33: not the "first frame" */
        reveal(V10 + s_page * n, n, 0, 0);
        return;
    }
    if (s_jump || s_t >= all + hold + 700) {
        go(clip_exists() ? S_CLIP : S_COMPASS);
    }
}

static void part_clip(void)
{
    if (!s_clip_started) {
        s_clip_started = true;
        leds_set_mode(0);
        video_play(s_clip);
        return;
    }
    /* the player overlays the screen; give it a moment to start, then wait for the end */
    if (s_t > 1500 && !video_busy()) go(S_COMPASS);
    if (s_t > 5 * 60 * 1000) { video_stop(); go(S_COMPASS); }
}

static void part_compass(void)
{
    const int t = s_t;
    if (t == 0) {
        s_compass_released = false;
        s_turned = false;
        s_turn_at = 0;
        ui_compass_intro(true);
        ui_show_compass_plain();                 /* the dial draws itself in; no full-screen fade */
        audio_intro_sound(1);
        leds_set_mode(3);
    }
    /* a tap moves to the next line of the script */
    if (s_jump) {
        s_jump = 0;
        if (t < 5000) s_t = 5000;
        else if (t < 9000) s_t = 9000;
        else if (t < 12500 && !s_turned) s_t = 12500;
        else if (!s_turned) { s_turned = true; s_turn_at = t; }
        else s_t = s_turn_at + 4000;
    }
    const char *cap = "";
    if (s_t >= 2000) cap = "One spindle points north";
    if (s_t >= 5000) {
        cap = "The other points the way";
        if (!s_compass_released) { s_compass_released = true; s_h0 = ui_compass_heading(); }
    }
    /* Say exactly what to do: hold it flat and turn around, and watch the gold spindle
     * stay pointing the same way while everything else swings. */
    /* no compass chip answering (check the self-test's Compass line): nothing would move,
     * so don't ask anyone to turn around */
    bool mag_ok;
    STATE_LOCK(); mag_ok = g_state.mag == TEST_PASS; STATE_UNLOCK();
    if (s_t >= 9000 && !s_turned && !mag_ok) { s_turned = true; s_turn_at = s_t; ESP_LOGW(TAG, "no compass: skipping the turn"); }
    if (s_t >= 9000 && !s_turned) {
        cap = s_t < 12500 ? "Hold the Liahona flat and turn around" : "Watch the gold spindle";
        if (s_turn_at == 0) { s_turn_at = -1; s_h0 = ui_compass_heading(); }
        float d = fabsf(fmodf(ui_compass_heading() - s_h0 + 540.0f, 360.0f) - 180.0f);
        if (d > 60 || s_t > 9000 + 12000) { s_turned = true; s_turn_at = s_t; }
    }
    if (s_turned) cap = "It always knows the way";
    /* at the end the dial and caption fade away together before the verse */
    const int end = s_turned ? s_turn_at + 4500 : 1 << 30;
    ui_compass_intro_fade(1 - ease(ramp(s_t, end, 900)));
    ui_compass_intro_set(ease(ramp(s_t, 0, 1500)), s_compass_released, s_h0 + 135.0f, cap);
    if (s_turned && s_t >= end + 900) {
        lv_screen_load(scr);                     /* same background, dial faded away: a plain switch */
        ui_compass_intro(false);
        go(S_FAITH);
    }
}

static void part_faith(void)
{
    const int n = sizeof V28 / sizeof V28[0], all = n * PHRASE_MS;
    if (s_t == 0) { s_prompting = false; s_prompt_at = 0; }
    if (!s_prompting) {
        if (s_jump == 1 && s_t < all) { s_t = all; s_jump = 0; }
        reveal(V28, n, s_t, 1 - ramp(s_t, all + 4000, 600));
        if (s_jump || s_t >= all + 4600) {
            s_jump = 0;
            s_prompting = true;
            s_prompt_at = s_t;
            s_pulse_at = -100000;
            lv_obj_add_flag(s_text, LV_OBJ_FLAG_HIDDEN);
            STATE_LOCK(); s_tap_seq = g_state.nfc_tap_seq; STATE_UNLOCK();
        }
        return;
    }
    /* "Hold your token to the Liahona": rings drawn in toward the centre */
    s_jump = 0;                                     /* a token is needed here; the skip link moves on */
    int k = s_t - s_prompt_at;
    show(s_prompt, ease(ramp(k, 0, 800)));
    for (int i = 0; i < 3; i++) {
        float ph = fmodf((k / 2400.0f) + i / 3.0f, 1.0f);
        ring(s_ring[i], (int)(520 - 380 * ph), ease(ramp(k, 0, 800)) * 0.7f * sinf((float)M_PI * ph), 4);
    }
    if (k - s_pulse_at > 6000) { s_pulse_at = k; leds_set_mode(3); }
    if (k > 20000) show(s_skip, 0.75f * ramp(k, 20000, 1500));

    uint32_t seq; char uid[24];
    STATE_LOCK(); seq = g_state.nfc_tap_seq; strlcpy(uid, g_state.nfc_tap_uid, sizeof uid); STATE_UNLOCK();
    if (seq != s_tap_seq) {
        if (!journey_ui_name_for_tag(uid, s_name, sizeof s_name)) strlcpy(s_name, "traveler", sizeof s_name);
        ESP_LOGI(TAG, "token %s -> %s", uid, s_name);
        go(S_WELCOME);
    }
}

static void skip_cb(lv_event_t *e)
{
    if (s_state != S_FAITH || !s_prompting) return;
    strlcpy(s_name, "traveler", sizeof s_name);
    go(S_WELCOME);
}

static void part_welcome(void)
{
    const int t = s_t;
    if (t == 0) { leds_set_mode(6); audio_intro_sound(2); }
    /* a burst out from the centre */
    for (int i = 0; i < 3; i++) {
        float r = ramp(t, i * 160, 1100);
        ring(s_ring[i], (int)(60 + 620 * ease(r)), r > 0 && r < 1 ? (1 - r) : 0, 8 - 2 * i);
    }
    float g = ramp(t, 0, 250) * (1 - ramp(t, 700, 900));
    spark(120, 120, g, 0);

    char buf[80];
    snprintf(buf, sizeof buf, "Welcome,\n%s", s_name);
    if (strcmp(lv_label_get_text(s_big), buf)) lv_label_set_text(s_big, buf);
    show(s_big, ease(ramp(t, 500, 900)) * (1 - ramp(t, 4500, 700)));
    if (s_jump || t >= 5200) go(S_FINALE);
}

static void part_finale(void)
{
    const int t = s_t;
    if (t == 0) lv_label_set_text(s_big, "Your journey\nbegins");
    show(s_big, ease(ramp(t, 0, 900)) * (1 - ramp(t, 3200, 800)));
    spark(14, 40, 0.6f * ramp(t, 0, 900) * (1 - ramp(t, 3200, 800)), 120);
    if (s_jump || t >= 4000) finish();
}

static void tick_cb(lv_timer_t *tm)
{
    if (s_state == S_IDLE) return;
    switch (s_state) {
    case S_WAKE:    part_wake();    break;
    case S_RECORD:  part_record();  break;
    case S_CLIP:    part_clip();    break;
    case S_COMPASS: part_compass(); break;
    case S_FAITH:   part_faith();   break;
    case S_WELCOME: part_welcome(); break;
    case S_FINALE:  part_finale();  break;
    }
    if (s_state != S_IDLE) s_t += 33;
}

/* ------------------------------------------------------------------ public */

void intro_tap(void) { if (s_state != S_IDLE) s_jump = 1; }
bool intro_running(void) { return s_state != S_IDLE; }

static void screen_tap_cb(lv_event_t *e) { intro_tap(); }

void intro_abort(void)
{
    if (s_state == S_IDLE) return;
    if (s_state == S_CLIP) video_stop();
    ui_compass_intro(false);
    s_state = S_IDLE;
    lv_timer_pause(s_timer);
    STATE_LOCK(); g_state.intro_active = false; STATE_UNLOCK();
    leds_set_mode(0);
    ESP_LOGI(TAG, "stopped");
}

void intro_play(void)
{
    if (!scr) return;
    s_played = true;
    s_clip_started = false;
    STATE_LOCK(); g_state.intro_active = true; STATE_UNLOCK();
    audio_stop();
    s_prev = lv_screen_active();
    lv_screen_load(scr);
    go(S_WAKE);
    lv_timer_resume(s_timer);
}

static void read_config(void)
{
    FILE *f = fopen(CONTENT_DIR "/intro.txt", "r");
    if (!f) return;                                  /* no file: play at boot */
    char line[96];
    while (fgets(line, sizeof line, f)) {
        char *v = strchr(line, '=');
        if (!v) continue;
        *v++ = 0;
        v[strcspn(v, "\r\n \t")] = 0;
        char *k = line + strspn(line, " \t");
        k[strcspn(k, " \t")] = 0;
        if (!strcmp(k, "when")) s_mode = !strcmp(v, "lid") ? MODE_LID : !strcmp(v, "off") ? MODE_OFF : MODE_BOOT;   /* start/boot */
        else if (!strcmp(k, "clip") && v[0]) strlcpy(s_clip, v, sizeof s_clip);
    }
    fclose(f);
}

/* At start-up: read the settings. The journey task plays it (intro_at_start) once it
 * knows the ball is at step 1. */
void intro_boot(void)
{
    if (g_state.sd == TEST_PASS) read_config();
    ESP_LOGI(TAG, "when=%s clip=%s", s_mode == MODE_LID ? "lid" : s_mode == MODE_OFF ? "off" : "start", s_clip);
}
bool intro_at_start(void) { return s_mode == MODE_BOOT; }
void intro_play_locked(void)
{
    bsp_display_lock(-1);
    intro_play();
    bsp_display_unlock();
}

/* lid mode: the first opening after the ball has been seen closed */
void intro_lid_check(void)
{
    if (s_mode != MODE_LID || s_played || s_state != S_IDLE) return;
    bool closed; int changes;
    STATE_LOCK(); closed = g_state.lid_closed; changes = g_state.lid_changes; STATE_UNLOCK();
    if (closed) s_lid_was_closed = true;
    if (s_lid_seen < 0) { s_lid_seen = changes; return; }
    if (changes != s_lid_seen) {
        s_lid_seen = changes;
        if (!closed && s_lid_was_closed && journey_at_step1_start()) { ESP_LOGI(TAG, "lid opened"); intro_play(); }
    }
}

void ui_intro_build(void)
{
    scr = lv_obj_create(NULL);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    /* the compass's background, so moving between the intro and the dial is seamless */
    if (ui_compass_bg()) {
        s_bgimg = lv_image_create(scr);
        lv_image_set_src(s_bgimg, ui_compass_bg());
        lv_obj_set_pos(s_bgimg, UI_OFS, UI_OFS);
        lv_obj_remove_flag(s_bgimg, LV_OBJ_FLAG_CLICKABLE);
    }
    lv_obj_add_event_cb(scr, screen_tap_cb, LV_EVENT_SHORT_CLICKED, NULL);

    for (int i = 0; i < 3; i++) {
        s_ring[i] = lv_obj_create(scr);
        lv_obj_remove_style_all(s_ring[i]);
        lv_obj_set_style_radius(s_ring[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_color(s_ring[i], lv_color_hex(C_GOLD), 0);
        lv_obj_set_style_border_width(s_ring[i], 3, 0);
        lv_obj_remove_flag(s_ring[i], LV_OBJ_FLAG_CLICKABLE);
    }

    static const uint8_t halo_opa[3] = { 90, 45, 20 };          /* inner to outer */
    for (int i = 0; i < 3; i++) {
        s_halo[i] = lv_obj_create(scr);
        lv_obj_remove_style_all(s_halo[i]);
        lv_obj_set_style_radius(s_halo[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(s_halo[i], lv_color_hex(C_GOLD), 0);
        lv_obj_set_user_data(s_halo[i], (void *)(uintptr_t)halo_opa[i]);
        lv_obj_remove_flag(s_halo[i], LV_OBJ_FLAG_CLICKABLE);
    }
    s_spark = lv_obj_create(scr);
    lv_obj_remove_style_all(s_spark);
    lv_obj_set_style_radius(s_spark, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_spark, lv_color_hex(C_GLOW), 0);
    lv_obj_set_style_bg_opa(s_spark, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_spark, LV_OBJ_FLAG_CLICKABLE);

    s_title = lv_label_create(scr);
    lv_obj_set_style_text_font(s_title, &font_cinzel_56, 0);
    lv_obj_set_style_text_color(s_title, lv_color_hex(C_GLOW), 0);
    lv_label_set_text(s_title, "THE LIAHONA");
    lv_obj_align(s_title, LV_ALIGN_CENTER, 0, 110);

    s_text = lv_obj_create(scr);                              /* a column of phrase lines */
    lv_obj_remove_style_all(s_text);
    lv_obj_remove_flag(s_text, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(s_text, 600, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_text, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_text, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(s_text, 10, 0);
    lv_obj_align(s_text, LV_ALIGN_CENTER, 0, -20);
    for (int i = 0; i < MAX_LINES; i++) {
        s_line[i] = lv_label_create(s_text);
        lv_obj_set_style_text_font(s_line[i], &font_inter_36, 0);
        lv_obj_set_style_text_color(s_line[i], lv_color_hex(C_CREAM), 0);
        lv_obj_set_style_text_align(s_line[i], LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_width(s_line[i], 600);
        lv_label_set_long_mode(s_line[i], LV_LABEL_LONG_WRAP);
        lv_label_set_text(s_line[i], "");
    }

    s_ref = lv_label_create(scr);
    lv_obj_set_style_text_font(s_ref, &font_cinzel_30, 0);
    lv_obj_set_style_text_color(s_ref, lv_color_hex(C_GOLD), 0);
    lv_label_set_text(s_ref, "1 Nephi 16:10");
    lv_obj_align(s_ref, LV_ALIGN_CENTER, 0, 200);

    s_prompt = lv_label_create(scr);
    lv_obj_set_style_text_font(s_prompt, &font_cinzel_30, 0);
    lv_obj_set_style_text_color(s_prompt, lv_color_hex(C_CREAM), 0);
    lv_obj_set_style_text_align(s_prompt, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(s_prompt, 300);
    lv_label_set_long_mode(s_prompt, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s_prompt, "Hold your token to the Liahona");
    lv_obj_center(s_prompt);

    s_skip = lv_label_create(scr);
    lv_obj_set_style_text_font(s_skip, &font_inter_22, 0);
    lv_obj_set_style_text_color(s_skip, lv_color_hex(C_DIM), 0);
    lv_label_set_text(s_skip, "continue without a token");
    lv_obj_align(s_skip, LV_ALIGN_CENTER, 0, 250);
    lv_obj_add_flag(s_skip, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_ext_click_area(s_skip, 24);
    lv_obj_add_event_cb(s_skip, skip_cb, LV_EVENT_CLICKED, NULL);

    s_big = lv_label_create(scr);
    lv_obj_set_style_text_font(s_big, &font_cinzel_56, 0);
    lv_obj_set_style_text_color(s_big, lv_color_hex(C_GLOW), 0);
    lv_obj_set_style_text_align(s_big, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_width(s_big, 560);
    lv_label_set_long_mode(s_big, LV_LABEL_LONG_WRAP);
    lv_label_set_text(s_big, "");
    lv_obj_center(s_big);

    hide_all();
    s_timer = lv_timer_create(tick_cb, 33, NULL);
    lv_timer_pause(s_timer);
}
