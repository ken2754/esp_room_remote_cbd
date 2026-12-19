#include "sonos_xml.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* Encode a Unicode codepoint as UTF-8. Returns bytes written (0 if insufficient space or invalid). */
static size_t encode_utf8(uint32_t cp, char *dst, size_t avail)
{
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        return 0;
    }
    if (cp < 0x80) {
        if (avail < 1) return 0;
        dst[0] = (char)cp;
        return 1;
    } else if (cp < 0x800) {
        if (avail < 2) return 0;
        dst[0] = (char)(0xC0 | (cp >> 6));
        dst[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    } else if (cp < 0x10000) {
        if (avail < 3) return 0;
        dst[0] = (char)(0xE0 | (cp >> 12));
        dst[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        dst[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    } else {
        if (avail < 4) return 0;
        dst[0] = (char)(0xF0 | (cp >> 18));
        dst[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        dst[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        dst[3] = (char)(0x80 | (cp & 0x3F));
        return 4;
    }
}

size_t sonos_xml_unescape(const char *src, size_t src_len, char *dst, size_t dst_size)
{
    if (!dst || dst_size == 0) {
        return 0;
    }
    if (!src || src_len == 0) {
        dst[0] = '\0';
        return 0;
    }

    size_t i = 0;
    size_t o = 0;
    size_t max_o = dst_size - 1;

    while (i < src_len && o < max_o) {
        if (src[i] == '&') {
            size_t rem = src_len - i;
            if (rem >= 5 && memcmp(src + i, "&amp;", 5) == 0) {
                dst[o++] = '&';
                i += 5;
                continue;
            }
            if (rem >= 4 && memcmp(src + i, "&lt;", 4) == 0) {
                dst[o++] = '<';
                i += 4;
                continue;
            }
            if (rem >= 4 && memcmp(src + i, "&gt;", 4) == 0) {
                dst[o++] = '>';
                i += 4;
                continue;
            }
            if (rem >= 6 && memcmp(src + i, "&quot;", 6) == 0) {
                dst[o++] = '"';
                i += 6;
                continue;
            }
            if (rem >= 6 && memcmp(src + i, "&apos;", 6) == 0) {
                dst[o++] = '\'';
                i += 6;
                continue;
            }
            if (rem >= 4 && src[i + 1] == '#') {
                size_t j = i + 2;
                bool hex = false;
                if (j < src_len && (src[j] == 'x' || src[j] == 'X')) {
                    hex = true;
                    j++;
                }
                size_t num_start = j;
                uint32_t cp = 0;
                bool valid = true;
                while (j < src_len && src[j] != ';' && (j - num_start) < 8) {
                    unsigned char c = (unsigned char)src[j];
                    if (hex) {
                        if (c >= '0' && c <= '9') {
                            cp = (cp << 4) | (uint32_t)(c - '0');
                        } else if (c >= 'a' && c <= 'f') {
                            cp = (cp << 4) | (uint32_t)(c - 'a' + 10);
                        } else if (c >= 'A' && c <= 'F') {
                            cp = (cp << 4) | (uint32_t)(c - 'A' + 10);
                        } else {
                            valid = false;
                            break;
                        }
                    } else {
                        if (c >= '0' && c <= '9') {
                            cp = cp * 10u + (uint32_t)(c - '0');
                        } else {
                            valid = false;
                            break;
                        }
                    }
                    j++;
                }
                if (valid && j > num_start && j < src_len && src[j] == ';') {
                    size_t written = encode_utf8(cp, dst + o, max_o - o);
                    if (written > 0) {
                        o += written;
                        i = j + 1;
                        continue;
                    } else if (cp > 0 && cp <= 0x10FFFF && !(cp >= 0xD800 && cp <= 0xDFFF)) {
                        /* Valid codepoint, but not enough room left in dst */
                        break;
                    }
                }
            }
        }
        dst[o++] = src[i++];
    }

    dst[o] = '\0';
    return o;
}

size_t sonos_xml_escape(const char *src, char *dst, size_t dst_size)
{
    if (!dst || dst_size == 0) {
        return 0;
    }
    if (!src) {
        dst[0] = '\0';
        return 0;
    }

    size_t o = 0;
    size_t max_o = dst_size - 1;
    for (const char *p = src; *p != '\0' && o < max_o; p++) {
        const char *ent = NULL;
        size_t ent_len = 0;
        switch (*p) {
        case '&':  ent = "&amp;";  ent_len = 5; break;
        case '<':  ent = "&lt;";   ent_len = 4; break;
        case '>':  ent = "&gt;";   ent_len = 4; break;
        case '"':  ent = "&quot;"; ent_len = 6; break;
        case '\'': ent = "&apos;"; ent_len = 6; break;
        default: break;
        }
        if (ent) {
            if (o + ent_len > max_o) {
                break;
            }
            memcpy(dst + o, ent, ent_len);
            o += ent_len;
        } else {
            dst[o++] = *p;
        }
    }
    dst[o] = '\0';
    return o;
}

/* Locate the opening <tag ...> and return pointer/length of its inner content. */
static const char *find_tag_content(const char *xml, const char *tag, size_t *out_len)
{
    if (!xml || !tag || !*tag) {
        return NULL;
    }

    size_t tag_len = strlen(tag);
    const char *p = xml;

    while ((p = strchr(p, '<')) != NULL) {
        p++; /* skip '<' */
        if (strncmp(p, tag, tag_len) != 0) {
            continue;
        }
        char after = p[tag_len];
        if (after != '>' && after != '/' && after != ' ' &&
            after != '\t' && after != '\r' && after != '\n') {
            continue;
        }

        /* Advance to the closing '>' of the start tag, respecting quotes */
        const char *q = p + tag_len;
        char in_quote = 0;
        while (*q != '\0') {
            if (in_quote) {
                if (*q == in_quote) {
                    in_quote = 0;
                }
            } else {
                if (*q == '"' || *q == '\'') {
                    in_quote = *q;
                } else if (*q == '>') {
                    break;
                }
            }
            q++;
        }
        if (*q != '>') {
            return NULL;
        }

        /* Self-closing tag <tag .../> */
        if (q > p && *(q - 1) == '/') {
            if (out_len) {
                *out_len = 0;
            }
            return q;
        }

        const char *content_start = q + 1;

        /* Find matching </tag> */
        const char *c = content_start;
        while ((c = strstr(c, "</")) != NULL) {
            const char *name = c + 2;
            if (strncmp(name, tag, tag_len) == 0) {
                const char *end = name + tag_len;
                while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') {
                    end++;
                }
                if (*end == '>') {
                    if (out_len) {
                        *out_len = (size_t)(c - content_start);
                    }
                    return content_start;
                }
            }
            c += 2;
        }
        return NULL;
    }

    return NULL;
}

bool sonos_xml_extract_tag(const char *xml, const char *tag,
                           char *out, size_t out_size, bool unescape)
{
    if (out && out_size > 0) {
        out[0] = '\0';
    }
    if (!xml || !tag) {
        return false;
    }

    size_t len = 0;
    const char *content = find_tag_content(xml, tag, &len);
    if (!content) {
        return false;
    }

    if (out && out_size > 0) {
        if (unescape) {
            sonos_xml_unescape(content, len, out, out_size);
        } else {
            size_t copy_len = (len < out_size - 1) ? len : (out_size - 1);
            memcpy(out, content, copy_len);
            out[copy_len] = '\0';
        }
    }
    return true;
}

bool sonos_xml_parse_int_tag(const char *xml, const char *tag, int *out_val)
{
    if (!xml || !tag || !out_val) {
        return false;
    }
    char buf[32];
    if (!sonos_xml_extract_tag(xml, tag, buf, sizeof(buf), false)) {
        return false;
    }

    char *p = buf;
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    if (*p == '\0') {
        return false;
    }

    char *endptr = NULL;
    long val = strtol(p, &endptr, 10);
    if (endptr == p) {
        return false;
    }
    *out_val = (int)val;
    return true;
}

bool sonos_xml_parse_soap_error(const char *xml, int *out_error_code)
{
    if (!xml || !out_error_code) {
        return false;
    }
    return sonos_xml_parse_int_tag(xml, "errorCode", out_error_code);
}

bool sonos_xml_parse_transport_info(const char *xml, sonos_transport_state_t *out_state)
{
    if (!out_state) {
        return false;
    }
    *out_state = SONOS_STATE_UNKNOWN;
    if (!xml) {
        return false;
    }

    char state_str[32];
    if (!sonos_xml_extract_tag(xml, "CurrentTransportState", state_str, sizeof(state_str), false)) {
        return false;
    }

    if (strcmp(state_str, "PLAYING") == 0) {
        *out_state = SONOS_STATE_PLAYING;
    } else if (strcmp(state_str, "PAUSED_PLAYBACK") == 0) {
        *out_state = SONOS_STATE_PAUSED;
    } else if (strcmp(state_str, "STOPPED") == 0) {
        *out_state = SONOS_STATE_STOPPED;
    } else if (strcmp(state_str, "TRANSITIONING") == 0) {
        *out_state = SONOS_STATE_TRANSITIONING;
    } else {
        *out_state = SONOS_STATE_UNKNOWN;
    }
    return true;
}

static void copy_str_safe(char *dst, size_t dst_sz, const char *src)
{
    if (!dst || dst_sz == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= dst_sz) {
        n = dst_sz - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static bool is_raw_stream_filename(const char *s)
{
    if (!s || s[0] == '\0') {
        return false;
    }
    if (strstr(s, "://") != NULL ||
        strncmp(s, "x-sonos", 7) == 0 ||
        strncmp(s, "x-rincon", 8) == 0) {
        return true;
    }
    if (strchr(s, '?') != NULL && strchr(s, '=') != NULL) {
        return true;
    }

    size_t len = strcspn(s, "?");
    static const char *const exts[] = {
        ".mp3", ".m4a", ".mp4", ".aac", ".m3u8", ".m3u", ".pls",
        ".ts", ".ogg", ".flac", ".wav", ".wma", ".opus", ".asf", ".asx",
        "-aac", "_aac", "-mp3", "_mp3", "-ogg", "_ogg", "-m4a", "_m4a",
        "-flac", "_flac", "-hls", "_hls", "-stream", "_stream"
    };
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
        size_t el = strlen(exts[i]);
        if (len >= el && strncasecmp(s + len - el, exts[i], el) == 0) {
            return true;
        }
    }
    return false;
}

bool sonos_xml_parse_position_info(const char *xml,
                                   char *title, size_t title_sz,
                                   char *artist, size_t artist_sz,
                                   char *album, size_t album_sz,
                                   char *album_art_uri, size_t album_art_uri_sz)
{
    if (title && title_sz > 0)                 title[0] = '\0';
    if (artist && artist_sz > 0)               artist[0] = '\0';
    if (album && album_sz > 0)                 album[0] = '\0';
    if (album_art_uri && album_art_uri_sz > 0) album_art_uri[0] = '\0';

    if (!xml) {
        return false;
    }

    size_t raw_len = 0;
    const char *raw_meta = find_tag_content(xml, "TrackMetaData", &raw_len);
    if (!raw_meta) {
        return false;
    }
    if (raw_len == 0 || (raw_len == 15 && memcmp(raw_meta, "NOT_IMPLEMENTED", 15) == 0)) {
        return true;
    }

    char *didl = malloc(raw_len + 1);
    if (!didl) {
        return false;
    }
    sonos_xml_unescape(raw_meta, raw_len, didl, raw_len + 1);

    char tmp_title[128]   = {0};
    char tmp_artist[96]   = {0};
    char tmp_album[96]    = {0};
    char tmp_art_uri[384] = {0};
    char stream_buf[192]  = {0};

    sonos_xml_extract_tag(didl, "dc:title", tmp_title, sizeof(tmp_title), true);
    if (!sonos_xml_extract_tag(didl, "dc:creator", tmp_artist, sizeof(tmp_artist), true) ||
        tmp_artist[0] == '\0') {
        sonos_xml_extract_tag(didl, "upnp:artist", tmp_artist, sizeof(tmp_artist), true);
    }
    sonos_xml_extract_tag(didl, "upnp:album", tmp_album, sizeof(tmp_album), true);
    sonos_xml_extract_tag(didl, "upnp:albumArtURI", tmp_art_uri, sizeof(tmp_art_uri), true);
    sonos_xml_extract_tag(didl, "r:streamContent", stream_buf, sizeof(stream_buf), true);

    free(didl);

    if (is_raw_stream_filename(tmp_title)) {
        tmp_title[0] = '\0';
    }
    if (is_raw_stream_filename(stream_buf)) {
        stream_buf[0] = '\0';
    }

    /* Handle radio stream r:streamContent fallback (skip Sonos internal ZPSTR_* strings) */
    if (stream_buf[0] != '\0' && strncmp(stream_buf, "ZPSTR_", 6) != 0) {
        const char *sep = strstr(stream_buf, " - ");
        if (sep && tmp_artist[0] == '\0') {
            /* Keep station name in album if album is empty */
            if (tmp_album[0] == '\0' && tmp_title[0] != '\0') {
                copy_str_safe(tmp_album, sizeof(tmp_album), tmp_title);
            }
            size_t art_len = (size_t)(sep - stream_buf);
            if (art_len >= sizeof(tmp_artist)) {
                art_len = sizeof(tmp_artist) - 1;
            }
            memcpy(tmp_artist, stream_buf, art_len);
            tmp_artist[art_len] = '\0';
            copy_str_safe(tmp_title, sizeof(tmp_title), sep + 3);
        } else if (tmp_title[0] == '\0' || strstr(tmp_title, "://") != NULL) {
            copy_str_safe(tmp_title, sizeof(tmp_title), stream_buf);
        } else if (tmp_artist[0] == '\0') {
            copy_str_safe(tmp_artist, sizeof(tmp_artist), stream_buf);
        }
    }

    copy_str_safe(title, title_sz, tmp_title);
    copy_str_safe(artist, artist_sz, tmp_artist);
    copy_str_safe(album, album_sz, tmp_album);
    copy_str_safe(album_art_uri, album_art_uri_sz, tmp_art_uri);
    return true;
}

/* Extract an XML attribute value from within a single tag [tag_start, tag_end). */
static bool extract_attr(const char *tag_start, const char *tag_end,
                         const char *attr_name, char *out, size_t out_sz, bool unescape)
{
    if (out && out_sz > 0) {
        out[0] = '\0';
    }
    size_t name_len = strlen(attr_name);
    const char *p = tag_start;

    while (p < tag_end) {
        /* Skip whitespace */
        while (p < tag_end && isspace((unsigned char)*p)) {
            p++;
        }
        if (p >= tag_end) {
            break;
        }
        /* Match attribute name */
        if ((size_t)(tag_end - p) > name_len &&
            memcmp(p, attr_name, name_len) == 0 &&
            p[name_len] == '=') {
            const char *v = p + name_len + 1;
            if (v < tag_end && (*v == '"' || *v == '\'')) {
                char quote = *v++;
                const char *v_end = v;
                while (v_end < tag_end && *v_end != quote) {
                    v_end++;
                }
                size_t v_len = (size_t)(v_end - v);
                if (out && out_sz > 0) {
                    if (unescape) {
                        sonos_xml_unescape(v, v_len, out, out_sz);
                    } else {
                        size_t n = (v_len < out_sz - 1) ? v_len : (out_sz - 1);
                        memcpy(out, v, n);
                        out[n] = '\0';
                    }
                }
                return true;
            }
        }
        /* Advance past current token / quoted string */
        char in_quote = 0;
        while (p < tag_end) {
            if (in_quote) {
                if (*p == in_quote) {
                    in_quote = 0;
                }
                p++;
            } else if (*p == '"' || *p == '\'') {
                in_quote = *p++;
            } else if (isspace((unsigned char)*p)) {
                break;
            } else {
                p++;
            }
        }
    }
    return false;
}

/* Parse IPv4 address from "http://<ip>:1400/..." */
static bool parse_ip_from_location(const char *loc, char *out_ip, size_t out_sz)
{
    if (!loc || !out_ip || out_sz < 16) {
        return false;
    }
    out_ip[0] = '\0';
    const char *p = strstr(loc, "http://");
    if (!p) {
        return false;
    }
    p += 7;
    const char *end = p;
    while (*end && *end != ':' && *end != '/') {
        end++;
    }
    size_t len = (size_t)(end - p);
    if (len < 7 || len >= out_sz || len >= 16) {
        return false;
    }
    memcpy(out_ip, p, len);
    out_ip[len] = '\0';
    return true;
}

/* Find the closing '>' of an opening tag starting at p, respecting quotes. */
static const char *find_tag_close(const char *p, const char *limit)
{
    char in_quote = 0;
    while (p < limit && *p != '\0') {
        if (in_quote) {
            if (*p == in_quote) {
                in_quote = 0;
            }
        } else {
            if (*p == '"' || *p == '\'') {
                in_quote = *p;
            } else if (*p == '>') {
                return p;
            }
        }
        p++;
    }
    return NULL;
}

static bool member_is_hidden(const char *m_start, const char *m_end)
{
    char val[8];
    if (extract_attr(m_start, m_end, "Invisible", val, sizeof(val), false) &&
        strcmp(val, "1") == 0) {
        return true;
    }
    if (extract_attr(m_start, m_end, "IsZoneBridge", val, sizeof(val), false) &&
        strcmp(val, "1") == 0) {
        return true;
    }
    return false;
}

int sonos_xml_parse_zone_groups(const char *xml, sonos_room_t *rooms, int max_rooms)
{
    if (!xml || !rooms || max_rooms <= 0) {
        return -1;
    }

    char *heap_buf = NULL;
    const char *state_xml = NULL;

    /* SOAP GetZoneGroupState wraps inner XML inside <ZoneGroupState> or <CurrentZoneGroupState> */
    size_t inner_len = 0;
    const char *inner = find_tag_content(xml, "ZoneGroupState", &inner_len);
    if (!inner || inner_len == 0) {
        inner = find_tag_content(xml, "CurrentZoneGroupState", &inner_len);
    }

    if (inner && inner_len > 0) {
        heap_buf = malloc(inner_len + 1);
        if (!heap_buf) {
            return -1;
        }
        sonos_xml_unescape(inner, inner_len, heap_buf, inner_len + 1);
        state_xml = heap_buf;
    } else {
        /* Fallback: caller may have already passed unescaped ZoneGroupState XML */
        state_xml = xml;
    }

    int count = 0;
    const char *p = state_xml;

    while ((p = strstr(p, "<ZoneGroup")) != NULL) {
        char after = p[10];
        if (after != ' ' && after != '\t' && after != '>') {
            p += 10;
            continue;
        }

        const char *zg_end_tag = strstr(p, "</ZoneGroup>");
        if (!zg_end_tag) {
            break;
        }

        const char *zg_open_end = find_tag_close(p, zg_end_tag);
        if (!zg_open_end) {
            p = zg_end_tag + 12;
            continue;
        }

        char coord_uuid[48] = {0};
        extract_attr(p + 10, zg_open_end, "Coordinator", coord_uuid, sizeof(coord_uuid), false);

        /* Pass 1: find coordinator IP and count visible members in this group */
        char coord_ip[16] = {0};
        char first_visible_ip[16] = {0};
        int visible_count = 0;

        const char *m = zg_open_end + 1;
        while (m < zg_end_tag && (m = strstr(m, "<ZoneGroupMember")) != NULL && m < zg_end_tag) {
            char ma = m[16];
            if (ma != ' ' && ma != '\t' && ma != '>') {
                m += 16;
                continue;
            }
            const char *m_end = find_tag_close(m, zg_end_tag);
            if (!m_end) {
                break;
            }

            char uuid[48] = {0};
            char loc[128] = {0};
            char ip[16] = {0};
            extract_attr(m + 16, m_end, "UUID", uuid, sizeof(uuid), false);
            extract_attr(m + 16, m_end, "Location", loc, sizeof(loc), false);
            parse_ip_from_location(loc, ip, sizeof(ip));

            if (coord_uuid[0] != '\0' && strcmp(uuid, coord_uuid) == 0 && ip[0] != '\0') {
                copy_str_safe(coord_ip, sizeof(coord_ip), ip);
            }

            if (!member_is_hidden(m + 16, m_end) && ip[0] != '\0') {
                visible_count++;
                if (first_visible_ip[0] == '\0') {
                    copy_str_safe(first_visible_ip, sizeof(first_visible_ip), ip);
                }
            }

            m = m_end + 1;
        }

        if (coord_ip[0] == '\0') {
            copy_str_safe(coord_ip, sizeof(coord_ip), first_visible_ip);
        }

        /* Pass 2: emit visible members (coordinator first, then non-coordinators) */
        for (int pass = 0; pass < 2 && count < max_rooms; pass++) {
            bool want_coord = (pass == 0);
            m = zg_open_end + 1;
            while (count < max_rooms && m < zg_end_tag &&
                   (m = strstr(m, "<ZoneGroupMember")) != NULL && m < zg_end_tag) {
                char ma = m[16];
                if (ma != ' ' && ma != '\t' && ma != '>') {
                    m += 16;
                    continue;
                }
                const char *m_end = find_tag_close(m, zg_end_tag);
                if (!m_end) {
                    break;
                }

                if (!member_is_hidden(m + 16, m_end)) {
                    char uuid[48] = {0};
                    char loc[128] = {0};
                    char ip[16] = {0};
                    extract_attr(m + 16, m_end, "UUID", uuid, sizeof(uuid), false);
                    extract_attr(m + 16, m_end, "Location", loc, sizeof(loc), false);
                    parse_ip_from_location(loc, ip, sizeof(ip));

                    bool is_coord = (coord_uuid[0] != '\0' && strcmp(uuid, coord_uuid) == 0);
                    if (ip[0] != '\0' && is_coord == want_coord) {
                        sonos_room_t *r = &rooms[count];
                        memset(r, 0, sizeof(*r));
                        extract_attr(m + 16, m_end, "ZoneName",
                                     r->room_name, sizeof(r->room_name), true);
                        if (r->room_name[0] == '\0') {
                            copy_str_safe(r->room_name, sizeof(r->room_name), ip);
                        }
                        copy_str_safe(r->ip, sizeof(r->ip), ip);
                        copy_str_safe(r->coordinator_ip, sizeof(r->coordinator_ip),
                                      coord_ip[0] ? coord_ip : ip);
                        copy_str_safe(r->uuid, sizeof(r->uuid), uuid);
                        copy_str_safe(r->coordinator_uuid, sizeof(r->coordinator_uuid),
                                      coord_uuid[0] ? coord_uuid : uuid);
                        r->is_coordinator = is_coord;
                        r->group_member_count = (visible_count > 0) ? visible_count : 1;
                        count++;
                    }
                }

                m = m_end + 1;
            }
        }

        p = zg_end_tag + 12;
    }

    free(heap_buf);
    return count;
}

int sonos_xml_parse_favorites(const char *soap_resp, sonos_favorite_t *out_favs, int max_favs)
{
    if (!soap_resp || !out_favs || max_favs <= 0) {
        return -1;
    }

    size_t res_len = 0;
    const char *res_raw = find_tag_content(soap_resp, "Result", &res_len);
    if (!res_raw || res_len == 0) {
        return 0;
    }

    char *didl = malloc(res_len + 1);
    if (!didl) {
        return -1;
    }
    sonos_xml_unescape(res_raw, res_len, didl, res_len + 1);

    int count = 0;
    const char *p = didl;

    while (count < max_favs && (p = strstr(p, "<item")) != NULL) {
        char after = p[5];
        if (after != ' ' && after != '\t' && after != '>') {
            p += 5;
            continue;
        }

        const char *item_end = strstr(p, "</item>");
        if (!item_end) {
            break;
        }

        const char *open_end = find_tag_close(p, item_end);
        if (!open_end) {
            p = item_end + 7;
            continue;
        }

        /* Temporarily NUL-terminate this <item> slice in-place inside our heap buffer */
        char saved = *item_end;
        *((char *)item_end) = '\0';

        const char *item_body = open_end + 1;
        sonos_favorite_t *fav = &out_favs[count];
        memset(fav, 0, sizeof(*fav));

        sonos_xml_extract_tag(item_body, "dc:title", fav->title, sizeof(fav->title), true);
        sonos_xml_extract_tag(item_body, "res", fav->uri, sizeof(fav->uri), true);
        sonos_xml_extract_tag(item_body, "r:resMD", fav->meta, sizeof(fav->meta), true);

        *((char *)item_end) = saved;

        if (fav->uri[0] != '\0') {
            if (fav->title[0] == '\0') {
                copy_str_safe(fav->title, sizeof(fav->title), fav->uri);
            }
            count++;
        }

        p = item_end + 7;
    }

    free(didl);
    return count;
}
