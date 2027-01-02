/*
 * Shared state between the hardware tasks and the screen.
 * Hardware tasks write into g_state while holding the lock; the UI reads it.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "driver/i2c_master.h"

typedef enum { TEST_PENDING = 0, TEST_PASS, TEST_FAIL, TEST_NA } test_result_t;

typedef struct {
    /* I2C scan */
    uint8_t  i2c_addrs[16];
    int      i2c_count;

    /* Compass (LIS3MDL) */
    test_result_t mag;
    float    mag_x, mag_y, mag_z;      /* gauss */
    float    heading_deg;              /* 0 = magnetic north, after calibration */
    bool     mag_cal_valid;            /* a saved calibration is in use */

    /* GPS (PA1010D) */
    test_result_t gps;
    bool     gps_fix;
    int      gps_sats;                 /* used in the fix */
    int      gps_in_view;              /* visible in the sky */
    int      gps_heard;                /* with a signal, last 5 s */
    int      gps_best_snr;             /* strongest signal, last 5 s (dB-Hz) */
    bool     quiet_mode;               /* screen off for the GPS noise test */
    double   gps_lat, gps_lon;
    char     gps_time[12];             /* hh:mm:ss UTC */

    /* Station the gold spindle points to (bench: "Mark" on the self-test page) */
    bool     target_set;
    double   target_lat, target_lon;
    uint32_t gps_bytes;                /* NMEA bytes seen (proves it talks) */

    /* NFC (PN532) */
    test_result_t nfc;
    uint32_t nfc_fw;                   /* IC/ver/rev */
    char     nfc_uid[24];              /* last tag UID as hex, "" if none */
    bool     nfc_tag_present;
    uint32_t nfc_tap_seq;              /* bumps each time a tag arrives (not settings medallions) */
    uint32_t settings_tap_seq;         /* bumps when a settings medallion is tapped */
    char     nfc_tap_uid[24];          /* that tag, uppercase hex, no separators */

    /* LoRa (SX1262) */
    test_result_t lora;                /* PASS = chip found on SPI */
    uint8_t  lora_sync[2];
    uint8_t  lora_status;
    bool     lora_ready;               /* fully set up and listening */
    bool     lora_tx_enabled;
    bool     lora_tcxo;
    int      lora_err;                 /* last driver error, 0 = none */
    uint8_t  ball_id;
    uint32_t lora_rx_count, lora_tx_count;
    int16_t  lora_last_rssi;           /* dBm of the last packet heard */
    float    lora_last_snr;
    /* from the leader (via the base station) */
    char     leader_msg[49];           /* last message text */
    uint32_t leader_msg_count;         /* bumps on each new message */
    uint8_t  leader_cmd;               /* last lp_cmd_t, 0 = none */
    uint8_t  leader_cmd_arg;
    uint32_t leader_cmd_count;
    uint8_t  stage;                    /* journey step (set by the journey engine) */
    bool     journey_active;           /* a journey is loaded and running */

    /* Wi-Fi update (update.c) */
    uint8_t  update_state;             /* lp_upd_state_t, 0 = never run */
    char     update_text[64];
    int8_t   update_pct;               /* 0-100 for the progress ring, -1 = busy, no amount known */
    bool     dimmed;                   /* leader "dim" command */

    /* Lid switch */
    bool     lid_closed;
    int      lid_changes;              /* counts open/close events */

    /* LEDs */
    test_result_t leds;                /* PASS once initialised; verify by eye */

    /* Battery */
    test_result_t batt;
    float    batt_v;
    uint8_t  batt_pct;                 /* estimated from the voltage (inputs.c) */

    /* SD card */
    test_result_t sd;
    uint64_t sd_total_mb, sd_free_mb;
    bool     manifest_found;

    /* Touch (set by UI on first touch) */
    test_result_t touch;

    /* Speaker */
    test_result_t audio;

    /* Intro ("awakening") sequence: while it runs the journey ignores taps
     * and doesn't take over the screen (ui_intro.c) */
    bool     intro_active;

    /* Firmware */
    char     fw_version[32];
    char     ota_partition[16];
} liahona_state_t;

extern liahona_state_t g_state;
extern SemaphoreHandle_t g_state_lock;

#define STATE_LOCK()   xSemaphoreTake(g_state_lock, portMAX_DELAY)
#define STATE_UNLOCK() xSemaphoreGive(g_state_lock)

/* ---- module entry points ---- */
void ui_start(void);
void ui_compass_tick(const liahona_state_t *s);   /* ui_compass.c */

void sensors_start(i2c_master_bus_handle_t bus);   /* I2C scan + compass task */

