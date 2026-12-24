/*
 * Band LEDs (WS2812 / NeoPixel) on GPIO47 via the 74AHCT125 level shifter.
 * Mode 0: warm gold "breathing" glow. Mode 1: red/green/blue test cycle. 2: off.
 * Mode 3: gold pulse (new stage). Mode 4: slow red glow (the Liahona has gone dark).
 */
#include <math.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led_strip.h"
#include "board_pins.h"
#include "liahona.h"

static const char *TAG = "leds";
static led_strip_handle_t s_strip;
static volatile int s_mode = 1;   /* start with the test cycle */
static volatile uint32_t s_epoch; /* bumps on every mode change, so timed effects start from the beginning */

void leds_set_mode(int mode) { s_mode = mode; s_epoch++; }

static uint8_t scale(int v) { return (uint8_t)(v * LED_MAX_BRIGHTNESS / 255); }

static void fill(int r, int g, int b)
{
    for (int i = 0; i < LED_COUNT; i++) led_strip_set_pixel(s_strip, i, scale(r), scale(g), scale(b));
    led_strip_refresh(s_strip);
}

static void leds_task(void *arg)
{
    int step = 0, t0 = 0;
    uint32_t seen = 0;
    while (1) {
        if (seen != s_epoch) { seen = s_epoch; t0 = step; }
        int k = step - t0;                          /* steps (50 ms) since this mode started */
        switch (s_mode) {
        case 1: {                                   /* test: R, G, B, white, then chase */
            int phase = (step / 10) % 5;
            if (phase < 4) {
                static const uint8_t c[4][3] = { {255,0,0}, {0,255,0}, {0,0,255}, {255,255,255} };
                fill(c[phase][0], c[phase][1], c[phase][2]);
            } else {
                led_strip_clear(s_strip);
                led_strip_set_pixel(s_strip, step % LED_COUNT, scale(255), scale(160), scale(40));
                led_strip_refresh(s_strip);
            }
            break;
        }
        case 3: {                                   /* pulse: three bright gold swells, then glow */
            float v = 0.5f - 0.5f * cosf(k * 0.2f);
            fill((int)(255 * v), (int)(170 * v), (int)(50 * v));
            if (k > 94) s_mode = 0;
            break;
        }
        case 5: {                                   /* wake: light runs around the band (2.5 s), letters stay lit */
            const int run = 50;
            float head = (float)k * LED_COUNT / run;
            for (int i = 0; i < LED_COUNT; i++) {
                float d = head - i;                 /* how long ago the light passed this LED */
                float v = d < 0 ? 0 : d < 3 ? 1.0f - d * 0.12f : 0.55f;
                led_strip_set_pixel(s_strip, i, scale((int)(255 * v)), scale((int)(175 * v)), scale((int)(60 * v)));
            }
            led_strip_refresh(s_strip);
            if (k > run + 20) s_mode = 0;
            break;
        }
        case 6: {                                   /* burst: bright warm white, fading back to gold */
            float v = k < 2 ? 1.0f : expf(-(k - 2) * 0.12f);
            int r = 255, g = (int)(150 + 90 * v), b = (int)(30 + 160 * v);
            float lvl = 0.45f + 0.55f * v;
            fill((int)(r * lvl), (int)(g * lvl), (int)(b * lvl));
            if (k > 40) s_mode = 0;
            break;
        }
        case 4: {                                   /* dark: slow, deep red breathing */
            float k = 0.25f + 0.75f * (0.5f + 0.5f * sinf(step * 0.04f));
            fill((int)(255 * k), 0, 0);
            break;
        }
        case 0: {                                   /* idle: gold breathing */
            float k = 0.35f + 0.65f * (0.5f + 0.5f * sinf(step * 0.06f));
            fill((int)(255 * k), (int)(150 * k), (int)(30 * k));
            break;
        }
        default:
            led_strip_clear(s_strip);
            break;
        }
        step++;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

void leds_start(void)
{
    led_strip_config_t cfg = {
        .strip_gpio_num = LED_PIN_DATA,
        .max_leds = LED_COUNT,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
    };
    led_strip_rmt_config_t rmt = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,
    };
    if (led_strip_new_rmt_device(&cfg, &rmt, &s_strip) != ESP_OK) {
        ESP_LOGE(TAG, "LED strip init failed");
        g_state.leds = TEST_FAIL;
        return;
    }
    led_strip_clear(s_strip);
    /* The chip can't see the LEDs: PASS here only means the driver is running.
     * Confirm by eye that the colours cycle. */
    g_state.leds = TEST_PASS;
    xTaskCreate(leds_task, "leds", 3072, NULL, 2, NULL);
}
