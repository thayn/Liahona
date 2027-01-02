/*
 * Wi-Fi updates (v0.5).
 *
 * The leader presses Update on the Field dashboard; the base station sends
 * LP_CMD_UPDATE over LoRa. This task then:
 *   1. joins the Wi-Fi in liahona/wifi.json (via the board's ESP32-C6, ESP-Hosted),
 *   2. fetches the ball package from the Manager (/api/ball/package),
 *   3. downloads every file whose rev changed into liahona/ (temp file, size check,
 *      then rename), remembering revs in liahona/.sync.json,
 *   4. installs new firmware into the spare app slot (esp_https_ota) and restarts,
 *   5. reports each step back over LoRa (LP_UPDATE) and on the self-test page.
 *
 * wifi.json: { "ssid": "...", "password": "...", "manager": "https://...", "key": "..." }
 *   optional "networks": [ {"ssid": "...", "password": "..."}, ... ] tried in order after
 *   the main one, e.g. a phone hotspot as a fallback for the camp Wi-Fi.
 * Made by the Manager: Settings -> Balls over Wi-Fi -> Download wifi.json.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_system.h"
#include "cJSON.h"
#include "liahona.h"
#include "board_pins.h"
#include "journey_port.h"
#include "liahona_proto.h"
#include "update.h"
#include "c6_update.h"
#include "logbuf.h"
#include "esp_heap_caps.h"
#include "nvs.h"

static const char *TAG = "update";

#define DIR_       "/sdcard/liahona"
#define WIFI_FILE  DIR_ "/wifi.json"
#define SYNC_FILE  DIR_ "/.sync.json"
#define WIFI_TIMEOUT_MS   30000
#define HTTP_TIMEOUT_MS   20000

static volatile bool s_busy;
static EventGroupHandle_t s_wifi_ev;
#define EV_UP   BIT0
#define EV_FAIL BIT1

/* ---------------------------------------------------------------- reporting */
static void report(uint8_t state, uint8_t detail, uint8_t done, uint8_t total, const char *text)
{
    const esp_app_desc_t *d = esp_app_get_description();
    lora_send_update(state, detail, done, total, d->version);
    STATE_LOCK();
    strlcpy(g_state.update_text, text, sizeof(g_state.update_text));
    g_state.update_state = state;
    if (state == LP_UPD_WIFI || state == LP_UPD_CHECK) g_state.update_pct = -1;
    else if (state == LP_UPD_DONE || state == LP_UPD_CURRENT) g_state.update_pct = 100;
    STATE_UNLOCK();                                /* failed: the ring stays where it got to */
    ESP_LOGI(TAG, "%s", text);
}

/* The progress ring on the update screen. Screen only: the radio gets report()'s steps. */
static void set_pct(int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    STATE_LOCK(); g_state.update_pct = (int8_t)pct; STATE_UNLOCK();
}

/* File downloads count by bytes when the Manager sent every size (one clip can outweigh
 * everything else), else by files. */
static int64_t s_all_bytes, s_done_bytes;           /* all changed files; those already finished */
static int s_all_files, s_done_files;
static void files_pct(long got, long expect)        /* got: bytes so far of the current file */
{
    if (s_all_bytes > 0) set_pct((int)((s_done_bytes + got) * 100 / s_all_bytes));
    else if (s_all_files > 0) set_pct((int)((s_done_files + (expect > 0 ? (double)got / expect : 0)) * 100 / s_all_files));
}

static void fail(uint8_t err, uint8_t done, uint8_t total)
{
    char t[64];
    snprintf(t, sizeof(t), "Update failed: %s", lp_upd_err_name(err));
    report(LP_UPD_FAILED, err, done, total, t);
}

/* ---------------------------------------------------------------- files */
static char *read_text(const char *path, size_t max)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || (size_t)n > max) { fclose(f); return NULL; }
    char *b = malloc(n + 1);
    if (b) { size_t got = fread(b, 1, n, f); b[got] = 0; }
    fclose(f);
    return b;
}

