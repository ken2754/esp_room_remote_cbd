#include "lv_jp_font.h"

#include <stdint.h>
#include <string.h>
#include "esp_log.h"
#include "esp_partition.h"

static const char *TAG = "lv_jp_font";

#define EPDF_MAGIC          "EPDF"
#define EPDF_VERSION_V2     2
#define EPDF_MAX_FONTS      3

typedef struct __attribute__((packed)) {
    char     magic[4];
    uint16_t version;
    uint16_t font_count;
} epdf_header_t;

typedef struct __attribute__((packed)) {
    char     name[16];
    uint8_t  line_height;
    uint8_t  base_line;
    uint8_t  bpp;
    uint8_t  reserved;
    uint32_t glyph_count;
    uint32_t glyphs_offset;
    uint32_t bitmap_offset;
    uint32_t bitmap_size;
} epdf_font_entry_t;

typedef struct __attribute__((packed)) {
    uint32_t codepoint;
    uint32_t bitmap_offset;
    uint8_t  box_w;
    uint8_t  box_h;
    int8_t   ofs_x;
    int8_t   ofs_y;
    uint8_t  adv_w;
    uint8_t  stride;
    uint8_t  reserved[2];
} epdf_glyph_t;

typedef struct {
    const epdf_glyph_t *glyphs;
    uint32_t            glyph_count;
    const uint8_t      *bitmap_base;
    uint32_t            bitmap_size;
    bool                valid;
} epdf_font_dsc_t;

static const uint8_t s_opa4_table[16] = {
    0, 17, 34, 51, 68, 85, 102, 119,
    136, 153, 170, 187, 204, 221, 238, 255
};

static esp_partition_mmap_handle_t s_mmap_handle = 0;
static const uint8_t *s_mmap_base = NULL;
static size_t s_mmap_size = 0;

static epdf_font_dsc_t s_dsc_16;
static epdf_font_dsc_t s_dsc_20;
static epdf_font_dsc_t s_dsc_26;

static lv_font_t s_font_16;
static lv_font_t s_font_20;
static lv_font_t s_font_26;

static bool s_initialized = false;

static int32_t find_glyph_index(const epdf_font_dsc_t *fdsc, uint32_t codepoint)
{
    if (!fdsc || !fdsc->valid || fdsc->glyph_count == 0) {
        return -1;
    }

    uint32_t lo = 0;
    uint32_t hi = fdsc->glyph_count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        uint32_t cp = fdsc->glyphs[mid].codepoint;
        if (cp == codepoint) {
            return (int32_t)mid;
        }
        if (cp < codepoint) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return -1;
}

#define GID_FALLBACK_20_BIT 0x80000000U

static bool epdf_get_glyph_dsc(const lv_font_t *font, lv_font_glyph_dsc_t *dsc_out,
                               uint32_t letter, uint32_t letter_next)
{
    (void)letter_next;
    if (!font || !dsc_out) {
        return false;
    }

    const epdf_font_dsc_t *fdsc = (const epdf_font_dsc_t *)font->dsc;
    if (!fdsc || !fdsc->valid) {
        return false;
    }

    bool is_tab = (letter == '\t');
    uint32_t query = is_tab ? ' ' : letter;

    uint32_t gid_flags = 0;
    int32_t idx = find_glyph_index(fdsc, query);
    if (idx < 0 && font == &s_font_26 && s_dsc_20.valid &&
        !(query >= 0xE000U && query <= 0xF8FFU)) {
        /* Rare JIS Level 2 kanji in 26px bold falls back cleanly to 20px full JIS set */
        idx = find_glyph_index(&s_dsc_20, query);
        if (idx >= 0) {
            fdsc = &s_dsc_20;
            gid_flags = GID_FALLBACK_20_BIT;
        }
    }
    if (idx < 0) {
        return false;
    }

    const epdf_glyph_t *g = &fdsc->glyphs[idx];
    dsc_out->adv_w = is_tab ? (uint16_t)(g->adv_w * 2U) : (uint16_t)g->adv_w;
    dsc_out->box_w = g->box_w;
    dsc_out->box_h = g->box_h;
    dsc_out->ofs_x = g->ofs_x;
    dsc_out->ofs_y = g->ofs_y;
    dsc_out->stride = g->stride;
    dsc_out->format = LV_FONT_GLYPH_FORMAT_A4;
    dsc_out->gid.index = gid_flags | ((uint32_t)idx + 1U);
    dsc_out->is_placeholder = 0;
    return true;
}

