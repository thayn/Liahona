/* Who can open the settings (self-test) screen, and how.
 *
 * The Manager sends this inside liahona/roster.json:
 *     "access": { "hold": true, "cards": ["04A1B2C3D4E580", ...] }
 *   hold   holding the screen still for 3 s opens settings (default on)
 *   cards  settings medallions: tapping one opens settings, whatever is on screen
 * With no roster, or no "access", the hold works and there are no medallions. If the hold
 * is off but no medallion is listed, the hold stays on, so no one is ever locked out. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "cJSON.h"
#include "liahona.h"
#include "board_pins.h"

static const char *TAG = "access";

#define MAX_CARDS 16
static bool s_hold = true;
static char s_cards[MAX_CARDS][24];
static int  s_ncards;

void access_load(void)
{
    s_hold = true;
    s_ncards = 0;
    FILE *f = fopen(CONTENT_ROSTER, "rb");
    if (!f) { ESP_LOGI(TAG, "no roster: hold opens settings"); return; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *txt = (n > 0 && n < 512 * 1024) ? malloc(n + 1) : NULL;
    if (txt && fread(txt, 1, n, f) == (size_t)n) txt[n] = 0; else { free(txt); txt = NULL; }
    fclose(f);
    if (!txt) return;
    cJSON *root = cJSON_Parse(txt);
    free(txt);
    const cJSON *a = root ? cJSON_GetObjectItem(root, "access") : NULL;
    if (a) {
        const cJSON *h = cJSON_GetObjectItem(a, "hold");
        const cJSON *c = cJSON_GetObjectItem(a, "cards");
        const cJSON *it;
        cJSON_ArrayForEach(it, c) {
            if (cJSON_IsString(it) && s_ncards < MAX_CARDS) strlcpy(s_cards[s_ncards++], it->valuestring, sizeof s_cards[0]);
        }
        s_hold = !cJSON_IsFalse(h) || s_ncards == 0;
    }
    cJSON_Delete(root);
    ESP_LOGI(TAG, "settings open by: %s%s%d medallion(s)", s_hold ? "hold, " : "", "", s_ncards);
}

bool access_hold_ok(void) { return s_hold; }

bool access_is_settings_card(const char *uid)
{
    if (!uid || !uid[0]) return false;
    for (int i = 0; i < s_ncards; i++) if (!strcasecmp(uid, s_cards[i])) return true;
    return false;
}