static bool write_text(const char *path, const char *text)
{
    char tmp[96];
    snprintf(tmp, sizeof(tmp), "%s.part", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    bool ok = fwrite(text, 1, strlen(text), f) == strlen(text);
    ok = (fclose(f) == 0) && ok;
    if (!ok) { unlink(tmp); return false; }
    unlink(path);
    return rename(tmp, path) == 0;
}

/* ---------------------------------------------------------------- Wi-Fi */
/* Seen 2026-12-02 (next to the router): the first request worked, then
 * "Software caused connection abort" and nothing else got through: the Wi-Fi
 * link had dropped and nothing reconnected it. Now drops are logged with the
 * reason, and while an update is running the ball reconnects by itself. */
static volatile bool s_keep_up;
static void on_wifi(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *d = data;
        ESP_LOGW(TAG, "Wi-Fi dropped: reason %d, signal %d dBm%s", d ? d->reason : -1, d ? d->rssi : 0,
                 s_keep_up ? " - reconnecting" : "");
        xEventGroupClearBits(s_wifi_ev, EV_UP);
        xEventGroupSetBits(s_wifi_ev, EV_FAIL);
        if (s_keep_up) esp_wifi_connect();
    }
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupClearBits(s_wifi_ev, EV_FAIL);
        xEventGroupSetBits(s_wifi_ev, EV_UP);
        if (s_keep_up) ESP_LOGI(TAG, "Wi-Fi back");
    }
}

/* Before each request: if the link dropped, give the reconnect a moment. */
static void wifi_wait(void)
{
    if (!s_wifi_ev || (xEventGroupGetBits(s_wifi_ev) & EV_UP)) return;
    ESP_LOGW(TAG, "waiting for Wi-Fi to come back...");
    xEventGroupWaitBits(s_wifi_ev, EV_UP, pdFALSE, pdFALSE, pdMS_TO_TICKS(15000));
}

static esp_netif_t *s_sta;
static bool s_dns_public;                         /* switched to public DNS for this connection */

/* DNS. Seen 2026-12-02: the first lookup of the Manager worked, then every later
 * one failed (getaddrinfo 202) for the rest of the update. So: always keep public
 * servers as backups, and after a failed connection switch to them outright. */
static void dns_set(esp_netif_dns_type_t which, uint8_t a, uint8_t b, uint8_t c, uint8_t d)
{
    esp_netif_dns_info_t di = { 0 };
    di.ip.type = ESP_IPADDR_TYPE_V4;
    di.ip.u_addr.ip4.addr = ESP_IP4TOADDR(a, b, c, d);
    esp_netif_set_dns_info(s_sta, which, &di);
}
static void dns_backups(void)
{
    if (!s_sta) return;
    s_dns_public = false;                          /* each new connection starts with the network's DNS */
    esp_netif_dns_info_t di;
    if (esp_netif_get_dns_info(s_sta, ESP_NETIF_DNS_MAIN, &di) == ESP_OK)
        ESP_LOGI(TAG, "DNS from the network: " IPSTR, IP2STR(&di.ip.u_addr.ip4));
    dns_set(ESP_NETIF_DNS_BACKUP, 1, 1, 1, 1);
    dns_set(ESP_NETIF_DNS_FALLBACK, 8, 8, 8, 8);
}
static void dns_public(void)
{
    if (!s_sta || s_dns_public) return;
    s_dns_public = true;
    ESP_LOGW(TAG, "connection failed: using public DNS (8.8.8.8, 1.1.1.1) from here on");
    dns_set(ESP_NETIF_DNS_MAIN, 8, 8, 8, 8);
    dns_set(ESP_NETIF_DNS_BACKUP, 1, 1, 1, 1);
}

static bool wifi_up(const char *ssid, const char *pass)
{
    static bool inited;
    if (!inited) {
        esp_err_t e = esp_netif_init();
        if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) return false;
        e = esp_event_loop_create_default();
        if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) return false;
        s_sta = esp_netif_create_default_wifi_sta();
        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        if (esp_wifi_init(&cfg) != ESP_OK) { ESP_LOGE(TAG, "Wi-Fi didn't start (is the ESP32-C6 answering?)"); return false; }
        esp_wifi_set_storage(WIFI_STORAGE_RAM);
        s_wifi_ev = xEventGroupCreate();
        esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, on_wifi, NULL);
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi, NULL);
        inited = true;
    }
    wifi_config_t wc = { 0 };
    strlcpy((char *)wc.sta.ssid, ssid, sizeof(wc.sta.ssid));
    strlcpy((char *)wc.sta.password, pass ? pass : "", sizeof(wc.sta.password));
    wc.sta.threshold.authmode = (pass && pass[0]) ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &wc);
    xEventGroupClearBits(s_wifi_ev, EV_UP | EV_FAIL);
    s_keep_up = false;
    if (esp_wifi_start() != ESP_OK) return false;
    esp_wifi_set_ps(WIFI_PS_NONE);                 /* no modem sleep during an update: fewer drops */

    /* a few tries: phone hotspots often drop the first association */
    for (int attempt = 0; attempt < 4; attempt++) {
        xEventGroupClearBits(s_wifi_ev, EV_UP | EV_FAIL);
        esp_wifi_connect();
        EventBits_t b = xEventGroupWaitBits(s_wifi_ev, EV_UP | EV_FAIL, pdFALSE, pdFALSE, pdMS_TO_TICKS(WIFI_TIMEOUT_MS / 4));
        if (b & EV_UP) {
            dns_backups();
            wifi_ap_record_t ap;
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) ESP_LOGI(TAG, "on %s, channel %d, signal %d dBm", (char *)ap.ssid, ap.primary, ap.rssi);
            s_keep_up = true;
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    return false;
}

