#include "artwork_mgr.h"
#include "wifi_mgr.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "rom/tjpgd.h"

static const char *TAG = "artwork_mgr";

#define ART_CACHE_SLOTS          4
#define ART_DEBOUNCE_MS          400
#define ART_ITUNES_MIN_GAP_MS    3500
#define ART_HTTP_TIMEOUT_MS      6000
#define ART_HTTP_MAX_REDIRS      3
#define ART_HTTP_MAX_JSON_BYTES  (16 * 1024)
#define ART_HTTP_MAX_IMG_BYTES   (256 * 1024)
#define ART_TJPGD_WORK_BYTES     4096
#define ART_MAX_DECODED_DIM      640
#define ART_TASK_STACK_BYTES     8192
#define ART_TASK_PRIO            2

typedef struct {
    char artist[96];
    char title[128];
    char album[96];
    char album_art_uri[384];
    uint32_t req_id;
    bool is_clear;
    bool immediate;
} art_req_t;

typedef struct {
    uint64_t key_hash;
    int w;
    int h;
    bool valid;
    bool has_art;
    uint32_t lru_tick;
    uint16_t *pixels;
} art_cache_slot_t;

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
    uint32_t req_id;
    bool overflow;
    bool aborted;
} http_buf_t;

typedef struct {
    const uint8_t *jpeg;
    size_t size;
    size_t pos;
    uint32_t req_id;
    uint16_t *out_buf;
    int out_w;
    int out_h;
    bool aborted;
} jpeg_ctx_t;

static SemaphoreHandle_t s_ctrl_mutex = NULL;
static SemaphoreHandle_t s_buf_mutex = NULL;
static QueueHandle_t s_mailbox = NULL;
static TaskHandle_t s_task = NULL;

/* Double-buffered PSRAM output canvases (worker writes to 1 - s_front_idx) */
static uint16_t *s_out_bufs[2] = { NULL, NULL };
static int s_front_idx = 0;
static int s_front_w = 320;
static int s_front_h = 480;
static bool s_front_has_art = false;
static uint32_t s_art_version = 0;

/* Target dimensions & last request tracking (protected by s_ctrl_mutex) */
static int s_target_w = 320;
static int s_target_h = 480;
static uint32_t s_latest_req_id = 0;
static bool s_cache_invalidated = false;
static bool s_has_last_req = false;
static art_req_t s_last_req;

/* 4-slot PSRAM LRU cache (owned exclusively by artwork_task) */
static art_cache_slot_t s_cache[ART_CACHE_SLOTS];
static uint32_t s_lru_clock = 0;
static int64_t s_last_itunes_ms = 0;

/* Stats (protected by s_ctrl_mutex) */
static uint32_t s_stat_hits = 0;
static uint32_t s_stat_fetches = 0;
static uint32_t s_stat_errors = 0;

static inline int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static void *art_psram_alloc(size_t bytes)
{
    void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) {
        p = malloc(bytes);
    }
    return p;
}

/* Native little-endian RGB565 (esp_lvgl_port swaps bytes on SPI DMA flush) */
static inline uint16_t rgb565_make(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8U) << 8) | ((g & 0xFCU) << 3) | (b >> 3));
}

static inline void rgb565_unpack(uint16_t c, uint32_t *r, uint32_t *g, uint32_t *b)
{
    *r = (c >> 11) & 0x1FU;
    *g = (c >> 5) & 0x3FU;
    *b = c & 0x1FU;
}

static inline uint16_t rgb565_pack565(uint32_t r5, uint32_t g6, uint32_t b5)
{
    if (r5 > 31) r5 = 31;
    if (g6 > 63) g6 = 63;
    if (b5 > 31) b5 = 31;
    return (uint16_t)((r5 << 11) | (g6 << 5) | b5);
}

static uint32_t get_latest_req_id(void)
{
    uint32_t id = 0;
    xSemaphoreTake(s_ctrl_mutex, portMAX_DELAY);
    id = s_latest_req_id;
    xSemaphoreGive(s_ctrl_mutex);
    return id;
}

static bool is_req_superseded(uint32_t req_id)
{
    return get_latest_req_id() != req_id;
}

static void clamp_dims(int *w, int *h)
{
    int cw = (w && *w > 0) ? *w : 320;
    int ch = (h && *h > 0) ? *h : 480;
    if ((size_t)cw * (size_t)ch > ARTWORK_MAX_PIXELS) {
        cw = 320;
        ch = 480;
    }
    if (w) *w = cw;
    if (h) *h = ch;
}

/* 64-bit FNV-1a hash helper */
static uint64_t fnv1a_update(uint64_t h, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t fnv1a_update_norm_str(uint64_t h, const char *s)
{
    if (!s) return h;
    while (*s && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) len--;

    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) {
            c = (unsigned char)tolower(c);
        }
        h ^= (uint64_t)c;
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t compute_track_hash(const char *artist, const char *title,
                                   const char *album_art_uri, int w, int h)
{
    uint64_t hash = 14695981039346656037ULL;
    if ((artist && artist[0]) || (title && title[0])) {
        hash = fnv1a_update_norm_str(hash, artist);
        const char sep = '\x1f';
        hash = fnv1a_update(hash, &sep, 1);
        hash = fnv1a_update_norm_str(hash, title);
    } else if (album_art_uri && album_art_uri[0]) {
        hash = fnv1a_update(hash, album_art_uri, strlen(album_art_uri));
    }
    uint32_t dims = ((uint32_t)(w & 0xFFFF) << 16) | (uint32_t)(h & 0xFFFF);
    hash = fnv1a_update(hash, &dims, sizeof(dims));
    return hash;
}

/* -------------------------------------------------------------------------
 * Deterministic Rich Gradient Fallback (PSRAM RGB565)
 * ------------------------------------------------------------------------- */

static void render_gradient_bg(uint16_t *dst, int w, int h, uint64_t seed, bool is_idle)
{
    typedef struct {
        uint8_t r0, g0, b0;
        uint8_t r1, g1, b1;
        uint8_t ar, ag, ab;
    } grad_pal_t;

    static const grad_pal_t palettes[] = {
        { 14, 24, 48,   36, 18, 62,   56, 150, 220 }, /* Deep Midnight -> Violet / Sky */
        { 16, 36, 44,   12, 54, 58,   34, 190, 165 }, /* Ocean -> Teal */
        { 44, 18, 36,   20, 18, 52,  210,  75, 130 }, /* Plum -> Indigo / Rose */
        { 46, 26, 14,   20, 16, 34,  230, 130,  45 }, /* Amber Dusk -> Night */
        { 18, 38, 28,   14, 24, 46,   52, 185, 110 }, /* Forest -> Slate / Emerald */
        { 34, 20, 56,   16, 34, 58,  145, 100, 235 }, /* Royal Purple -> Deep Blue */
        { 48, 20, 22,   24, 16, 38,  220,  90,  80 }, /* Crimson Velvet -> Indigo */
        { 20, 32, 54,   38, 28, 48,  105, 145, 235 }, /* Twilight Slate -> Lavender */
    };

    grad_pal_t p;
    if (is_idle) {
        p = (grad_pal_t){ 10, 14, 24,  20, 24, 42,  48, 86, 140 };
    } else {
        size_t idx = (size_t)(seed % (sizeof(palettes) / sizeof(palettes[0])));
        p = palettes[idx];
    }

    int cx = w / 2;
    int cy = (h * 38) / 100;
    int max_r = (w > h ? w : h) / 2;
    int max_r2 = (max_r > 0) ? (max_r * max_r) : 1;
    int denom = (w + h > 1) ? (w + h - 2) : 1;

    for (int y = 0; y < h; y++) {
        if ((y & 0x3F) == 0x3F) {
            taskYIELD();
        }
        int dy = y - cy;
        int dy2 = dy * dy;
        uint16_t *row = dst + (size_t)y * (size_t)w;

        for (int x = 0; x < w; x++) {
            int t = ((x + y) * 255) / denom;
            int r = p.r0 + (((int)p.r1 - (int)p.r0) * t) / 255;
            int g = p.g0 + (((int)p.g1 - (int)p.g0) * t) / 255;
            int b = p.b0 + (((int)p.b1 - (int)p.b0) * t) / 255;

            int dx = x - cx;
            int d2 = dx * dx + dy2;
            if (d2 < max_r2) {
                int glow = ((max_r2 - d2) * 85) / max_r2;
                r += (p.ar * glow) / 255;
                g += (p.ag * glow) / 255;
                b += (p.ab * glow) / 255;
            }

            if (r > 255) r = 255;
            if (g > 255) g = 255;
            if (b > 255) b = 255;
            row[x] = rgb565_make((uint8_t)r, (uint8_t)g, (uint8_t)b);
        }
    }
}

/* -------------------------------------------------------------------------
 * RFC 3986 UTF-8 URL Encoding & Query Cleaning
 * ------------------------------------------------------------------------- */

static void url_encode_rfc3986(const char *src, char *dst, size_t dst_len)
{
    static const char hex[] = "0123456789ABCDEF";
    if (!dst || dst_len == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }

    size_t di = 0;
    for (size_t si = 0; src[si] != '\0' && di + 4 <= dst_len; si++) {
        unsigned char c = (unsigned char)src[si];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            dst[di++] = (char)c;
        } else {
            if (di + 3 >= dst_len) break;
            dst[di++] = '%';
            dst[di++] = hex[(c >> 4) & 0x0F];
            dst[di++] = hex[c & 0x0F];
        }
    }
    dst[di] = '\0';
}

