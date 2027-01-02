/*
 * Speaker: the self-test chime, and journey audio from the SD card.
 *
 * One task owns the ES8311 codec and plays one request at a time. A new play
 * (or audio_stop) cuts off whatever is playing. Files: WAV (16-bit PCM) or MP3,
 * any sample rate, mono or stereo (mixed down to mono for the single speaker).
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "bsp/esp-bsp.h"
#include "esp_codec_dev.h"
#include "nvs.h"
#include "minimp3.h"
#include "board_pins.h"
#include "liahona.h"

static const char *TAG = "audio";
static esp_codec_dev_handle_t s_spk;
static QueueHandle_t s_q;
static volatile bool s_stop;
static volatile bool s_playing;
static int s_rate;                     /* codec's current sample rate, 0 = closed */

#define BEEP_RATE 22050
#define FADE_SAMPLES 256               /* short fades so starts and stops don't click */

typedef struct {
    int  kind;                         /* 0 chime, 1 file, 2 tap tick */
    char path[160];
    int  start_ms, dur_ms;
} audio_req_t;

/* Volume (0-100): set on the self-test page, kept in NVS ("audio"/"vol"). */
static int s_vol = -1;

int audio_get_volume(void)
{
    if (s_vol < 0) {
        s_vol = AUDIO_VOLUME;
        nvs_handle_t h;
        uint8_t v;
        if (nvs_open("audio", NVS_READONLY, &h) == ESP_OK) {
            if (nvs_get_u8(h, "vol", &v) == ESP_OK && v <= 100) s_vol = v;
            nvs_close(h);
        }
    }
    return s_vol;
}

void audio_set_volume(int v)
{
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    s_vol = v;
    if (s_spk && s_rate) esp_codec_dev_set_out_vol(s_spk, v);
    nvs_handle_t h;
    if (nvs_open("audio", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "vol", (uint8_t)v);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "volume %d", v);
}

static void set_rate(int rate)
{
    if (rate == s_rate) return;
    ESP_LOGI(TAG, "speaker rate %d -> %d Hz", s_rate, rate);
    if (s_rate) esp_codec_dev_close(s_spk);
    esp_codec_dev_sample_info_t fs = { .sample_rate = rate, .channel = 1, .bits_per_sample = 16 };
    esp_codec_dev_open(s_spk, &fs);
    esp_codec_dev_set_out_vol(s_spk, audio_get_volume());
    s_rate = rate;
}

/* ---------------------------------------------------------------- chime */
static void play_tone(float hz, int ms)
{
    static int16_t buf[512];
    int total = BEEP_RATE * ms / 1000, done = 0;
    while (done < total) {
        int n = total - done; if (n > 512) n = 512;
        for (int i = 0; i < n; i++) {
            int k = done + i;
            float env = 1.0f;
            if (k < 400) env = k / 400.0f;                       /* fade in  */
            if (total - k < 1500) env = (total - k) / 1500.0f;   /* fade out */
            buf[i] = (int16_t)(sinf(2.0f * (float)M_PI * hz * k / BEEP_RATE) * 24000 * env);
        }
        esp_codec_dev_write(s_spk, buf, n * sizeof(int16_t));
        done += n;
    }
}

/* ---------------------------------------------------------------- intro bells */
/* Soft bell notes, synthesised (no files needed): each note is a few partials with an
 * exponential decay, started at its own time. Stops early if something else plays. */
typedef struct { float hz; int at_ms; float amp; float decay_s; } bell_t;