static void wifi_down(void)
{
    s_keep_up = false;
    esp_wifi_disconnect();
    esp_wifi_stop();
}

/* ---------------------------------------------------------------- HTTP */
/* Absolute URL: links from the Manager may be a path ("/api/...") or a full https URL. */
static void full_url(const char *manager, const char *u, char *out, size_t cap)
{
    if (strncmp(u, "http://", 7) == 0 || strncmp(u, "https://", 8) == 0) strlcpy(out, u, cap);
    else snprintf(out, cap, "%s%s", manager, u);
}

static esp_err_t s_http_err;                        /* why the last open_get failed */

static esp_http_client_handle_t open_get_from(const char *url, long from);
static esp_http_client_handle_t open_get(const char *url) { return open_get_from(url, 0); }

/* from > 0: ask for the rest of the file only (HTTP Range), to resume a dropped download */
static esp_http_client_handle_t open_get_from(const char *url, long from)
{
    wifi_wait();
    s_http_err = ESP_OK;
    esp_http_client_config_t c = {
        .url = url, .timeout_ms = HTTP_TIMEOUT_MS, .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096, .buffer_size_tx = 4096,       /* presigned S3 links are long */
        .keep_alive_enable = false,
    };
    esp_http_client_handle_t h = esp_http_client_init(&c);
    if (!h) { s_http_err = ESP_ERR_NO_MEM; return NULL; }
    if (from > 0) {
        char range[32];
        snprintf(range, sizeof(range), "bytes=%ld-", from);
        esp_http_client_set_header(h, "Range", range);
    }
    if ((s_http_err = esp_http_client_open(h, 0)) != ESP_OK) {
        ESP_LOGW(TAG, "can't connect: %s", esp_err_to_name(s_http_err));
        esp_http_client_cleanup(h);
        return NULL;
    }
    esp_http_client_fetch_headers(h);
    return h;
}

/* GET into memory (manifest). Returns malloc'd text or NULL; *status = HTTP status. */
static char *http_get_text(const char *url, size_t max, int *status)
{
    *status = 0;
    esp_http_client_handle_t h = open_get(url);
    if (!h) return NULL;
    *status = esp_http_client_get_status_code(h);
    char *buf = malloc(max + 1);
    size_t n = 0;
    if (buf) {
        int r;
        while (n < max && (r = esp_http_client_read(h, buf + n, max - n)) > 0) n += r;
        buf[n] = 0;
    }
    esp_http_client_close(h);
    esp_http_client_cleanup(h);
    return buf;
}

static char s_get_why[64];                          /* why the last file download failed, for the screen */

/* GET into a file on the SD card (temp name, then rename). expect = -1 if unknown.
 * resume: keep what an earlier try of this same file left in <path>.part and ask only
 * for the rest (the server answers 206); a 200 means it sent the whole file again. */