static const char *strcasestr_local(const char *haystack, const char *needle)
{
    if (!haystack || !needle) return NULL;
    size_t nlen = strlen(needle);
    if (nlen == 0) return haystack;
    for (; *haystack != '\0'; haystack++) {
        size_t i = 0;
        while (i < nlen && haystack[i] != '\0' &&
               tolower((unsigned char)haystack[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) {
            return haystack;
        }
    }
    return NULL;
}

/* Strip parentheticals/brackets/remaster suffixes for broader retry matching */
static void strip_track_decorations(const char *src, char *dst, size_t dst_len)
{
    if (!dst || dst_len == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }

    size_t o = 0;
    int paren_depth = 0;
    int bracket_depth = 0;
    for (const char *p = src; *p != '\0' && o + 1 < dst_len; p++) {
        if (*p == '(') {
            paren_depth++;
            continue;
        }
        if (*p == ')' && paren_depth > 0) {
            paren_depth--;
            continue;
        }
        if (*p == '[') {
            bracket_depth++;
            continue;
        }
        if (*p == ']' && bracket_depth > 0) {
            bracket_depth--;
            continue;
        }
        if (paren_depth > 0 || bracket_depth > 0) {
            continue;
        }
        if (strncmp(p, " - ", 3) == 0 &&
            (strcasestr_local(p + 3, "remaster") || strcasestr_local(p + 3, "live") ||
             strcasestr_local(p + 3, "version") || strcasestr_local(p + 3, "edit") ||
             strcasestr_local(p + 3, "remix") || strcasestr_local(p + 3, "mix"))) {
            break;
        }
        if (strncasecmp(p, " feat.", 6) == 0 || strncasecmp(p, " ft.", 4) == 0) {
            break;
        }
        dst[o++] = *p;
    }
    while (o > 0 && isspace((unsigned char)dst[o - 1])) {
        o--;
    }
    dst[o] = '\0';
}

static bool contains_ci(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !needle[0]) return false;
    return strcasestr_local(haystack, needle) != NULL;
}

static int score_search_match(const char *want_artist, const char *want_title,
                              const char *cand_artist, const char *cand_title,
                              int index)
{
    int score = (index == 0) ? 1 : 0;
    if (want_artist && want_artist[0] && cand_artist && cand_artist[0]) {
        if (strcasecmp(want_artist, cand_artist) == 0) {
            score += 4;
        } else if (contains_ci(cand_artist, want_artist) || contains_ci(want_artist, cand_artist)) {
            score += 2;
        }
    }
    if (want_title && want_title[0] && cand_title && cand_title[0]) {
        if (strcasecmp(want_title, cand_title) == 0) {
            score += 4;
        } else if (contains_ci(cand_title, want_title) || contains_ci(want_title, cand_title)) {
            score += 2;
        }
    }
    return score;
}

/* -------------------------------------------------------------------------
 * HTTP / HTTPS Fetcher with Mid-Download Cancellation
 * ------------------------------------------------------------------------- */

static esp_err_t http_event_cb(esp_http_client_event_t *evt)
{
    http_buf_t *hb = (http_buf_t *)evt->user_data;
    if (!hb) return ESP_OK;

    if (evt->event_id == HTTP_EVENT_REDIRECT) {
        /* Discard any 3xx redirect HTML body before receiving final payload */
        hb->len = 0;
        hb->overflow = false;
        hb->buf[0] = '\0';
        return ESP_OK;
    }

    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data_len > 0) {
        if (is_req_superseded(hb->req_id)) {
            hb->aborted = true;
            return ESP_FAIL;
        }
        if (hb->len + (size_t)evt->data_len >= hb->cap) {
            hb->overflow = true;
            return ESP_FAIL;
        }
        memcpy(hb->buf + hb->len, evt->data, (size_t)evt->data_len);
        hb->len += (size_t)evt->data_len;
        hb->buf[hb->len] = '\0';
    }
    return ESP_OK;
}

static esp_err_t http_get_to_buf(const char *url, uint32_t req_id,
                                 uint8_t *buf, size_t cap,
                                 size_t *out_len, int *out_status)
{
    if (out_len) *out_len = 0;
    if (out_status) *out_status = -1;
    if (!url || !url[0] || !buf || cap < 2) return ESP_ERR_INVALID_ARG;
    if (is_req_superseded(req_id)) return ESP_ERR_INVALID_STATE;

    http_buf_t hb = {
        .buf = buf,
        .len = 0,
        .cap = cap,
        .req_id = req_id,
        .overflow = false,
        .aborted = false,
    };
    buf[0] = '\0';

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .event_handler = http_event_cb,
        .user_data = &hb,
        .timeout_ms = ART_HTTP_TIMEOUT_MS,
        .max_redirection_count = ART_HTTP_MAX_REDIRS,
        .disable_auto_redirect = false,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .user_agent = "ES3C40P-SonosRemote/1.0",
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return ESP_ERR_NO_MEM;

    esp_err_t err = esp_http_client_perform(client);
    int status = (err == ESP_OK) ? esp_http_client_get_status_code(client) : -1;
    esp_http_client_cleanup(client);

    if (out_status) *out_status = status;

    if (hb.aborted) {
        ESP_LOGD(TAG, "HTTP GET aborted (superseded req_id=%lu)", (unsigned long)req_id);
        return ESP_ERR_INVALID_STATE;
    }
    if (err != ESP_OK || hb.overflow || status != 200 || hb.len == 0) {
        ESP_LOGW(TAG, "HTTP GET failed (%s): err=%s status=%d len=%u overflow=%d",
                 url, esp_err_to_name(err), status, (unsigned)hb.len, hb.overflow ? 1 : 0);
        return ESP_FAIL;
    }

    if (out_len) *out_len = hb.len;
    return ESP_OK;
}