static void play_bells(const bell_t *b, int n, int total_ms)
{
    /* Cheap enough to run far faster than real time: a 1024-point sine table driven by
     * 32-bit phase counters (the 2nd and 3rd partials are the same counter x2 and x3, which
     * wraps for free), and envelopes that shrink by a constant factor each sample.
     * (Calling sinf on ever-growing angles was too slow and starved the other core.) */
    #define BELL_MAX 12
    static float tbl[1024];
    static bool tbl_ok;
    if (!tbl_ok) { for (int i = 0; i < 1024; i++) tbl[i] = sinf(2.0f * (float)M_PI * i / 1024); tbl_ok = true; }
    if (n > BELL_MAX) n = BELL_MAX;
    uint32_t ph[BELL_MAX] = {0}, inc[BELL_MAX];
    float env[BELL_MAX], fall[BELL_MAX];
    int k0[BELL_MAX];
    for (int j = 0; j < n; j++) {
        inc[j]  = (uint32_t)(b[j].hz / BEEP_RATE * 4294967296.0);
        fall[j] = expf(-1.0f / (b[j].decay_s * BEEP_RATE));
        env[j]  = b[j].amp;
        k0[j]   = b[j].at_ms * BEEP_RATE / 1000;
    }
    const int attack = BEEP_RATE / 250;                              /* 4 ms, no click */
    static int16_t buf[512];
    int total = BEEP_RATE * total_ms / 1000, done = 0;
    while (done < total && !s_stop) {
        int cnt = total - done; if (cnt > 512) cnt = 512;
        for (int i = 0; i < cnt; i++) {
            int k = done + i;
            float v = 0;
            for (int j = 0; j < n; j++) {
                int t = k - k0[j];
                if (t < 0 || env[j] < 0.0005f) continue;
                uint32_t p = ph[j];
                float s3 = tbl[p >> 22] + 0.35f * tbl[(p * 2u) >> 22] + 0.12f * tbl[(p * 3u) >> 22];
                v += env[j] * (t < attack ? (float)t / attack : 1.0f) * s3;
                ph[j] = p + inc[j];
                env[j] *= fall[j];
            }
            if (total - k < 2000) v *= (total - k) / 2000.0f;         /* fade the tail */
            float o = v * 9000.0f;
            buf[i] = (int16_t)(o > 30000 ? 30000 : o < -30000 ? -30000 : o);
        }
        esp_codec_dev_write(s_spk, buf, cnt * sizeof(int16_t));
        done += cnt;
    }
}

static void intro_sound(int which)
{
    if (which == 0) {                  /* awakening: a low swell, then a rising D-major arpeggio */
        static const bell_t b[] = {
            { 146.83f, 0, 0.55f, 1.6f }, { 220.00f, 0, 0.30f, 1.6f },
            { 293.66f, 400, 0.55f, 1.3f }, { 440.00f, 650, 0.50f, 1.3f }, { 587.33f, 900, 0.50f, 1.2f },
            { 739.99f, 1150, 0.45f, 1.2f }, { 880.00f, 1400, 0.45f, 1.4f }, { 1174.66f, 1700, 0.35f, 1.8f },
        };
        play_bells(b, sizeof b / sizeof b[0], 4200);
    } else if (which == 1) {           /* reveal: one bright, full chord */
        static const bell_t b[] = {
            { 293.66f, 0, 0.45f, 2.0f }, { 587.33f, 0, 0.45f, 2.0f }, { 739.99f, 30, 0.40f, 2.0f },
            { 880.00f, 60, 0.40f, 2.0f }, { 1174.66f, 90, 0.30f, 2.2f },
        };
        play_bells(b, sizeof b / sizeof b[0], 3500);
    } else {                           /* welcome: a quick sparkle upward */
        static const bell_t b[] = {
            { 880.00f, 0, 0.45f, 0.9f }, { 1108.73f, 80, 0.42f, 0.9f }, { 1318.51f, 160, 0.40f, 0.9f },
            { 1760.00f, 240, 0.38f, 1.2f }, { 440.00f, 240, 0.35f, 1.5f },
        };
        play_bells(b, sizeof b / sizeof b[0], 2600);
    }
}

/* ---------------------------------------------------------------- output with fades */
typedef struct { long played, total; } outpos_t;

/* The sound clock, for the video player to follow: how far into the current file the
 * speaker has got. Samples handed to the codec sit in its DMA buffer for a while before
 * they're heard, so subtract that, and run on the timer between writes. */