static bool http_get_file(const char *url, const char *path, long expect, bool resume)
{
    char tmp[160];
    snprintf(tmp, sizeof(tmp), "%s.part", path);
    struct stat pst;
    long have = 0;
    if (resume && stat(tmp, &pst) == 0) have = (long)pst.st_size;
    else unlink(tmp);
    if (expect >= 0 && have > expect) { unlink(tmp); have = 0; }
    if (expect >= 0 && have == expect) goto done;          /* the last try got it all but didn't finish up */

    esp_http_client_handle_t h = open_get_from(url, have);
    if (!h) {
        snprintf(s_get_why, sizeof(s_get_why), "%.24s, RAM %uK", esp_err_to_name(s_http_err),
                 (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
        return false;                                       /* .part kept: the next try resumes */
    }
    int status = esp_http_client_get_status_code(h);
    snprintf(s_get_why, sizeof(s_get_why), "HTTP %d", status);
    if (status == 200) have = 0;                            /* whole file: start the temp file over */
    bool ok = status == 200 || (status == 206 && have > 0);
    if (have) ESP_LOGI(TAG, "resuming %s at %ld bytes (HTTP %d)", path, have, status);
    FILE *f = ok ? fopen(tmp, have ? "ab" : "wb") : NULL;
    long total = have;
    if (f) {
        static char chunk[4096];
        int r;
        while ((r = esp_http_client_read(h, chunk, sizeof(chunk))) > 0) {
            if (fwrite(chunk, 1, r, f) != (size_t)r) { ok = false; break; }
            total += r;
            files_pct(total, expect);
        }
        if (r < 0) { ok = false; snprintf(s_get_why, sizeof(s_get_why), "cut off after %ld bytes", total); }
        if (fclose(f) != 0) { ok = false; snprintf(s_get_why, sizeof(s_get_why), "SD card write failed"); }
    } else if (ok) { ok = false; snprintf(s_get_why, sizeof(s_get_why), "SD card: can't create file"); }
    esp_http_client_close(h);
    esp_http_client_cleanup(h);
    if (!ok) {
        ESP_LOGW(TAG, "download stopped (%d, %s): %s, %ld bytes kept", status, s_get_why, path, total);
        if (status != 200 && status != 206) unlink(tmp);    /* an error page, not our file */
        return false;
    }
    if (expect >= 0 && total != expect) {
        snprintf(s_get_why, sizeof(s_get_why), "size %ld, expected %ld", total, expect);
        ESP_LOGW(TAG, "%s: got %ld bytes, expected %ld", path, total, expect);
        if (total > expect) unlink(tmp);                    /* too long: wrong file, start over */
        return false;
    }
done:
    unlink(path);
    if (rename(tmp, path) != 0) {
        /* e.g. an old copy put on the card by hand that can't be replaced (read-only) */
        snprintf(s_get_why, sizeof(s_get_why), "SD card: can't replace old file");
        ESP_LOGW(TAG, "download failed (%s): %s", s_get_why, path);
        unlink(tmp);
        return false;
    }
    return true;
}

/* ---------------------------------------------------------------- firmware */
static char s_ota_why[64];                          /* why the firmware didn't install, for the screen */
static int ota_install(const char *url)
{
    wifi_wait();
    esp_http_client_config_t hc = { .url = url, .timeout_ms = HTTP_TIMEOUT_MS, .crt_bundle_attach = esp_crt_bundle_attach,
                                    .buffer_size = 4096, .buffer_size_tx = 4096, .keep_alive_enable = true };
    esp_https_ota_config_t oc = { .http_config = &hc };
    esp_https_ota_handle_t ota = NULL;
    esp_err_t b = esp_https_ota_begin(&oc, &ota);
    if (b != ESP_OK) { snprintf(s_ota_why, sizeof(s_ota_why), "start: %.30s", esp_err_to_name(b)); return -1; }
    int total = esp_https_ota_get_image_size(ota), last = -1;
    set_pct(0);
    esp_err_t e;
    while ((e = esp_https_ota_perform(ota)) == ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
        int got = esp_https_ota_get_image_len_read(ota);
        int pct = total > 0 ? (int)((int64_t)got * 100 / total) : 0;
        set_pct(pct);
        if (pct / 10 != last / 10) {
            last = pct;
            report(LP_UPD_FIRMWARE, (uint8_t)pct, 0, 0, "Installing firmware");     /* the ring shows the % */
        }
    }
    int got = esp_https_ota_get_image_len_read(ota);
    if (e != ESP_OK || !esp_https_ota_is_complete_data_received(ota)) {
        snprintf(s_ota_why, sizeof(s_ota_why), "%.28s at %dK of %dK", e != ESP_OK ? esp_err_to_name(e) : "cut off", got / 1024, total / 1024);
        ESP_LOGE(TAG, "firmware download: %s", s_ota_why);
        esp_https_ota_abort(ota);
        return -1;
    }
    esp_err_t f = esp_https_ota_finish(ota);
    if (f != ESP_OK) {
        snprintf(s_ota_why, sizeof(s_ota_why), "check: %.30s", esp_err_to_name(f));   /* e.g. image didn't validate */
        ESP_LOGE(TAG, "firmware install: %s", s_ota_why);
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------- the update */
/* The Manager can send the Wi-Fi list with the package: rewrite wifi.json if it changed,
 * so a closed-up ball learns a new network (it still needs one it knows to get there). */
static void apply_networks(const cJSON *m)
{
    const cJSON *nl = cJSON_GetObjectItem(m, "networks");
    if (!cJSON_IsArray(nl) || cJSON_GetArraySize(nl) < 1) return;
    char *wj = read_text(WIFI_FILE, 4096);
    cJSON *w = wj ? cJSON_Parse(wj) : NULL;
    if (!w) { free(wj); return; }
    const cJSON *first = cJSON_GetArrayItem(nl, 0);
    const char *s0 = cJSON_GetStringValue(cJSON_GetObjectItem(first, "ssid"));
    if (!s0 || !s0[0]) { cJSON_Delete(w); free(wj); return; }
    cJSON_ReplaceItemInObject(w, "ssid", cJSON_CreateString(s0));
    const char *p0 = cJSON_GetStringValue(cJSON_GetObjectItem(first, "password"));
    cJSON_ReplaceItemInObject(w, "password", cJSON_CreateString(p0 ? p0 : ""));
    cJSON *rest = cJSON_CreateArray();
    for (int i = 1; i < cJSON_GetArraySize(nl); i++) cJSON_AddItemToArray(rest, cJSON_Duplicate(cJSON_GetArrayItem(nl, i), true));
    cJSON_DeleteItemFromObject(w, "networks");
    cJSON_AddItemToObject(w, "networks", rest);
    char *out = cJSON_Print(w);
    if (out && strcmp(out, wj) != 0) {
        FILE *f = fopen(WIFI_FILE, "w");
        if (f) { fputs(out, f); fputc('\n', f); fclose(f); ESP_LOGI(TAG, "Wi-Fi list updated from the Manager (%d network(s))", cJSON_GetArraySize(nl)); }
    }
    free(out);
    free(wj);
    cJSON_Delete(w);
}

static void run_update(void)
{
    char *wj = read_text(WIFI_FILE, 4096);
    cJSON *w = wj ? cJSON_Parse(wj) : NULL;
    free(wj);
    const char *ssid = cJSON_GetStringValue(cJSON_GetObjectItem(w, "ssid"));
    const char *pass = cJSON_GetStringValue(cJSON_GetObjectItem(w, "password"));
    const char *mgr = cJSON_GetStringValue(cJSON_GetObjectItem(w, "manager"));
    const char *key = cJSON_GetStringValue(cJSON_GetObjectItem(w, "key"));
    if (!ssid || !mgr || !key) { cJSON_Delete(w); fail(LP_UPE_NO_CONFIG, 0, 0); return; }
    char manager[128], ball_key[128];
    strlcpy(manager, mgr, sizeof(manager));
    strlcpy(ball_key, key, sizeof(ball_key));
    size_t ml = strlen(manager);
    while (ml && manager[ml - 1] == '/') manager[--ml] = 0;

    /* "update all": spread the balls out so their radio reports don't collide */
    STATE_LOCK(); int me_id = g_state.ball_id; STATE_UNLOCK();
    vTaskDelay(pdMS_TO_TICKS(300 * (me_id % 16)));
    /* networks to try: the main one, then any in "networks" */
    const char *nets[6][2];
    int nn = 0;
    nets[nn][0] = ssid; nets[nn][1] = pass; nn++;
    cJSON *more = cJSON_GetObjectItem(w, "networks"), *it;
    cJSON_ArrayForEach(it, more) {
        const char *s2 = cJSON_GetStringValue(cJSON_GetObjectItem(it, "ssid"));
        if (s2 && nn < 6) { nets[nn][0] = s2; nets[nn][1] = cJSON_GetStringValue(cJSON_GetObjectItem(it, "password")); nn++; }
    }

    static char url[2560];                          /* presigned S3 links run to ~2 KB */
    STATE_LOCK(); int ball = g_state.ball_id; STATE_UNLOCK();
    /* fw= tells the Manager which board this is, so it only offers our own build */
    snprintf(url, sizeof(url), "%s/api/ball/package?key=%s&ball=%d&fw=%s", manager, key, ball,
             esp_app_get_description()->project_name);
    int status = 0;
    char *mj = NULL;
    bool joined = false;
    for (int ni = 0; ni < nn; ni++) {
        char t[64];
        snprintf(t, sizeof(t), "Joining %.40s...", nets[ni][0]);
        report(LP_UPD_WIFI, 0, 0, 0, t);
        if (!wifi_up(nets[ni][0], nets[ni][1])) { ESP_LOGW(TAG, "couldn't join %s", nets[ni][0]); wifi_down(); continue; }
        joined = true;
        report(LP_UPD_CHECK, 0, 0, 0, "Asking the Manager what's new...");
        /* a few tries: the first connection after joining sometimes times out */
        for (int attempt = 0; attempt < 3; attempt++) {
            ESP_LOGI(TAG, "free RAM: internal %u KB (largest %u KB), PSRAM %u KB",
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
                     (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024),
                     (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
            mj = http_get_text(url, 256 * 1024, &status);
            if (status > 0) break;
            ESP_LOGW(TAG, "Manager try %d: %s", attempt + 1, esp_err_to_name(s_http_err));
            dns_public();
            free(mj); mj = NULL;
            vTaskDelay(pdMS_TO_TICKS(2000 * (attempt + 1)));
        }
        if (status > 0) break;
        wifi_down();                                /* no Manager from here: try the next network */
    }
    cJSON_Delete(w);
    if (!joined) { fail(LP_UPE_WIFI, 0, 0); return; }
    if (status == 401 || status == 403) { free(mj); wifi_down(); fail(LP_UPE_KEY, 0, 0); return; }
    cJSON *m = (mj && status == 200) ? cJSON_Parse(mj) : NULL;
    cJSON *files = cJSON_GetObjectItem(m, "files");
    if (!cJSON_IsArray(files)) {
        /* say why on the screen, so a closed-up ball can still be diagnosed */
        char t[64];
        if (status <= 0) snprintf(t, sizeof(t), "Manager: can't connect (%s, RAM %uK)", esp_err_to_name(s_http_err),
                                  (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
        else if (status != 200) snprintf(t, sizeof(t), "Manager: HTTP %d", status);
        else snprintf(t, sizeof(t), "Manager: bad reply");
        ESP_LOGW(TAG, "%s  host=%.60s  reply=%.200s", t, manager, mj ? mj : "");
        free(mj);
        cJSON_Delete(m); wifi_down();
        report(LP_UPD_FAILED, LP_UPE_MANAGER, 0, 0, t);
        return;
    }
    free(mj);
    apply_networks(m);

    /* Logs go to the Manager LAST now (end of this function). Serial log 2026-12-02:
     * uploading the ~16 KB log right here stalled, and after that no DNS reply or
     * download got through for the rest of the update. */

    /* which files changed? */
    char *sj = read_text(SYNC_FILE, 64 * 1024);
    cJSON *sync = sj ? cJSON_Parse(sj) : NULL;
    free(sj);
    if (!cJSON_IsObject(sync)) { cJSON_Delete(sync); sync = cJSON_CreateObject(); }
    mkdir(DIR_, 0775);
    mkdir(DIR_ "/media", 0775);

    int total = 0, done = 0, changed = 0, failed = 0;
    bool sizes_known = true;
    s_all_bytes = s_done_bytes = 0;
    char failed_name[48] = "", failed_why[64] = "";
    cJSON *f;
    cJSON_ArrayForEach(f, files) {
        const char *path = cJSON_GetStringValue(cJSON_GetObjectItem(f, "path"));
        const char *rev = cJSON_GetStringValue(cJSON_GetObjectItem(f, "rev"));
        if (!path || !rev) continue;
        char local[160];
        snprintf(local, sizeof(local), DIR_ "/%s", path);
        struct stat st;
        const char *have = cJSON_GetStringValue(cJSON_GetObjectItem(sync, path));
        if (!have || strcmp(have, rev) != 0 || stat(local, &st) != 0) {
            total++;
            const cJSON *sz = cJSON_GetObjectItem(f, "size");
            if (cJSON_IsNumber(sz)) s_all_bytes += (int64_t)sz->valuedouble;
            else sizes_known = false;
        }
    }
    if (!sizes_known) s_all_bytes = 0;
    s_all_files = total;
    s_done_files = 0;
    if (total) audio_stop();                        /* don't play a file while it's being replaced */
    bool journey_changed = false;
    cJSON_ArrayForEach(f, files) {
        const char *path = cJSON_GetStringValue(cJSON_GetObjectItem(f, "path"));
        const char *rev = cJSON_GetStringValue(cJSON_GetObjectItem(f, "rev"));
        const char *u = cJSON_GetStringValue(cJSON_GetObjectItem(f, "url"));
        cJSON *sz = cJSON_GetObjectItem(f, "size");
        if (!path || !rev || !u || strstr(path, "..")) continue;
        char local[160];
        snprintf(local, sizeof(local), DIR_ "/%s", path);
        struct stat st;
        const char *have = cJSON_GetStringValue(cJSON_GetObjectItem(sync, path));
        if (have && strcmp(have, rev) == 0 && stat(local, &st) == 0) continue;
        char t[64];
        snprintf(t, sizeof(t), "Downloading %d of %d", done + 1, total);
        s_done_files = done;
        files_pct(0, -1);
        report(LP_UPD_FILES, 0, (uint8_t)done, (uint8_t)total, t);
        const char *alt = cJSON_GetStringValue(cJSON_GetObjectItem(f, "alt"));
        long expect = cJSON_IsNumber(sz) ? (long)sz->valuedouble : -1;
        bool got = false;
        /* four tries, each picking up where the last one stopped: two on the Manager's own
         * address, then two on the fallback link (the S3 bucket) if the Manager sent one */
        for (int attempt = 0; attempt < 4 && !got; attempt++) {
            bool use_alt = alt && attempt >= 2;
            full_url(manager, use_alt ? alt : u, url, sizeof(url));
            if (attempt) { dns_public(); ESP_LOGW(TAG, "retrying %s (%d%s)", path, attempt + 1, use_alt ? ", fallback link" : ""); vTaskDelay(pdMS_TO_TICKS(1500 * attempt)); }
            got = http_get_file(url, local, expect, attempt > 0);
        }
        if (expect > 0) s_done_bytes += expect;     /* done with this one, got or not */
        if (!got) {
            /* skip it and carry on: one bad file shouldn't hold back the rest, or the firmware.
             * Its rev isn't saved, so the next update tries it again. */
            ESP_LOGE(TAG, "gave up on %s", path);
            if (!failed++) { strlcpy(failed_name, path, sizeof(failed_name)); strlcpy(failed_why, s_get_why, sizeof(failed_why)); }
            done++;
            continue;
        }
        cJSON_DeleteItemFromObject(sync, path);
        cJSON_AddStringToObject(sync, path, rev);
        char *out = cJSON_PrintUnformatted(sync);         /* save as we go: a dropped link resumes */
        bool saved = out && write_text(SYNC_FILE, out);
        free(out);
        if (!saved) { cJSON_Delete(m); cJSON_Delete(sync); wifi_down(); fail(LP_UPE_SD, (uint8_t)done, (uint8_t)total); return; }
        if (!strcmp(path, "journey.json") || !strcmp(path, "roster.json")) journey_changed = true;
        done++; changed++;
    }
    cJSON_Delete(sync);
    if (journey_changed) journey_request_reload();

    /* firmware */
    const esp_app_desc_t *me = esp_app_get_description();
    cJSON *fw = cJSON_GetObjectItem(m, "firmware");
    const char *fv = cJSON_GetStringValue(cJSON_GetObjectItem(fw, "version"));
    const char *fu = cJSON_GetStringValue(cJSON_GetObjectItem(fw, "url"));
    if (fv && fu && strcmp(fv, me->version) != 0) {
        full_url(manager, fu, url, sizeof(url));
        char t[64];
        snprintf(t, sizeof(t), "Installing firmware %s...", fv);
        set_pct(0);
        report(LP_UPD_FIRMWARE, 0, (uint8_t)changed, (uint8_t)total, t);
        int oe = ota_install(url);
        if (oe != 0 && !strncmp(s_ota_why, "start", 5)) { dns_public(); vTaskDelay(pdMS_TO_TICKS(2000)); oe = ota_install(url); }
        const char *fa = cJSON_GetStringValue(cJSON_GetObjectItem(fw, "alt"));
        if (oe != 0 && fa) {                          /* the Manager's address failed: try the fallback link */
            ESP_LOGW(TAG, "firmware: %s, trying the fallback link", s_ota_why);
            full_url(manager, fa, url, sizeof(url));
            oe = ota_install(url);
        }
        if (oe != 0) {
            cJSON_Delete(m);
            wifi_wait(); logbuf_upload(manager, ball_key, ball);      /* while Wi-Fi is still up */
            wifi_down();
            char why[64];
            snprintf(why, sizeof(why), "Firmware: %.50s", s_ota_why);
            report(LP_UPD_FAILED, LP_UPE_FIRMWARE, (uint8_t)changed, (uint8_t)total, why);
            return;
        }
        cJSON_Delete(m);
        wifi_down();
        snprintf(t, sizeof(t), "Firmware %s installed, restarting", fv);
        lora_send_update(LP_UPD_REBOOT, 0, (uint8_t)changed, (uint8_t)total, fv);
        STATE_LOCK(); strlcpy(g_state.update_text, t, sizeof(g_state.update_text)); STATE_UNLOCK();
        vTaskDelay(pdMS_TO_TICKS(3000));            /* let the radio send it */
        esp_restart();
    }
    cJSON_Delete(m);
    /* last of all: crash logs and a snapshot of this run, so the Manager's ball log
     * shows what happened (the Field tab only gets a short radio code) */
    wifi_wait();
    int nlogs = logbuf_upload(manager, ball_key, ball);
    if (nlogs) ESP_LOGI(TAG, "%d log(s) sent to the Manager", nlogs);
    wifi_down();
    if (failed) {
        char t[64];
        const char *nm = strrchr(failed_name, '/') ? strrchr(failed_name, '/') + 1 : failed_name;
        if (failed == 1) snprintf(t, sizeof(t), "Couldn't get %.20s: %.28s", nm, failed_why);
        else snprintf(t, sizeof(t), "Couldn't get %d files: %.28s", failed, failed_why);
        report(LP_UPD_FAILED, LP_UPE_DOWNLOAD, (uint8_t)changed, (uint8_t)total, t);
    } else if (changed) {
        char t[64];
        snprintf(t, sizeof(t), "Updated %d file%s", changed, changed == 1 ? "" : "s");
        report(LP_UPD_DONE, 0, (uint8_t)changed, (uint8_t)total, t);
    } else {
        report(LP_UPD_CURRENT, 0, 0, 0, "Already up to date");
    }
}

static void update_task(void *arg)
{
    run_update();
    s_busy = false;
    vTaskDelete(NULL);
}

/* Update-only mode. Pressing Update (or the radio command) doesn't update in place:
 * it restarts the ball into a start-up that runs only the screen, SD card, radio and
 * Wi-Fi (main.c), so the download has the chip's memory to itself. The flag is cleared
 * as soon as it's read, so a crash there just means a normal start next time. */
static bool s_update_mode;

bool update_mode_requested(void)
{
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open("update", NVS_READWRITE, &h) != ESP_OK) return false;
    nvs_get_u8(h, "mode", &v);
    if (v) { nvs_erase_key(h, "mode"); nvs_commit(h); }
    nvs_close(h);
    s_update_mode = v != 0;
    return s_update_mode;
}

bool update_mode(void) { return s_update_mode; }

void update_start(void)
{
    if (s_busy || c6_update_busy()) { lora_send_update(LP_UPD_FAILED, LP_UPE_BUSY, 0, 0, esp_app_get_description()->version); return; }
    if (!s_update_mode) {
        nvs_handle_t h;
        if (nvs_open("update", NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_u8(h, "mode", 1);
            nvs_commit(h);
            nvs_close(h);
            update_confirm_boot();                  /* new firmware on trial: keep it, or the restart undoes it */
            report(LP_UPD_WIFI, 0, 0, 0, "Restarting to update...");
            vTaskDelay(pdMS_TO_TICKS(800));         /* let the radio send it */
            esp_restart();
        }
        /* no NVS: fall through and update in place */
    }
    s_busy = true;
    if (xTaskCreate(update_task, "update", 12288, NULL, 3, NULL) != pdPASS) s_busy = false;
}

bool update_busy(void) { return s_busy; }

/* After a Wi-Fi firmware update the new image runs "on trial". Once the ball has
 * started everything (and the UI is up), keep it; if it crashes before this, the
 * bootloader goes back to the previous firmware. */
void update_confirm_boot(void)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st;
    if (esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_ota_mark_app_valid_cancel_rollback();
        ESP_LOGI(TAG, "new firmware %s confirmed", esp_app_get_description()->version);
        STATE_LOCK();
        snprintf(g_state.update_text, sizeof(g_state.update_text), "Running new firmware %s", esp_app_get_description()->version);
        STATE_UNLOCK();
        lora_send_update(LP_UPD_DONE, 0, 0, 0, esp_app_get_description()->version);
    }
}