/* -------------------------------------------------------------------------
 * API Waterfall: iTunes Search -> Deezer Search -> Sonos Local albumArtURI
 * ------------------------------------------------------------------------- */

static bool wait_itunes_rate_limit(uint32_t req_id)
{
    while (1) {
        if (is_req_superseded(req_id)) {
            return false;
        }
        int64_t elapsed = now_ms() - s_last_itunes_ms;
        if (s_last_itunes_ms == 0 || elapsed >= ART_ITUNES_MIN_GAP_MS) {
            return true;
        }
        int64_t rem = ART_ITUNES_MIN_GAP_MS - elapsed;
        int64_t step = (rem > 100) ? 100 : rem;
        vTaskDelay(pdMS_TO_TICKS((uint32_t)step));
    }
}

static bool query_itunes_once(const char *artist, const char *title, bool jp_store,
                              uint32_t req_id, char *out_url, size_t out_len)
{
    char query[256];
    if (artist[0] && title[0]) {
        snprintf(query, sizeof(query), "%s %s", artist, title);
    } else if (title[0]) {
        snprintf(query, sizeof(query), "%s", title);
    } else {
        snprintf(query, sizeof(query), "%s", artist);
    }

    char encoded[600];
    url_encode_rfc3986(query, encoded, sizeof(encoded));

    char search_url[768];
    if (jp_store) {
        snprintf(search_url, sizeof(search_url),
                 "https://itunes.apple.com/search?term=%s&country=JP&lang=ja_jp&media=music&entity=song&limit=3",
                 encoded);
    } else {
        snprintf(search_url, sizeof(search_url),
                 "https://itunes.apple.com/search?term=%s&media=music&entity=song&limit=3",
                 encoded);
    }

    if (!wait_itunes_rate_limit(req_id)) {
        return false;
    }
    s_last_itunes_ms = now_ms();

    uint8_t *json_buf = art_psram_alloc(ART_HTTP_MAX_JSON_BYTES);
    if (!json_buf) return false;

    size_t json_len = 0;
    int status = -1;
    esp_err_t err = http_get_to_buf(search_url, req_id, json_buf, ART_HTTP_MAX_JSON_BYTES, &json_len, &status);
    if (err != ESP_OK) {
        free(json_buf);
        return false;
    }

    bool found = false;
    cJSON *root = cJSON_Parse((const char *)json_buf);
    free(json_buf);
    if (!root) return false;

    cJSON *results = cJSON_GetObjectItem(root, "results");
    if (cJSON_IsArray(results)) {
        int n = cJSON_GetArraySize(results);
        int best_score = -1;
        const char *best_url = NULL;

        for (int i = 0; i < n && i < 3; i++) {
            cJSON *item = cJSON_GetArrayItem(results, i);
            cJSON *art = cJSON_GetObjectItem(item, "artworkUrl100");
            if (!cJSON_IsString(art) || !art->valuestring || !art->valuestring[0]) {
                continue;
            }
            cJSON *cand_artist = cJSON_GetObjectItem(item, "artistName");
            cJSON *cand_track = cJSON_GetObjectItem(item, "trackName");
            int sc = score_search_match(artist, title,
                                        cJSON_IsString(cand_artist) ? cand_artist->valuestring : "",
                                        cJSON_IsString(cand_track) ? cand_track->valuestring : "",
                                        i);
            if (sc > best_score) {
                best_score = sc;
                best_url = art->valuestring;
            }
        }

        if (best_url && strlen(best_url) < out_len) {
            snprintf(out_url, out_len, "%s", best_url);
            char *dim = strstr(out_url, "100x100bb");
            if (dim) {
                memcpy(dim, "480x480bb", 9);
            }
            found = true;
        }
    }

    cJSON_Delete(root);
    return found;
}

static bool fetch_itunes_art_url(const char *artist, const char *title,
                                 uint32_t req_id, char *out_url, size_t out_len)
{
    if (query_itunes_once(artist, title, true, req_id, out_url, out_len)) {
        return true;
    }
    if (is_req_superseded(req_id)) {
        return false;
    }

    /* Retry once globally with stripped parentheticals/remaster suffixes */
    char clean_artist[96];
    char clean_title[128];
    strip_track_decorations(artist, clean_artist, sizeof(clean_artist));
    strip_track_decorations(title, clean_title, sizeof(clean_title));
    if (clean_artist[0] == '\0' && clean_title[0] == '\0') {
        return false;
    }
    return query_itunes_once(clean_artist, clean_title, false, req_id, out_url, out_len);
}

static bool fetch_deezer_art_url(const char *artist, const char *title,
                                 uint32_t req_id, char *out_url, size_t out_len)
{
    char query[256];
    if (artist[0] && title[0]) {
        snprintf(query, sizeof(query), "%s %s", artist, title);
    } else if (title[0]) {
        snprintf(query, sizeof(query), "%s", title);
    } else {
        snprintf(query, sizeof(query), "%s", artist);
    }

    char encoded[600];
    url_encode_rfc3986(query, encoded, sizeof(encoded));

    char search_url[700];
    snprintf(search_url, sizeof(search_url),
             "https://api.deezer.com/search?q=%s&limit=3", encoded);

    uint8_t *json_buf = art_psram_alloc(ART_HTTP_MAX_JSON_BYTES);
    if (!json_buf) return false;

    size_t json_len = 0;
    int status = -1;
    esp_err_t err = http_get_to_buf(search_url, req_id, json_buf, ART_HTTP_MAX_JSON_BYTES, &json_len, &status);
    if (err != ESP_OK) {
        free(json_buf);
        return false;
    }

    bool found = false;
    cJSON *root = cJSON_Parse((const char *)json_buf);
    free(json_buf);
    if (!root) return false;

    cJSON *data = cJSON_GetObjectItem(root, "data");
    if (cJSON_IsArray(data)) {
        int n = cJSON_GetArraySize(data);
        int best_score = -1;
        const char *best_url = NULL;

        for (int i = 0; i < n && i < 3; i++) {
            cJSON *item = cJSON_GetArrayItem(data, i);
            cJSON *album = cJSON_GetObjectItem(item, "album");
            if (!cJSON_IsObject(album)) continue;

            cJSON *cover = cJSON_GetObjectItem(album, "cover_big");
            if (!cJSON_IsString(cover) || !cover->valuestring || !cover->valuestring[0]) {
                cover = cJSON_GetObjectItem(album, "cover_xl");
            }
            if (!cJSON_IsString(cover) || !cover->valuestring || !cover->valuestring[0]) {
                cover = cJSON_GetObjectItem(album, "cover_medium");
            }
            if (!cJSON_IsString(cover) || !cover->valuestring || !cover->valuestring[0]) {
                continue;
            }

            cJSON *art_obj = cJSON_GetObjectItem(item, "artist");
            cJSON *cand_artist = cJSON_IsObject(art_obj) ? cJSON_GetObjectItem(art_obj, "name") : NULL;
            cJSON *cand_track = cJSON_GetObjectItem(item, "title");
            int sc = score_search_match(artist, title,
                                        cJSON_IsString(cand_artist) ? cand_artist->valuestring : "",
                                        cJSON_IsString(cand_track) ? cand_track->valuestring : "",
                                        i);
            if (sc > best_score) {
                best_score = sc;
                best_url = cover->valuestring;
            }
        }

        if (best_url && strlen(best_url) < out_len) {
            snprintf(out_url, out_len, "%s", best_url);
            found = true;
        }
    }

    cJSON_Delete(root);
    return found;
}