#define AUDIO_LATENCY_MS 60
static volatile bool    s_clk_on;        /* a file is playing and the clock is running */
static volatile int64_t s_clk_written;   /* samples handed to the codec so far */
static volatile int64_t s_clk_us;        /* when the last write returned */
int audio_clock_ms(void)
{
    if (!s_clk_on || !s_rate || !s_clk_written) return AUDIO_CLOCK_NONE;
    int64_t written_ms = s_clk_written * 1000 / s_rate, t = s_clk_us;
    int64_t ms = written_ms - AUDIO_LATENCY_MS + (esp_timer_get_time() - t) / 1000;
    if (ms > written_ms) ms = written_ms;
    return (int)ms;                          /* negative: started, not heard yet */
}
static float s_env;                    /* peak follower for levelling (reset per file) */

/* Write mono samples, fading in at the start and out at the end of the window. */
static void out_mono(int16_t *s, int n, outpos_t *o)
{
    for (int i = 0; i < n; i++) {
        long k = o->played + i;
        long left = o->total - k;
        float g = 1.0f;
        if (k < FADE_SAMPLES) g = (float)k / FADE_SAMPLES;
        if (left < FADE_SAMPLES) g = (float)left / FADE_SAMPLES;
        /* levelling: songs are mastered far below a full-scale tone, and the
         * ball's small speaker needs every bit. Follow the peaks (instant
         * attack, ~0.5 s release) and boost so they reach AUDIO_TARGET_PEAK. */
        float x = s[i] * g, a = fabsf(x);
        if (a > s_env) s_env = a; else s_env *= 0.99995f;
        float boost = AUDIO_TARGET_PEAK / (s_env > 1500.0f ? s_env : 1500.0f);
        if (boost > AUDIO_MAX_BOOST) boost = AUDIO_MAX_BOOST;
        if (boost < 1.0f) boost = 1.0f;
        float v = x * boost;
        if (v > 30000.0f) v = 30000.0f + (v - 30000.0f) * 0.35f;           /* soft knee */
        else if (v < -30000.0f) v = -30000.0f + (v + 30000.0f) * 0.35f;
        s[i] = (int16_t)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : v);
    }
    esp_codec_dev_write(s_spk, s, n * sizeof(int16_t));
    o->played += n;
    s_clk_us = esp_timer_get_time();
    s_clk_written = o->played;
}

static void silence_tail(void)
{
    static int16_t z[256];
    esp_codec_dev_write(s_spk, z, sizeof(z));
}

/* ---------------------------------------------------------------- WAV */
static uint32_t rd32(const uint8_t *b) { return b[0] | (b[1] << 8) | (b[2] << 16) | ((uint32_t)b[3] << 24); }
static uint16_t rd16(const uint8_t *b) { return b[0] | (b[1] << 8); }