static const void *epdf_get_glyph_bitmap(lv_font_glyph_dsc_t *g_dsc, lv_draw_buf_t *draw_buf)
{
    if (!g_dsc || !g_dsc->resolved_font || g_dsc->gid.index == 0) {
        return NULL;
    }

    bool use_fb20 = (g_dsc->gid.index & GID_FALLBACK_20_BIT) != 0;
    uint32_t raw_gid = g_dsc->gid.index & ~GID_FALLBACK_20_BIT;
    if (raw_gid == 0) {
        return NULL;
    }

    const epdf_font_dsc_t *fdsc = use_fb20
        ? &s_dsc_20
        : (const epdf_font_dsc_t *)g_dsc->resolved_font->dsc;
    uint32_t idx = raw_gid - 1U;
    if (!fdsc || !fdsc->valid || idx >= fdsc->glyph_count) {
        return NULL;
    }

    const epdf_glyph_t *g = &fdsc->glyphs[idx];
    if (g->box_w == 0 || g->box_h == 0 || g->stride == 0) {
        return NULL;
    }

    uint32_t req_bytes = (uint32_t)g->stride * (uint32_t)g->box_h;
    if (g->bitmap_offset + req_bytes > fdsc->bitmap_size) {
        return NULL;
    }

    const uint8_t *src = fdsc->bitmap_base + g->bitmap_offset;

    if (g_dsc->req_raw_bitmap) {
        return src;
    }

    if (!draw_buf || !draw_buf->data) {
        return NULL;
    }

    uint8_t *dst_row = (uint8_t *)draw_buf->data;
    uint32_t stride_out = lv_draw_buf_width_to_stride(g->box_w, LV_COLOR_FORMAT_A8);

    for (uint16_t y = 0; y < g->box_h; y++) {
        const uint8_t *src_row = src + (uint32_t)y * g->stride;
        uint16_t x = 0;
        for (; x + 1 < g->box_w; x += 2) {
            uint8_t packed = src_row[x >> 1];
            dst_row[x]     = s_opa4_table[packed >> 4];
            dst_row[x + 1] = s_opa4_table[packed & 0x0F];
        }
        if (x < g->box_w) {
            uint8_t packed = src_row[x >> 1];
            dst_row[x] = s_opa4_table[packed >> 4];
        }
        dst_row += stride_out;
    }

    lv_draw_buf_flush_cache(draw_buf, NULL);
    return draw_buf;
}

static void init_lv_font_slot(lv_font_t *font, epdf_font_dsc_t *dsc,
                              const epdf_font_entry_t *entry,
                              const lv_font_t *fallback)
{
    dsc->glyphs = (const epdf_glyph_t *)(s_mmap_base + entry->glyphs_offset);
    dsc->glyph_count = entry->glyph_count;
    dsc->bitmap_base = s_mmap_base + entry->bitmap_offset;
    dsc->bitmap_size = entry->bitmap_size;
    dsc->valid = true;

    memset(font, 0, sizeof(*font));
    font->get_glyph_dsc = epdf_get_glyph_dsc;
    font->get_glyph_bitmap = epdf_get_glyph_bitmap;
    font->release_glyph = NULL;
    font->line_height = entry->line_height;
    font->base_line = entry->base_line;
    font->subpx = LV_FONT_SUBPX_NONE;
    font->kerning = LV_FONT_KERNING_NONE;
    font->static_bitmap = 1;
    font->underline_position = -2;
    font->underline_thickness = 1;
    font->dsc = dsc;
    font->fallback = fallback;
}