/* -------------------------------------------------------------------------
 * ROM tjpgd JPEG Decoder + Short-Side Aspect-Fit + Edge-to-Black Gradient
 * ------------------------------------------------------------------------- */

static UINT tjpgd_in_func(JDEC *jd, BYTE *buff, UINT nbyte)
{
    jpeg_ctx_t *ctx = (jpeg_ctx_t *)jd->device;
    size_t avail = ctx->size - ctx->pos;
    if (nbyte > avail) nbyte = (UINT)avail;
    if (buff) {
        memcpy(buff, ctx->jpeg + ctx->pos, nbyte);
    }
    ctx->pos += nbyte;
    return nbyte;
}

static UINT tjpgd_out_func(JDEC *jd, void *bitmap, JRECT *rect)
{
    jpeg_ctx_t *ctx = (jpeg_ctx_t *)jd->device;
    if (is_req_superseded(ctx->req_id)) {
        ctx->aborted = true;
        return 0;
    }

    const uint8_t *rgb = (const uint8_t *)bitmap;
    int rw = (int)(rect->right - rect->left + 1);
    int rh = (int)(rect->bottom - rect->top + 1);

    for (int y = 0; y < rh; y++) {
        int dy = (int)rect->top + y;
        if (dy >= ctx->out_h) continue;
        uint16_t *dst_row = ctx->out_buf + (size_t)dy * (size_t)ctx->out_w;
        const uint8_t *src_row = rgb + (size_t)y * (size_t)rw * 3;
        for (int x = 0; x < rw; x++) {
            int dx = (int)rect->left + x;
            if (dx >= ctx->out_w) continue;
            const uint8_t *p = src_row + (size_t)x * 3;
            dst_row[dx] = rgb565_make(p[0], p[1], p[2]);
        }
    }
    return 1;
}

/* Mild smooth fade curve: f(0)=0 (pure black), f(256)=256 (seamless edge continuity) */
static inline uint32_t edge_fade_curve(uint32_t u)
{
    if (u >= 256U) return 256U;
    return (u * (128U + (u >> 1))) >> 8;
}

/* Subtle 2x2 ordered dither threshold in Q16 (keeps pure black 0 exact) */
static inline uint32_t bayer2x2_q16(int x, int y)
{
    static const uint32_t k_bayer[2][2] = {
        {  8192U, 40960U },
        { 57344U, 24576U },
    };
    return k_bayer[y & 1][x & 1];
}