static void play_wav(FILE *f, int start_ms, int dur_ms)
{
    uint8_t h[12];
    if (fread(h, 1, 12, f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) { ESP_LOGW(TAG, "not a WAV file"); return; }
    int ch = 0, rate = 0, bits = 0, fmt = 0;
    uint32_t data_len = 0;
    for (;;) {
        uint8_t c[8];
        if (fread(c, 1, 8, f) != 8) return;
        uint32_t len = rd32(c + 4);
        if (!memcmp(c, "fmt ", 4)) {
            uint8_t b[16];
            if (len < 16 || fread(b, 1, 16, f) != 16) return;
            fmt = rd16(b); ch = rd16(b + 2); rate = rd32(b + 4); bits = rd16(b + 14);
            if (len > 16) fseek(f, len - 16, SEEK_CUR);
        } else if (!memcmp(c, "data", 4)) {
            data_len = len;
            break;
        } else {
            fseek(f, len + (len & 1), SEEK_CUR);
        }
    }
    if (fmt != 1 || bits != 16 || ch < 1 || ch > 2 || rate < 8000) {
        ESP_LOGW(TAG, "WAV must be 16-bit PCM (got format %d, %d-bit, %d ch)", fmt, bits, ch);
        return;
    }
    set_rate(rate);
    long frames = data_len / (2 * ch);
    /* 64-bit: a 2.5 min clip is 149590 ms x 22050 Hz = 3.3e9, past a 32-bit long */
    long first = (long)((int64_t)start_ms * rate / 1000);
    if (first >= frames) return;
    long want = dur_ms > 0 ? (long)((int64_t)dur_ms * rate / 1000) : frames - first;
    if (first + want > frames) want = frames - first;
    fseek(f, first * 2 * ch, SEEK_CUR);

    static int16_t in[1024 * 2], mono[1024];
    outpos_t o = { 0, want };
    int peak_in = 0;
    int64_t t0 = esp_timer_get_time();
    while (o.played < want && !s_stop) {
        long n = want - o.played; if (n > 1024) n = 1024;
        size_t got = fread(in, 2 * ch, n, f);
        if (!got) break;
        for (size_t i = 0; i < got; i++) {
            mono[i] = ch == 2 ? (int16_t)(((int)in[2 * i] + in[2 * i + 1]) / 2) : in[i];
            int a = mono[i] < 0 ? -mono[i] : mono[i];
            if (a > peak_in) peak_in = a;
        }
        out_mono(mono, got, &o);
    }
    ESP_LOGI(TAG, "wav: %d Hz %d ch, %ld of %ld samples played in %lld ms, loudest sample %d%s",
             rate, ch, o.played, want, (esp_timer_get_time() - t0) / 1000, peak_in, s_stop ? ", STOPPED early" : "");
}

/* ---------------------------------------------------------------- MP3 */
static void play_mp3(FILE *f, int start_ms, int dur_ms)
{
    static mp3dec_t dec;
    static uint8_t buf[16 * 1024];
    static int16_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME], mono[MINIMP3_MAX_SAMPLES_PER_FRAME / 2 + 8];
    mp3dec_init(&dec);

    /* skip an ID3v2 tag (album art can be large) */
    uint8_t id3[10];
    if (fread(id3, 1, 10, f) == 10 && !memcmp(id3, "ID3", 3)) {
        long sz = ((id3[6] & 0x7F) << 21) | ((id3[7] & 0x7F) << 14) | ((id3[8] & 0x7F) << 7) | (id3[9] & 0x7F);
        fseek(f, 10 + sz, SEEK_SET);
    } else {
        fseek(f, 0, SEEK_SET);
    }

    size_t have = 0, pos = 0;
    long skip = -1, want = -1;            /* in samples, set once the rate is known */
    long frames = 0, empty = 0, resync = 0, bytes = ftell(f);
    int hz = 0, chans = 0;
    outpos_t o = { 0, 0 };
    bool eof = false;
    while (!s_stop) {
        if (!eof && have - pos < 4096) {   /* refill */
            memmove(buf, buf + pos, have - pos);
            have -= pos; pos = 0;
            size_t got = fread(buf + have, 1, sizeof(buf) - have, f);
            if (!got) eof = true;
            bytes += got;
            have += got;
        }
        if (pos >= have) break;
        mp3dec_frame_info_t info;
        int n = mp3dec_decode_frame(&dec, buf + pos, have - pos, pcm, &info);
        if (info.frame_bytes == 0) { resync++; if (eof) break; pos = have; continue; }
        pos += info.frame_bytes;
        if (n <= 0) { empty++; continue; }
        frames++; hz = info.hz; chans = info.channels;
        if (skip < 0) {
            set_rate(info.hz);
            skip = (long)((int64_t)start_ms * info.hz / 1000);
            want = dur_ms > 0 ? (long)((int64_t)dur_ms * info.hz / 1000) : 0x7FFFFFFF;
            o.total = want;
        }
        int off = 0;
        if (skip > 0) { off = skip >= n ? n : (int)skip; skip -= off; }
        int m = 0;
        for (int i = off; i < n && o.played + m < want; i++)
            mono[m++] = info.channels == 2 ? (int16_t)(((int)pcm[2 * i] + pcm[2 * i + 1]) / 2) : pcm[i];
        if (m) out_mono(mono, m, &o);
        if (o.played >= want) break;
    }
    ESP_LOGI(TAG, "mp3: %ld frames decoded (%d Hz, %d ch), %ld empty, %ld resyncs, %ld bytes read, %ld samples played%s",
             frames, hz, chans, empty, resync, bytes, o.played, s_stop ? ", STOPPED early" : "");
}