esp_err_t lv_jp_font_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    memset(&s_dsc_16, 0, sizeof(s_dsc_16));
    memset(&s_dsc_20, 0, sizeof(s_dsc_20));
    memset(&s_dsc_26, 0, sizeof(s_dsc_26));

    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, 0x40, "fonts");
    if (!part) {
        ESP_LOGW(TAG, "'fonts' partition not found; falling back to Montserrat");
        return ESP_ERR_NOT_FOUND;
    }

    const void *mapped_ptr = NULL;
    esp_err_t err = esp_partition_mmap(part, 0, part->size,
                                       ESP_PARTITION_MMAP_DATA,
                                       &mapped_ptr, &s_mmap_handle);
    if (err != ESP_OK || !mapped_ptr) {
        ESP_LOGE(TAG, "esp_partition_mmap('fonts') failed: %s", esp_err_to_name(err));
        return err;
    }

    s_mmap_base = (const uint8_t *)mapped_ptr;
    s_mmap_size = part->size;

    if (s_mmap_size < sizeof(epdf_header_t)) {
        ESP_LOGW(TAG, "'fonts' partition too small");
        return ESP_ERR_INVALID_SIZE;
    }

    const epdf_header_t *hdr = (const epdf_header_t *)s_mmap_base;
    if (memcmp(hdr->magic, EPDF_MAGIC, 4) != 0 || hdr->version != EPDF_VERSION_V2 ||
        hdr->font_count == 0 || hdr->font_count > 16) {
        ESP_LOGW(TAG, "No valid EPDF v2 font pack in 'fonts' partition (magic=%.4s ver=%u count=%u); using Montserrat fallback",
                 hdr->magic, hdr->version, hdr->font_count);
        return ESP_ERR_NOT_FOUND;
    }

    size_t table_end = sizeof(epdf_header_t) + (size_t)hdr->font_count * sizeof(epdf_font_entry_t);
    if (table_end > s_mmap_size) {
        ESP_LOGE(TAG, "EPDF v2 header table out of bounds");
        return ESP_ERR_INVALID_SIZE;
    }

    const epdf_font_entry_t *entries = (const epdf_font_entry_t *)(s_mmap_base + sizeof(epdf_header_t));
    int loaded = 0;

    for (uint16_t i = 0; i < hdr->font_count; i++) {
        const epdf_font_entry_t *e = &entries[i];
        size_t g_end = (size_t)e->glyphs_offset + (size_t)e->glyph_count * sizeof(epdf_glyph_t);
        size_t b_end = (size_t)e->bitmap_offset + (size_t)e->bitmap_size;
        if (e->bpp != 4 || g_end > s_mmap_size || b_end > s_mmap_size) {
            ESP_LOGW(TAG, "Skipping invalid EPDF entry %.15s (bpp=%u)", e->name, e->bpp);
            continue;
        }

        if (strncmp(e->name, "jp_16_reg", 16) == 0) {
            init_lv_font_slot(&s_font_16, &s_dsc_16, e, &lv_font_montserrat_16);
            loaded++;
        } else if (strncmp(e->name, "jp_20_reg", 16) == 0) {
            init_lv_font_slot(&s_font_20, &s_dsc_20, e, &lv_font_montserrat_20);
            loaded++;
        } else if (strncmp(e->name, "jp_26_bold", 16) == 0) {
            init_lv_font_slot(&s_font_26, &s_dsc_26, e, &lv_font_montserrat_24);
            loaded++;
        }

        ESP_LOGI(TAG, "Loaded EPDF v2 font '%s': %lu glyphs, line_h=%u, base=%u, bitmap=%lu B",
                 e->name, (unsigned long)e->glyph_count, e->line_height, e->base_line,
                 (unsigned long)e->bitmap_size);
    }

    if (loaded == 0) {
        ESP_LOGW(TAG, "No matching JP font entries found in EPDF v2 pack");
        return ESP_ERR_NOT_FOUND;
    }

    s_initialized = true;
    return ESP_OK;
}

const lv_font_t *lv_jp_font_16(void)
{
    return s_dsc_16.valid ? &s_font_16 : &lv_font_montserrat_16;
}

const lv_font_t *lv_jp_font_20(void)
{
    return s_dsc_20.valid ? &s_font_20 : &lv_font_montserrat_20;
}

const lv_font_t *lv_jp_font_26_bold(void)
{
    return s_dsc_26.valid ? &s_font_26 : &lv_font_montserrat_24;
}
