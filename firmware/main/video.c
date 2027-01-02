/*
 * Video clips on the ball.
 *
 * The Manager turns an uploaded video into two files next to it in the media folder:
 *   <name>.lmv      frames as JPEG (about 12 per second, up to 560 px), with an index
 *   <name>.lmv.wav  the soundtrack, 22050 Hz mono
 * A clip field "Lehi's dream.mp4" therefore plays "Lehi's dream.lmv" + its .wav.
 *
 * .lmv layout (little-endian):
 *   0  "LMV1"   4  u16 width   6  u16 height   8  u16 fps   10 u16 0
 *   12 u32 frames   16 u32 duration_ms   20 u32 index offset   24..31 0
 *   index: frames x (u32 offset, u32 size), then the JPEG data.
 *
 * Playback covers the screen (LVGL top layer), decodes each frame with the P4's
 * hardware JPEG engine into one of two buffers, and keeps time with the clock the
 * sound started on: late frames are dropped rather than slowing the clip down.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/jpeg_decode.h"
#include "bsp/esp-bsp.h"
#include "board_pins.h"
#include "liahona.h"
#include "ball_jpeg.h"
#include "video.h"

static const char *TAG = "video";

typedef struct __attribute__((packed)) {
    char     magic[4];
    uint16_t w, h, fps, rsv;
    uint32_t frames, duration_ms, index_off, rsv2[2];
} lmv_hdr_t;

static volatile bool s_stop;
static volatile bool s_busy;
static char s_base[160], s_pending[160];

bool video_busy(void) { return s_busy; }

void video_stop(void) { s_pending[0] = 0; s_stop = true; }   /* never blocks: callers hold locks */

static void play_one(void);

static void intro_skip_cb(lv_event_t *e) { if (g_state.intro_active) video_stop(); }
/* Holding the screen (3 s, as everywhere else) stops the clip and opens the self-test. */
static void hold_cb(lv_event_t *e) { video_stop(); ui_show_test(); }

static void video_task(void *arg)
{
    for (;;) {
        play_one();
        if (!s_pending[0]) break;
        strlcpy(s_base, s_pending, sizeof(s_base));    /* asked for another while this one played */
        s_pending[0] = 0;
        s_stop = false;
    }
    s_busy = false;
    vTaskDelete(NULL);
}