/* Fill long-side margins with smoothed per-column / per-row edge color fading to #000000 */
static void fill_aspect_fit_edge_gradients(uint16_t *dst, int dw, int dh,
                                           int off_x, int off_y, int fit_w, int fit_h)
{
    const int k_smooth_radius = 4;

    /* Vertical margins (Portrait / letterboxed): per-column top & bottom edge -> black */
    int bot_y0 = off_y + fit_h;
    int bot_h = dh - bot_y0;
    if (off_y > 0 || bot_h > 0) {
        uint16_t *strip = (uint16_t *)art_psram_alloc((size_t)dw * 3U * sizeof(uint16_t));
        if (!strip) {
            if (off_y > 0) {
                memset(dst, 0, (size_t)off_y * (size_t)dw * sizeof(uint16_t));
            }
            if (bot_h > 0) {
                memset(dst + (size_t)bot_y0 * (size_t)dw, 0,
                       (size_t)bot_h * (size_t)dw * sizeof(uint16_t));
            }
        } else {
            uint16_t *edge_r = strip;
            uint16_t *edge_g = strip + dw;
            uint16_t *edge_b = strip + (size_t)dw * 2U;

            if (off_y > 0) {
                const uint16_t *row_a = dst + (size_t)off_y * (size_t)dw;
                const uint16_t *row_b = (fit_h >= 2) ? (dst + (size_t)(off_y + 1) * (size_t)dw) : row_a;
                int x_min = off_x;
                int x_max = off_x + fit_w - 1;

                for (int x = 0; x < dw; x++) {
                    int cx = (x < x_min) ? x_min : ((x > x_max) ? x_max : x);
                    int kx0 = cx - k_smooth_radius;
                    int kx1 = cx + k_smooth_radius;
                    if (kx0 < x_min) kx0 = x_min;
                    if (kx1 > x_max) kx1 = x_max;

                    uint32_t sr = 0, sg = 0, sb = 0, cnt = 0;
                    for (int kx = kx0; kx <= kx1; kx++) {
                        uint32_t r, g, b;
                        rgb565_unpack(row_a[kx], &r, &g, &b);
                        sr += r; sg += g; sb += b; cnt++;
                        if (row_b != row_a) {
                            rgb565_unpack(row_b[kx], &r, &g, &b);
                            sr += r; sg += g; sb += b; cnt++;
                        }
                    }
                    edge_r[x] = (uint16_t)((sr * 256U + (cnt >> 1)) / cnt);
                    edge_g[x] = (uint16_t)((sg * 256U + (cnt >> 1)) / cnt);
                    edge_b[x] = (uint16_t)((sb * 256U + (cnt >> 1)) / cnt);
                }

                for (int y = 0; y < off_y; y++) {
                    uint32_t u = ((uint32_t)y * 256U) / (uint32_t)off_y;
                    uint32_t f = edge_fade_curve(u);
                    uint16_t *out_row = dst + (size_t)y * (size_t)dw;
                    if (f == 0U) {
                        memset(out_row, 0, (size_t)dw * sizeof(uint16_t));
                    } else {
                        for (int x = 0; x < dw; x++) {
                            uint32_t d = bayer2x2_q16(x, y);
                            uint32_t r5 = ((uint32_t)edge_r[x] * f + d) >> 16;
                            uint32_t g6 = ((uint32_t)edge_g[x] * f + d) >> 16;
                            uint32_t b5 = ((uint32_t)edge_b[x] * f + d) >> 16;
                            out_row[x] = rgb565_pack565(r5, g6, b5);
                        }
                    }
                }
            }

            if (bot_h > 0) {
                const uint16_t *row_a = dst + (size_t)(bot_y0 - 1) * (size_t)dw;
                const uint16_t *row_b = (fit_h >= 2) ? (dst + (size_t)(bot_y0 - 2) * (size_t)dw) : row_a;
                int x_min = off_x;
                int x_max = off_x + fit_w - 1;

                for (int x = 0; x < dw; x++) {
                    int cx = (x < x_min) ? x_min : ((x > x_max) ? x_max : x);
                    int kx0 = cx - k_smooth_radius;
                    int kx1 = cx + k_smooth_radius;
                    if (kx0 < x_min) kx0 = x_min;
                    if (kx1 > x_max) kx1 = x_max;

                    uint32_t sr = 0, sg = 0, sb = 0, cnt = 0;
                    for (int kx = kx0; kx <= kx1; kx++) {
                        uint32_t r, g, b;
                        rgb565_unpack(row_a[kx], &r, &g, &b);
                        sr += r; sg += g; sb += b; cnt++;
                        if (row_b != row_a) {
                            rgb565_unpack(row_b[kx], &r, &g, &b);
                            sr += r; sg += g; sb += b; cnt++;
                        }
                    }
                    edge_r[x] = (uint16_t)((sr * 256U + (cnt >> 1)) / cnt);
                    edge_g[x] = (uint16_t)((sg * 256U + (cnt >> 1)) / cnt);
                    edge_b[x] = (uint16_t)((sb * 256U + (cnt >> 1)) / cnt);
                }

                for (int y = bot_y0; y < dh; y++) {
                    uint32_t dist = (uint32_t)(dh - 1 - y);
                    uint32_t u = (dist * 256U) / (uint32_t)bot_h;
                    uint32_t f = edge_fade_curve(u);
                    uint16_t *out_row = dst + (size_t)y * (size_t)dw;
                    if (f == 0U) {
                        memset(out_row, 0, (size_t)dw * sizeof(uint16_t));
                    } else {
                        for (int x = 0; x < dw; x++) {
                            uint32_t d = bayer2x2_q16(x, y);
                            uint32_t r5 = ((uint32_t)edge_r[x] * f + d) >> 16;
                            uint32_t g6 = ((uint32_t)edge_g[x] * f + d) >> 16;
                            uint32_t b5 = ((uint32_t)edge_b[x] * f + d) >> 16;
                            out_row[x] = rgb565_pack565(r5, g6, b5);
                        }
                    }
                }
            }

            free(strip);
        }
    }

    /* Horizontal margins (Landscape / pillarboxed): per-row left & right edge -> black */
    int right_x0 = off_x + fit_w;
    int right_w = dw - right_x0;
    if (off_x > 0 || right_w > 0) {
        uint16_t *strip = (uint16_t *)art_psram_alloc((size_t)dh * 3U * sizeof(uint16_t));
        if (!strip) {
            for (int y = 0; y < dh; y++) {
                uint16_t *row = dst + (size_t)y * (size_t)dw;
                if (off_x > 0) {
                    memset(row, 0, (size_t)off_x * sizeof(uint16_t));
                }
                if (right_w > 0) {
                    memset(row + right_x0, 0, (size_t)right_w * sizeof(uint16_t));
                }
            }
        } else {
            uint16_t *edge_r = strip;
            uint16_t *edge_g = strip + dh;
            uint16_t *edge_b = strip + (size_t)dh * 2U;

            if (off_x > 0) {
                int col_a = off_x;
                int col_b = (fit_w >= 2) ? (off_x + 1) : col_a;
                int y_min = off_y;
                int y_max = off_y + fit_h - 1;

                for (int y = 0; y < dh; y++) {
                    int cy = (y < y_min) ? y_min : ((y > y_max) ? y_max : y);
                    int ky0 = cy - k_smooth_radius;
                    int ky1 = cy + k_smooth_radius;
                    if (ky0 < y_min) ky0 = y_min;
                    if (ky1 > y_max) ky1 = y_max;

                    uint32_t sr = 0, sg = 0, sb = 0, cnt = 0;
                    for (int ky = ky0; ky <= ky1; ky++) {
                        const uint16_t *srow = dst + (size_t)ky * (size_t)dw;
                        uint32_t r, g, b;
                        rgb565_unpack(srow[col_a], &r, &g, &b);
                        sr += r; sg += g; sb += b; cnt++;
                        if (col_b != col_a) {
                            rgb565_unpack(srow[col_b], &r, &g, &b);
                            sr += r; sg += g; sb += b; cnt++;
                        }
                    }
                    edge_r[y] = (uint16_t)((sr * 256U + (cnt >> 1)) / cnt);
                    edge_g[y] = (uint16_t)((sg * 256U + (cnt >> 1)) / cnt);
                    edge_b[y] = (uint16_t)((sb * 256U + (cnt >> 1)) / cnt);
                }

                for (int y = 0; y < dh; y++) {
                    if ((y & 0x3F) == 0x3F) {
                        taskYIELD();
                    }
                    uint16_t *out_row = dst + (size_t)y * (size_t)dw;
                    uint32_t er = edge_r[y];
                    uint32_t eg = edge_g[y];
                    uint32_t eb = edge_b[y];
                    for (int x = 0; x < off_x; x++) {
                        uint32_t u = ((uint32_t)x * 256U) / (uint32_t)off_x;
                        uint32_t f = edge_fade_curve(u);
                        if (f == 0U) {
                            out_row[x] = 0;
                        } else {
                            uint32_t d = bayer2x2_q16(x, y);
                            uint32_t r5 = (er * f + d) >> 16;
                            uint32_t g6 = (eg * f + d) >> 16;
                            uint32_t b5 = (eb * f + d) >> 16;
                            out_row[x] = rgb565_pack565(r5, g6, b5);
                        }
                    }
                }
            }

            if (right_w > 0) {
                int col_a = right_x0 - 1;
                int col_b = (fit_w >= 2) ? (right_x0 - 2) : col_a;
                int y_min = off_y;
                int y_max = off_y + fit_h - 1;

                for (int y = 0; y < dh; y++) {
                    int cy = (y < y_min) ? y_min : ((y > y_max) ? y_max : y);
                    int ky0 = cy - k_smooth_radius;
                    int ky1 = cy + k_smooth_radius;
                    if (ky0 < y_min) ky0 = y_min;
                    if (ky1 > y_max) ky1 = y_max;

                    uint32_t sr = 0, sg = 0, sb = 0, cnt = 0;
                    for (int ky = ky0; ky <= ky1; ky++) {
                        const uint16_t *srow = dst + (size_t)ky * (size_t)dw;
                        uint32_t r, g, b;
                        rgb565_unpack(srow[col_a], &r, &g, &b);
                        sr += r; sg += g; sb += b; cnt++;
                        if (col_b != col_a) {
                            rgb565_unpack(srow[col_b], &r, &g, &b);
                            sr += r; sg += g; sb += b; cnt++;
                        }
                    }
                    edge_r[y] = (uint16_t)((sr * 256U + (cnt >> 1)) / cnt);
                    edge_g[y] = (uint16_t)((sg * 256U + (cnt >> 1)) / cnt);
                    edge_b[y] = (uint16_t)((sb * 256U + (cnt >> 1)) / cnt);
                }

                for (int y = 0; y < dh; y++) {
                    if ((y & 0x3F) == 0x3F) {
                        taskYIELD();
                    }
                    uint16_t *out_row = dst + (size_t)y * (size_t)dw;
                    uint32_t er = edge_r[y];
                    uint32_t eg = edge_g[y];
                    uint32_t eb = edge_b[y];
                    for (int x = right_x0; x < dw; x++) {
                        uint32_t dist = (uint32_t)(dw - 1 - x);
                        uint32_t u = (dist * 256U) / (uint32_t)right_w;
                        uint32_t f = edge_fade_curve(u);
                        if (f == 0U) {
                            out_row[x] = 0;
                        } else {
                            uint32_t d = bayer2x2_q16(x, y);
                            uint32_t r5 = (er * f + d) >> 16;
                            uint32_t g6 = (eg * f + d) >> 16;
                            uint32_t b5 = (eb * f + d) >> 16;
                            out_row[x] = rgb565_pack565(r5, g6, b5);
                        }
                    }
                }
            }

            free(strip);
        }
    }
}