/* ---------------------------------------------------------------- task */
static void play_file(const audio_req_t *r)
{
    s_env = 8000.0f;
    FILE *f = fopen(r->path, "rb");
    if (!f) { ESP_LOGW(TAG, "can't open %s (is it on the SD card? only MP3 and WAV are sent to the ball)", r->path); return; }
    ESP_LOGI(TAG, "playing %s from %d ms for %d ms", r->path, r->start_ms, r->dur_ms);
    s_clk_written = 0;
    s_clk_on = true;
    const char *dot = strrchr(r->path, '.');
    if (dot && (!strcasecmp(dot, ".wav"))) play_wav(f, r->start_ms, r->dur_ms);
    else play_mp3(f, r->start_ms, r->dur_ms);
    fclose(f);
    s_clk_on = false;
    silence_tail();
}

static void audio_task(void *arg)
{
    audio_req_t r;
    while (1) {
        if (xQueueReceive(s_q, &r, portMAX_DELAY) != pdTRUE) continue;
        s_stop = false;
        s_playing = true;
        if (r.kind == 0) {
            set_rate(BEEP_RATE);
            play_tone(784.0f, 180);   /* G5 */
            play_tone(1175.0f, 320);  /* D6 */
            STATE_LOCK(); g_state.audio = TEST_PASS; STATE_UNLOCK();
        } else if (r.kind == 2) {
            set_rate(BEEP_RATE);
            play_tone(1319.0f, 90);   /* E6: "got it" */
        } else if (r.kind == 3) {
            set_rate(BEEP_RATE);
            intro_sound(r.start_ms);
        } else {
            play_file(&r);
        }
        s_playing = false;
    }
}

void audio_test_init(void)
{
    s_spk = bsp_audio_codec_speaker_init();
    if (!s_spk) {
        ESP_LOGE(TAG, "Speaker codec init failed");
        g_state.audio = TEST_FAIL;
        return;
    }
    set_rate(BEEP_RATE);
    s_q = xQueueCreate(2, sizeof(audio_req_t));
    /* MP3 decoding needs a big stack: minimp3's decode_frame keeps ~16 KB of
     * scratch on it. 8 KB overflowed (crash) the first time a journey played MP3. */
    if (xTaskCreate(audio_task, "audio", 28 * 1024, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the audio task");
        g_state.audio = TEST_FAIL;
    }
}

void audio_test_beep(void)
{
    audio_req_t r = { .kind = 0 };
    if (s_q) { s_stop = true; xQueueSend(s_q, &r, 0); }
}

void audio_play(const char *file, int start_ms, int dur_ms)
{
    if (!s_q || !file) return;
    audio_req_t r = { .kind = 1, .start_ms = start_ms, .dur_ms = dur_ms };
    if (file[0] == '/') snprintf(r.path, sizeof(r.path), "%s", file);
    else snprintf(r.path, sizeof(r.path), "%s/%s", CONTENT_MEDIA_DIR, file);
    s_stop = true;                     /* cut off anything playing */
    xQueueReset(s_q);
    xQueueSend(s_q, &r, 0);
}

/* A short tick when a medallion or tag is read, unless something is playing. */
void audio_tap_sound(void)
{
    audio_req_t r = { .kind = 2 };
    if (s_q && !s_playing && uxQueueMessagesWaiting(s_q) == 0) xQueueSend(s_q, &r, 0);
}

void audio_intro_sound(int which)
{
    audio_req_t r = { .kind = 3, .start_ms = which };
    if (!s_q) return;
    s_stop = true;                     /* cut off anything playing */
    xQueueReset(s_q);
    xQueueSend(s_q, &r, 0);
}

void audio_stop(void) { s_stop = true; if (s_q) xQueueReset(s_q); }
bool audio_busy(void) { return s_playing; }