/* Compass calibration (sensors.c), saved in NVS namespace "compass". */
#define MAG_CAL_VERSION 1
typedef struct {
    uint8_t version;
    uint8_t valid;                     /* offsets/scales below are measured */
    uint8_t mirror;                    /* heading runs the wrong way: flip it */
    uint8_t _pad;
    float   off[2];                    /* hard-iron centre, gauss (x, y) */
    float   scale[2];                  /* soft-iron stretch (x, y) */
    float   north_deg;                 /* added last: lines the ball's front up with north */
} mag_cal_t;
void  mag_cal_get(mag_cal_t *out);
bool  mag_cal_set(const mag_cal_t *c);             /* applies now and saves; false if NVS failed */
float mag_heading(float gx, float gy, const mag_cal_t *c);
void  ui_cal_build(void);                          /* ui_cal.c */
void  ui_cal_show(void);
void gps_start(i2c_master_bus_handle_t bus);
void nfc_start(i2c_master_bus_handle_t bus);
void lora_start(void);
void lora_send_status_now(void);                  /* queue a status report (if TX enabled) */
void lora_send_checkin(const uint8_t *uid, int uid_len, uint8_t station);
void lora_send_update(uint8_t state, uint8_t detail, uint8_t done, uint8_t total, const char *version);
void leds_start(void);
void leds_set_mode(int mode);                     /* 0 idle glow, 1 test cycle, 2 off, 3 pulse (then glow),
                                                     4 red (dark), 5 wake sweep around the band (then glow),
                                                     6 bright burst (then glow) */
void inputs_start(void);                          /* lid switch + battery */
void storage_start(void);
void audio_test_init(void);
void audio_test_beep(void);                       /* plays a short tone (non-blocking) */
void audio_play(const char *file, int start_ms, int dur_ms);   /* media file name or full path */
void audio_stop(void);
bool audio_busy(void);
#define AUDIO_CLOCK_NONE (-100000)
int  audio_clock_ms(void);        /* ms into the playing file, as heard; AUDIO_CLOCK_NONE if none */
void audio_tap_sound(void);
void audio_intro_sound(int which);                /* 0 awakening, 1 reveal chord, 2 welcome sparkle */
int  audio_get_volume(void);                      /* 0-100 */
void audio_set_volume(int v);                     /* applies now and saves */                       /* short tick, skipped while audio plays */

void journey_start(void);                         /* journey_port.c: loads from SD, runs the engine */
void ui_journey_build(void);                      /* ui_journey.c */
void ui_journey_tick(void);
void ui_journey_show(void);
bool ui_journey_is_active_screen(void);
void ui_show_test(void);                          /* ui.c */
void ui_show_update(void);                        /* ui.c: update-only start's progress screen */

/* Intro ("awakening") sequence, ui_intro.c. Settings in liahona/intro.txt on the SD card. */
void ui_intro_build(void);
void intro_boot(void);                            /* after the SD card is up: play now if intro.txt says "boot" */
/* access.c: how the settings (self-test) screen opens (from roster.json "access") */
void access_load(void);
bool access_hold_ok(void);                       /* holding the screen 3 s opens it */
bool access_is_settings_card(const char *uid);   /* a settings medallion */

bool intro_at_start(void);                       /* intro.txt says play it at the start (step 1) */
void intro_play_locked(void);                    /* intro_play from another task (takes the display lock) */
bool journey_at_step1_start(void);               /* journey_port.c: at step 1, nothing done yet (or no journey) */
void intro_play(void);                            /* play it now (self-test button); LVGL task */
void intro_tap(void);                             /* screen tapped during the intro: next scene */
void intro_abort(void);                           /* stop it (e.g. the self-test was opened) */
bool intro_running(void);
void intro_lid_check(void);                       /* called ~5x a second: "lid" mode starts on the first opening */
bool journey_ui_name_for_tag(const char *uid, char *out, size_t cap);   /* roster name, journey_port.c */
void ui_compass_intro(bool on);                   /* ui_compass.c: hand the compass to the intro */
void ui_compass_intro_set(float reveal, bool gold_free, float gold_bearing, const char *caption);
void ui_compass_intro_fade(float a);   /* 0..1: fade the whole dial (the intro's way out) */
const void *ui_compass_bg(void);       /* the dial's background picture, shared with the intro */
float ui_compass_heading(void);                   /* smoothed true heading, degrees */
void ui_show_compass(void);
void ui_boot_done(void);
void ui_show_compass_plain(void);  /* no load animation (call with the LVGL lock held) */          /* after intro_boot(): leave the black boot screen for the compass */
bool ui_compass_is_active(void);