/* Short-side Aspect-Fit (Contain) with Q16.16 bilinear scaling + edge-to-black margin fade */
static void scale_aspect_fit_bilinear(const uint16_t *src, int sw, int sh,
                                      uint16_t *dst, int dw, int dh,
                                      int *out_fit_w, int *out_fit_h)
{
    int fit_w = dw;
    int fit_h = dh;
    if ((int64_t)sw * dh >= (int64_t)dw * sh) {
        fit_w = dw;
        fit_h = (int)(((int64_t)sh * dw + (sw / 2)) / sw);
        if (fit_h < 1) fit_h = 1;
        if (fit_h > dh) fit_h = dh;
    } else {
        fit_h = dh;
        fit_w = (int)(((int64_t)sw * dh + (sh / 2)) / sh);
        if (fit_w < 1) fit_w = 1;
        if (fit_w > dw) fit_w = dw;
    }

    int off_x = (dw - fit_w) / 2;
    int off_y = (dh - fit_h) / 2;

    if (sw == fit_w && sh == fit_h) {
        /* Exact 1:1 copy into centered rect */
        for (int y = 0; y < fit_h; y++) {
            memcpy(dst + (size_t)(off_y + y) * (size_t)dw + off_x,
                   src + (size_t)y * (size_t)sw,
                   (size_t)fit_w * sizeof(uint16_t));
        }
    } else {
        uint32_t step_x = (fit_w > 1) ? (uint32_t)(((uint64_t)(sw - 1) << 16) / (uint32_t)(fit_w - 1)) : 0;
        uint32_t step_y = (fit_h > 1) ? (uint32_t)(((uint64_t)(sh - 1) << 16) / (uint32_t)(fit_h - 1)) : 0;

        for (int y = 0; y < fit_h; y++) {
            if ((y & 0x3F) == 0x3F) {
                taskYIELD();
            }
            uint32_t fy = (uint32_t)y * step_y;
            int iy0 = (int)(fy >> 16);
            int iy1 = (iy0 + 1 < sh) ? (iy0 + 1) : (sh - 1);
            uint32_t wy = (fy & 0xFFFFU) >> 8; /* 0..255 */
            uint32_t iwy = 256U - wy;

            const uint16_t *row0 = src + (size_t)iy0 * (size_t)sw;
            const uint16_t *row1 = src + (size_t)iy1 * (size_t)sw;
            uint16_t *out_row = dst + (size_t)(off_y + y) * (size_t)dw + off_x;

            uint32_t fx = 0;
            for (int x = 0; x < fit_w; x++, fx += step_x) {
                int ix0 = (int)(fx >> 16);
                int ix1 = (ix0 + 1 < sw) ? (ix0 + 1) : (sw - 1);
                uint32_t wx = (fx & 0xFFFFU) >> 8; /* 0..255 */
                uint32_t iwx = 256U - wx;

                uint32_t r00, g00, b00, r10, g10, b10, r01, g01, b01, r11, g11, b11;
                rgb565_unpack(row0[ix0], &r00, &g00, &b00);
                rgb565_unpack(row0[ix1], &r10, &g10, &b10);
                rgb565_unpack(row1[ix0], &r01, &g01, &b01);
                rgb565_unpack(row1[ix1], &r11, &g11, &b11);

                uint32_t w00 = iwx * iwy;
                uint32_t w10 = wx * iwy;
                uint32_t w01 = iwx * wy;
                uint32_t w11 = wx * wy;

                uint32_t r = (r00 * w00 + r10 * w10 + r01 * w01 + r11 * w11 + 32768U) >> 16;
                uint32_t g = (g00 * w00 + g10 * w10 + g01 * w01 + g11 * w11 + 32768U) >> 16;
                uint32_t b = (b00 * w00 + b10 * w10 + b01 * w01 + b11 * w11 + 32768U) >> 16;
                out_row[x] = rgb565_pack565(r, g, b);
            }
        }
    }

    fill_aspect_fit_edge_gradients(dst, dw, dh, off_x, off_y, fit_w, fit_h);

    if (out_fit_w) *out_fit_w = fit_w;
    if (out_fit_h) *out_fit_h = fit_h;
}

static bool decode_jpeg_aspect_fit(const uint8_t *jpeg_data, size_t jpeg_size,
                                   uint32_t req_id, uint16_t *dst_buf, int dst_w, int dst_h)
{
    /* Validate JPEG SOI marker */
    if (!jpeg_data || jpeg_size < 4 || jpeg_data[0] != 0xFF || jpeg_data[1] != 0xD8) {
        return false;
    }

    void *work = art_psram_alloc(ART_TJPGD_WORK_BYTES);
    if (!work) return false;

    jpeg_ctx_t ctx = {
        .jpeg = jpeg_data,
        .size = jpeg_size,
        .pos = 0,
        .req_id = req_id,
        .out_buf = NULL,
        .out_w = 0,
        .out_h = 0,
        .aborted = false,
    };

    JDEC jdec;
    JRESULT res = jd_prepare(&jdec, tjpgd_in_func, work, ART_TJPGD_WORK_BYTES, &ctx);
    if (res != JDR_OK || jdec.width == 0 || jdec.height == 0 ||
        jdec.width > 4096 || jdec.height > 4096) {
        ESP_LOGW(TAG, "jd_prepare failed: res=%d (%ux%u)", res, jdec.width, jdec.height);
        free(work);
        return false;
    }

    /* Auto-select prescale (1/2, 1/4, 1/8) for oversized JPEGs (>640px) so PSRAM scratch stays bounded */
    BYTE scale = 0;
    while (scale < 3 &&
           ((jdec.width >> scale) > ART_MAX_DECODED_DIM ||
            (jdec.height >> scale) > ART_MAX_DECODED_DIM)) {
        scale++;
    }

    int dec_w = (int)(jdec.width >> scale);
    int dec_h = (int)(jdec.height >> scale);
    if (dec_w <= 0 || dec_h <= 0 || dec_w > ART_MAX_DECODED_DIM || dec_h > ART_MAX_DECODED_DIM) {
        ESP_LOGW(TAG, "JPEG dims out of bounds after scale=%u (%dx%d)", scale, dec_w, dec_h);
        free(work);
        return false;
    }

    /* Decode into temporary PSRAM RGB565 buffer then short-side aspect-fit + edge-to-black fade */
    uint16_t *decoded = art_psram_alloc((size_t)dec_w * (size_t)dec_h * sizeof(uint16_t));
    if (!decoded) {
        free(work);
        return false;
    }
    ctx.out_buf = decoded;
    ctx.out_w = dec_w;
    ctx.out_h = dec_h;

    res = jd_decomp(&jdec, tjpgd_out_func, scale);
    free(work);

    if (res == JDR_OK && !ctx.aborted && !is_req_superseded(req_id)) {
        int fit_w = 0, fit_h = 0;
        scale_aspect_fit_bilinear(decoded, dec_w, dec_h, dst_buf, dst_w, dst_h, &fit_w, &fit_h);
        ESP_LOGI(TAG, "Decoded JPEG %ux%u (scale=%u -> %dx%d) -> aspect-fit %dx%d in %dx%d",
                 jdec.width, jdec.height, scale, dec_w, dec_h, fit_w, fit_h, dst_w, dst_h);
        free(decoded);
        return true;
    }

    free(decoded);
    return false;
}