static void play_one(void)
{
    char path[200], wav[200];
    snprintf(path, sizeof(path), "%s/%s.lmv", CONTENT_MEDIA_DIR, s_base);
    snprintf(wav, sizeof(wav), "%s.lmv.wav", s_base);
    FILE *f = fopen(path, "rb");
    lmv_hdr_t hd;
    uint32_t *idx = NULL;
    uint8_t *in = NULL, *buf[2] = { NULL, NULL };
    lv_obj_t *ov = NULL, *img = NULL;
    static lv_image_dsc_t dsc[2];

    if (!f) { ESP_LOGW(TAG, "can't open %s (upload the clip again: the Manager makes the .lmv)", path); goto done; }
    if (fread(&hd, 1, sizeof(hd), f) != sizeof(hd) || memcmp(hd.magic, "LMV1", 4) || !hd.frames || !hd.fps ||
        hd.w > SCREEN_PX || hd.h > SCREEN_PX) {
        ESP_LOGW(TAG, "%s isn't a ball video", path);
        goto done;
    }
    idx = heap_caps_malloc(hd.frames * 8, MALLOC_CAP_SPIRAM);
    if (!idx || fseek(f, hd.index_off, SEEK_SET) || fread(idx, 8, hd.frames, f) != hd.frames) goto done;
    uint32_t maxsz = 0;
    for (uint32_t i = 0; i < hd.frames; i++) if (idx[i * 2 + 1] > maxsz) maxsz = idx[i * 2 + 1];

    size_t cap_in = 0, cap_out = 0;
    jpeg_decode_memory_alloc_cfg_t ic = { .buffer_direction = JPEG_DEC_ALLOC_INPUT_BUFFER };
    jpeg_decode_memory_alloc_cfg_t oc = { .buffer_direction = JPEG_DEC_ALLOC_OUTPUT_BUFFER };
    size_t outsz = (size_t)((hd.w + 15) / 16 * 16) * ((hd.h + 15) / 16 * 16) * 2;
    in = jpeg_alloc_decoder_mem(maxsz, &ic, &cap_in);
    buf[0] = jpeg_alloc_decoder_mem(outsz, &oc, &cap_out);
    buf[1] = jpeg_alloc_decoder_mem(outsz, &oc, &cap_out);
    if (!in || !buf[0] || !buf[1]) { ESP_LOGW(TAG, "no memory for a %ux%u clip", hd.w, hd.h); goto done; }
    memset(buf[0], 0, cap_out);
    memset(buf[1], 0, cap_out);

    bsp_display_lock(-1);
    ov = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(ov);
    lv_obj_set_size(ov, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(ov, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(ov, LV_OPA_COVER, 0);
    lv_obj_add_flag(ov, LV_OBJ_FLAG_CLICKABLE);          /* taps don't reach the screen underneath */
    lv_obj_add_event_cb(ov, intro_skip_cb, LV_EVENT_SHORT_CLICKED, NULL);   /* in the intro a tap skips the clip */
    lv_obj_add_event_cb(ov, hold_cb, LV_EVENT_LONG_PRESSED, NULL);         /* hold: stop it, open the self-test */
    img = lv_image_create(ov);
    lv_obj_center(img);
    bsp_display_unlock();

    ESP_LOGI(TAG, "playing %s: %ux%u, %u frames at %u fps", path, hd.w, hd.h, (unsigned)hd.frames, hd.fps);
    /* The picture follows the sound: each frame goes up when the speaker reaches its
     * time. (Starting a timer when the sound was only asked for ran the picture ahead:
     * opening the .wav on the SD card and filling the codec takes a while.) A silent
     * clip, or sound that stops early, runs on the timer instead. */
    audio_play(wav, 0, (int)hd.duration_ms + 500);       /* missing .wav = a silent clip, that's fine */
    int64_t asked = esp_timer_get_time() / 1000;
    bool synced = false;
    while (!s_stop && esp_timer_get_time() / 1000 < asked + 1500) {   /* wait for the sound to be heard */
        int c = audio_clock_ms();
        if (c != AUDIO_CLOCK_NONE && c >= 0) { synced = true; break; }
        if (c == AUDIO_CLOCK_NONE && !audio_busy() && esp_timer_get_time() / 1000 > asked + 400) break;   /* no sound file */
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    int64_t t0 = esp_timer_get_time() / 1000;            /* clip time 0 on the timer (used without sound) */
    if (synced) t0 -= audio_clock_ms();
    if (synced) ESP_LOGI(TAG, "following the sound (%d ms to start)", (int)(esp_timer_get_time() / 1000 - asked));
    else ESP_LOGI(TAG, "no sound: on the timer");
    int k = 0, shown = 0, dropped = 0;
    const int frame_ms = 1000 / hd.fps;
    #define CLIP_NOW() ({ int c_ = synced ? audio_clock_ms() : AUDIO_CLOCK_NONE; \
        int64_t n_ = esp_timer_get_time() / 1000 - t0; \
        if (c_ != AUDIO_CLOCK_NONE) t0 = esp_timer_get_time() / 1000 - c_;  /* keep the timer on the sound */ \
        c_ != AUDIO_CLOCK_NONE ? (int64_t)c_ : n_; })
    for (uint32_t i = 0; i < hd.frames && !s_stop; i++) {
        int64_t due = (int64_t)i * 1000 / hd.fps;        /* ms into the clip */
        int64_t now = CLIP_NOW();
        if (now > due + frame_ms && i + 1 < hd.frames) { dropped++; continue; }
        uint32_t off = idx[i * 2], sz = idx[i * 2 + 1];
        if (fseek(f, off, SEEK_SET) || fread(in, 1, sz, f) != sz) break;
        uint32_t w, h, stride;
        if (!ball_jpeg_decode_into(in, sz, buf[k], cap_out, &w, &h, &stride)) { dropped++; continue; }
        while (!s_stop && (now = CLIP_NOW()) < due) vTaskDelay(pdMS_TO_TICKS(due - now > 20 ? 10 : 1));
        bsp_display_lock(-1);
        lv_image_cache_drop(&dsc[k]);
        dsc[k].header.magic = LV_IMAGE_HEADER_MAGIC;
        dsc[k].header.cf = LV_COLOR_FORMAT_RGB565;
        dsc[k].header.w = w;
        dsc[k].header.h = h;
        dsc[k].header.stride = stride;
        dsc[k].data_size = stride * h;
        dsc[k].data = buf[k];
        lv_image_set_src(img, &dsc[k]);
        lv_obj_center(img);
        bsp_display_unlock();
        k ^= 1;
        shown++;
    }
    /* let the sound finish with the last frame on screen */
    while (!s_stop && audio_busy() && esp_timer_get_time() / 1000 < t0 + (int64_t)hd.duration_ms + 800) vTaskDelay(pdMS_TO_TICKS(20));
    if (s_stop) { ESP_LOGI(TAG, "stopped: cutting the sound"); audio_stop(); }
    ESP_LOGI(TAG, "done: %d shown, %d dropped", shown, dropped);

done:
    if (ov) {
        bsp_display_lock(-1);
        lv_obj_delete(ov);
        lv_image_cache_drop(&dsc[0]);
        lv_image_cache_drop(&dsc[1]);
        bsp_display_unlock();
    }
    if (f) fclose(f);
    free(idx);
    free(in);
    free(buf[0]);
    free(buf[1]);
}

void video_play(const char *clip)
{
    if (!clip || !clip[0]) return;
    /* "<name>.mp4" -> "<name>": the ball's copy is "<name>.lmv" */
    char base[160];
    strlcpy(base, clip, sizeof(base));
    char *dot = strrchr(base, '.');
    if (dot && strchr(dot, '/') == NULL) *dot = 0;
    if (s_busy) {                                  /* the running task picks it up next */
        strlcpy(s_pending, base, sizeof(s_pending));
        s_stop = true;
        return;
    }
    strlcpy(s_base, base, sizeof(s_base));
    s_stop = false;
    s_busy = true;
    if (xTaskCreatePinnedToCore(video_task, "video", 6144, NULL, 4, NULL, 1) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the video task");
        s_busy = false;
    }
}