static bool download_and_decode_url(const char *url, uint32_t req_id,
                                    uint16_t *dst_buf, int dst_w, int dst_h)
{
    uint8_t *img_buf = art_psram_alloc(ART_HTTP_MAX_IMG_BYTES);
    if (!img_buf) return false;

    size_t img_len = 0;
    int status = -1;
    esp_err_t err = http_get_to_buf(url, req_id, img_buf, ART_HTTP_MAX_IMG_BYTES, &img_len, &status);
    bool ok = false;
    if (err == ESP_OK && img_len >= 4) {
        ok = decode_jpeg_aspect_fit(img_buf, img_len, req_id, dst_buf, dst_w, dst_h);
    }
    free(img_buf);
    return ok;
}

/* -------------------------------------------------------------------------
 * LRU Cache & Double-Buffer Publish
 * ------------------------------------------------------------------------- */

static void cache_invalidate_all(void)
{
    for (int i = 0; i < ART_CACHE_SLOTS; i++) {
        s_cache[i].valid = false;
        s_cache[i].key_hash = 0;
    }
}

static int cache_lookup(uint64_t key_hash, int w, int h)
{
    for (int i = 0; i < ART_CACHE_SLOTS; i++) {
        if (s_cache[i].valid && s_cache[i].key_hash == key_hash &&
            s_cache[i].w == w && s_cache[i].h == h) {
            s_cache[i].lru_tick = ++s_lru_clock;
            return i;
        }
    }
    return -1;
}

static void cache_store(uint64_t key_hash, int w, int h, bool has_art, const uint16_t *pixels)
{
    int victim = 0;
    uint32_t oldest = UINT32_MAX;
    for (int i = 0; i < ART_CACHE_SLOTS; i++) {
        if (!s_cache[i].valid) {
            victim = i;
            break;
        }
        if (s_cache[i].lru_tick < oldest) {
            oldest = s_cache[i].lru_tick;
            victim = i;
        }
    }

    size_t bytes = (size_t)w * (size_t)h * sizeof(uint16_t);
    if (bytes > ARTWORK_BUF_BYTES) bytes = ARTWORK_BUF_BYTES;
    memcpy(s_cache[victim].pixels, pixels, bytes);
    s_cache[victim].key_hash = key_hash;
    s_cache[victim].w = w;
    s_cache[victim].h = h;
    s_cache[victim].has_art = has_art;
    s_cache[victim].valid = true;
    s_cache[victim].lru_tick = ++s_lru_clock;
}

static void publish_back_buffer(int back_idx, int w, int h, bool has_art)
{
    xSemaphoreTake(s_buf_mutex, portMAX_DELAY);
    s_front_idx = back_idx;
    s_front_w = w;
    s_front_h = h;
    s_front_has_art = has_art;
    s_art_version++;
    xSemaphoreGive(s_buf_mutex);
}

/* -------------------------------------------------------------------------
 * Artwork Worker Task (Core 0, Prio 2)
 * ------------------------------------------------------------------------- */

static void artwork_task(void *arg)
{
    (void)arg;
    art_req_t req;

    while (1) {
        if (xQueueReceive(s_mailbox, &req, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        /* 400ms debounce for track changes (skip for immediate clear / rotation) */
        if (!req.immediate && !req.is_clear) {
            art_req_t newer;
            while (xQueueReceive(s_mailbox, &newer, pdMS_TO_TICKS(ART_DEBOUNCE_MS)) == pdTRUE) {
                req = newer;
                if (req.immediate || req.is_clear) {
                    break;
                }
            }
        }

        if (is_req_superseded(req.req_id)) {
            continue;
        }

        /* Grab target dimensions & check orientation-change cache invalidation */
        int w = 320;
        int h = 480;
        bool need_inv = false;
        xSemaphoreTake(s_ctrl_mutex, portMAX_DELAY);
        w = s_target_w;
        h = s_target_h;
        need_inv = s_cache_invalidated;
        s_cache_invalidated = false;
        xSemaphoreGive(s_ctrl_mutex);

        if (need_inv) {
            cache_invalidate_all();
        }

        /* Choose inactive back buffer */
        xSemaphoreTake(s_buf_mutex, portMAX_DELAY);
        int back_idx = 1 - s_front_idx;
        xSemaphoreGive(s_buf_mutex);
        uint16_t *dst = s_out_bufs[back_idx];

        if (req.is_clear ||
            (req.artist[0] == '\0' && req.title[0] == '\0' && req.album_art_uri[0] == '\0')) {
            render_gradient_bg(dst, w, h, 0, true);
            if (!is_req_superseded(req.req_id)) {
                publish_back_buffer(back_idx, w, h, false);
            }
            continue;
        }

        uint64_t key_hash = compute_track_hash(req.artist, req.title, req.album_art_uri, w, h);

        /* 1. Check 4-slot PSRAM LRU cache */
        int hit = cache_lookup(key_hash, w, h);
        if (hit >= 0) {
            size_t bytes = (size_t)w * (size_t)h * sizeof(uint16_t);
            memcpy(dst, s_cache[hit].pixels, bytes);
            if (!is_req_superseded(req.req_id)) {
                publish_back_buffer(back_idx, w, h, s_cache[hit].has_art);
                xSemaphoreTake(s_ctrl_mutex, portMAX_DELAY);
                s_stat_hits++;
                xSemaphoreGive(s_ctrl_mutex);
                ESP_LOGI(TAG, "Artwork LRU cache hit (%dx%d): '%s - %s'",
                         w, h, req.artist, req.title);
            }
            continue;
        }

        /* 2. Fetch waterfall (iTunes -> Deezer -> Sonos albumArtURI -> gradient) */
        xSemaphoreTake(s_ctrl_mutex, portMAX_DELAY);
        s_stat_fetches++;
        xSemaphoreGive(s_ctrl_mutex);

        bool got_art = false;
        bool wifi_up = wifi_mgr_is_connected();

        if (wifi_up && (req.artist[0] != '\0' || req.title[0] != '\0')) {
            char img_url[512] = {0};

            /* Source 1: Apple iTunes Search API */
            if (!got_art && !is_req_superseded(req.req_id)) {
                if (fetch_itunes_art_url(req.artist, req.title, req.req_id, img_url, sizeof(img_url))) {
                    got_art = download_and_decode_url(img_url, req.req_id, dst, w, h);
                    if (got_art) {
                        ESP_LOGI(TAG, "Artwork loaded via iTunes: '%s - %s'", req.artist, req.title);
                    }
                }
            }

            /* Source 2: Deezer Public Search API */
            if (!got_art && !is_req_superseded(req.req_id)) {
                img_url[0] = '\0';
                if (fetch_deezer_art_url(req.artist, req.title, req.req_id, img_url, sizeof(img_url))) {
                    got_art = download_and_decode_url(img_url, req.req_id, dst, w, h);
                    if (got_art) {
                        ESP_LOGI(TAG, "Artwork loaded via Deezer: '%s - %s'", req.artist, req.title);
                    }
                }
            }
        }

        /* Source 3: Sonos local albumArtURI fallback */
        if (!got_art && wifi_up && req.album_art_uri[0] != '\0' && !is_req_superseded(req.req_id)) {
            got_art = download_and_decode_url(req.album_art_uri, req.req_id, dst, w, h);
            if (got_art) {
                ESP_LOGI(TAG, "Artwork loaded via Sonos albumArtURI");
            }
        }

        if (is_req_superseded(req.req_id)) {
            continue;
        }

        /* Source 4: Deterministic rich gradient fallback */
        if (!got_art) {
            xSemaphoreTake(s_ctrl_mutex, portMAX_DELAY);
            s_stat_errors++;
            xSemaphoreGive(s_ctrl_mutex);
            render_gradient_bg(dst, w, h, key_hash, false);
            ESP_LOGI(TAG, "Artwork fallback gradient rendered for '%s - %s'", req.artist, req.title);
        }

        if (!is_req_superseded(req.req_id)) {
            /* Cache real covers (and non-offline fallbacks only if art was found, so offline tracks retry when online) */
            if (got_art) {
                cache_store(key_hash, w, h, true, dst);
            }
            publish_back_buffer(back_idx, w, h, got_art);
        }
    }
}

/* -------------------------------------------------------------------------
 * Public API
 * ------------------------------------------------------------------------- */

esp_err_t artwork_mgr_init(int width, int height)
{
    if (s_task != NULL) {
        return ESP_OK;
    }

    clamp_dims(&width, &height);
    s_target_w = width;
    s_target_h = height;
    s_front_w = width;
    s_front_h = height;

    s_ctrl_mutex = xSemaphoreCreateMutex();
    s_buf_mutex = xSemaphoreCreateMutex();
    s_mailbox = xQueueCreate(1, sizeof(art_req_t));
    if (!s_ctrl_mutex || !s_buf_mutex || !s_mailbox) {
        return ESP_ERR_NO_MEM;
    }

    for (int i = 0; i < 2; i++) {
        s_out_bufs[i] = art_psram_alloc(ARTWORK_BUF_BYTES);
        if (!s_out_bufs[i]) {
            ESP_LOGE(TAG, "Failed to allocate PSRAM output buffer %d", i);
            return ESP_ERR_NO_MEM;
        }
    }

    for (int i = 0; i < ART_CACHE_SLOTS; i++) {
        memset(&s_cache[i], 0, sizeof(s_cache[i]));
        s_cache[i].pixels = art_psram_alloc(ARTWORK_BUF_BYTES);
        if (!s_cache[i].pixels) {
            ESP_LOGE(TAG, "Failed to allocate PSRAM cache slot %d", i);
            return ESP_ERR_NO_MEM;
        }
    }

    render_gradient_bg(s_out_bufs[0], width, height, 0, true);
    s_front_idx = 0;
    s_front_has_art = false;
    s_art_version = 1;

    BaseType_t ret = xTaskCreatePinnedToCore(artwork_task,
                                             "artwork_task",
                                             ART_TASK_STACK_BYTES,
                                             NULL,
                                             ART_TASK_PRIO,
                                             &s_task,
                                             0);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create artwork_task");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Artwork manager initialized (%dx%d, 4-slot PSRAM LRU)", width, height);
    return ESP_OK;
}

void artwork_mgr_request(const char *artist, const char *title,
                         const char *album, const char *album_art_uri)
{
    if (!s_ctrl_mutex || !s_mailbox) return;

    art_req_t req;
    memset(&req, 0, sizeof(req));
    if (artist)        snprintf(req.artist, sizeof(req.artist), "%s", artist);
    if (title)         snprintf(req.title, sizeof(req.title), "%s", title);
    if (album)         snprintf(req.album, sizeof(req.album), "%s", album);
    if (album_art_uri) snprintf(req.album_art_uri, sizeof(req.album_art_uri), "%s", album_art_uri);
    req.is_clear = false;
    req.immediate = false;

    xSemaphoreTake(s_ctrl_mutex, portMAX_DELAY);
    req.req_id = ++s_latest_req_id;
    s_last_req = req;
    s_has_last_req = true;
    xSemaphoreGive(s_ctrl_mutex);

    xQueueOverwrite(s_mailbox, &req);
}

void artwork_mgr_set_target_size(int width, int height)
{
    if (!s_ctrl_mutex || !s_mailbox) return;

    clamp_dims(&width, &height);

    art_req_t req;
    memset(&req, 0, sizeof(req));
    bool changed = false;

    xSemaphoreTake(s_ctrl_mutex, portMAX_DELAY);
    if (width != s_target_w || height != s_target_h) {
        s_target_w = width;
        s_target_h = height;
        s_cache_invalidated = true;
        changed = true;
        if (s_has_last_req) {
            req = s_last_req;
            req.req_id = ++s_latest_req_id;
            req.immediate = true;
            s_last_req = req;
        } else {
            req.req_id = ++s_latest_req_id;
            req.is_clear = true;
            req.immediate = true;
        }
    }
    xSemaphoreGive(s_ctrl_mutex);

    if (changed) {
        ESP_LOGI(TAG, "Artwork target size changed -> %dx%d (LRU cache invalidated)", width, height);
        xQueueOverwrite(s_mailbox, &req);
    }
}

void artwork_mgr_clear(void)
{
    if (!s_ctrl_mutex || !s_mailbox) return;

    art_req_t req;
    memset(&req, 0, sizeof(req));
    req.is_clear = true;
    req.immediate = true;

    xSemaphoreTake(s_ctrl_mutex, portMAX_DELAY);
    req.req_id = ++s_latest_req_id;
    s_has_last_req = false;
    xSemaphoreGive(s_ctrl_mutex);

    xQueueOverwrite(s_mailbox, &req);
}

uint32_t artwork_mgr_get_version(void)
{
    if (!s_buf_mutex) return 0;
    xSemaphoreTake(s_buf_mutex, portMAX_DELAY);
    uint32_t v = s_art_version;
    xSemaphoreGive(s_buf_mutex);
    return v;
}

bool artwork_mgr_lock_buffer(const uint16_t **out_pixels, int *out_w, int *out_h,
                             bool *out_has_art, uint32_t *out_ver)
{
    if (!s_buf_mutex || !s_out_bufs[0]) {
        return false;
    }
    xSemaphoreTake(s_buf_mutex, portMAX_DELAY);
    if (out_pixels)  *out_pixels  = s_out_bufs[s_front_idx];
    if (out_w)       *out_w       = s_front_w;
    if (out_h)       *out_h       = s_front_h;
    if (out_has_art) *out_has_art = s_front_has_art;
    if (out_ver)     *out_ver     = s_art_version;
    return true;
}

void artwork_mgr_unlock_buffer(void)
{
    if (s_buf_mutex) {
        xSemaphoreGive(s_buf_mutex);
    }
}

void artwork_mgr_get_stats(uint32_t *out_hits, uint32_t *out_fetches, uint32_t *out_errors)
{
    if (!s_ctrl_mutex) {
        if (out_hits) *out_hits = 0;
        if (out_fetches) *out_fetches = 0;
        if (out_errors) *out_errors = 0;
        return;
    }
    xSemaphoreTake(s_ctrl_mutex, portMAX_DELAY);
    if (out_hits)    *out_hits    = s_stat_hits;
    if (out_fetches) *out_fetches = s_stat_fetches;
    if (out_errors)  *out_errors  = s_stat_errors;
    xSemaphoreGive(s_ctrl_mutex);
}
