#include "sonos_soap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_http_client.h"
#include "esp_log.h"
#include "sonos_ssdp.h"
#include "sonos_xml.h"

static const char *TAG = "sonos_soap";

#define SONOS_HTTP_PORT           1400
#define SONOS_HTTP_TIMEOUT_MS     2500
#define SONOS_FAV_HTTP_TIMEOUT_MS 15000
#define SONOS_SSDP_TIMEOUT_MS     3000

#define SONOS_MAX_ZGS_RESP        32768
#define SONOS_MAX_FAV_RESP        65536
#define SONOS_MAX_POS_RESP        12288
#define SONOS_MAX_SMALL_RESP      2048
#define SONOS_MAX_FAULT_RESP      1024

#define SVC_ZGT   "urn:schemas-upnp-org:service:ZoneGroupTopology:1"
#define PATH_ZGT  "/ZoneGroupTopology/Control"

#define SVC_CD    "urn:schemas-upnp-org:service:ContentDirectory:1"
#define PATH_CD   "/MediaServer/ContentDirectory/Control"

#define SVC_AVT   "urn:schemas-upnp-org:service:AVTransport:1"
#define PATH_AVT  "/MediaRenderer/AVTransport/Control"

#define SVC_RC    "urn:schemas-upnp-org:service:RenderingControl:1"
#define PATH_RC   "/MediaRenderer/RenderingControl/Control"

#define SVC_GRC   "urn:schemas-upnp-org:service:GroupRenderingControl:1"
#define PATH_GRC  "/MediaRenderer/GroupRenderingControl/Control"

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
    size_t max_cap;
    bool   oom;
} soap_resp_buf_t;

static esp_err_t soap_http_event_handler(esp_http_client_event_t *evt)
{
    if (evt->event_id != HTTP_EVENT_ON_DATA || !evt->user_data || evt->data_len <= 0) {
        return ESP_OK;
    }

    soap_resp_buf_t *buf = (soap_resp_buf_t *)evt->user_data;
    if (buf->max_cap == 0 || buf->oom) {
        return ESP_OK;
    }

    if (buf->len >= buf->max_cap) {
        return ESP_OK;
    }

    size_t to_copy = (size_t)evt->data_len;
    if (to_copy > buf->max_cap - buf->len) {
        to_copy = buf->max_cap - buf->len;
    }

    size_t needed = buf->len + to_copy + 1;
    if (needed > buf->cap) {
        size_t new_cap = (buf->cap == 0) ? 1024 : buf->cap;
        while (new_cap < needed) {
            new_cap *= 2;
        }
        if (new_cap > buf->max_cap + 1) {
            new_cap = buf->max_cap + 1;
        }
        char *tmp = realloc(buf->data, new_cap);
        if (!tmp) {
            buf->oom = true;
            return ESP_ERR_NO_MEM;
        }
        buf->data = tmp;
        buf->cap = new_cap;
    }

    memcpy(buf->data + buf->len, evt->data, to_copy);
    buf->len += to_copy;
    buf->data[buf->len] = '\0';
    return ESP_OK;
}

static esp_err_t sonos_soap_post_ex(const char *ip,
                                    const char *path,
                                    const char *service,
                                    const char *action,
                                    const char *args_xml,
                                    char **out_resp,
                                    size_t max_resp_bytes,
                                    int timeout_ms,
                                    int *out_http_status,
                                    int *out_soap_err)
{
    if (out_resp) {
        *out_resp = NULL;
    }
    if (out_http_status) {
        *out_http_status = -1;
    }
    if (out_soap_err) {
        *out_soap_err = 0;
    }
    if (!ip || ip[0] == '\0' || !path || !service || !action) {
        return ESP_ERR_INVALID_ARG;
    }

    char url[128];
    int url_len = snprintf(url, sizeof(url), "http://%s:%d%s", ip, SONOS_HTTP_PORT, path);
    if (url_len < 0 || (size_t)url_len >= sizeof(url)) {
        return ESP_ERR_INVALID_SIZE;
    }

    char soap_action[128];
    int sa_len = snprintf(soap_action, sizeof(soap_action), "\"%s#%s\"", service, action);
    if (sa_len < 0 || (size_t)sa_len >= sizeof(soap_action)) {
        return ESP_ERR_INVALID_SIZE;
    }

    const char *args = args_xml ? args_xml : "";
    size_t body_cap = 320 + strlen(action) * 2 + strlen(service) + strlen(args);
    char *body = malloc(body_cap);
    if (!body) {
        return ESP_ERR_NO_MEM;
    }

    int body_len = snprintf(body, body_cap,
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
        "<s:Body><u:%s xmlns:u=\"%s\">%s</u:%s></s:Body></s:Envelope>",
        action, service, args, action);
    if (body_len < 0 || (size_t)body_len >= body_cap) {
        free(body);
        return ESP_ERR_INVALID_SIZE;
    }

    /* Always capture at least SONOS_MAX_FAULT_RESP bytes so HTTP 500 <errorCode> can be parsed */
    soap_resp_buf_t resp = {
        .data = NULL,
        .len = 0,
        .cap = 0,
        .max_cap = out_resp ? max_resp_bytes : SONOS_MAX_FAULT_RESP,
        .oom = false,
    };

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = (timeout_ms > 0) ? timeout_ms : SONOS_HTTP_TIMEOUT_MS,
        .event_handler = soap_http_event_handler,
        .user_data = &resp,
        .buffer_size = 1024,
        .buffer_size_tx = 1024,
        .disable_auto_redirect = true,
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        free(body);
        return ESP_ERR_NO_MEM;
    }

    esp_http_client_set_header(client, "Content-Type", "text/xml; charset=\"utf-8\"");
    esp_http_client_set_header(client, "SOAPACTION", soap_action);
    esp_http_client_set_post_field(client, body, body_len);

    esp_err_t err = esp_http_client_perform(client);
    int status = (err == ESP_OK) ? esp_http_client_get_status_code(client) : -1;
    esp_http_client_cleanup(client);
    free(body);

    if (out_http_status) {
        *out_http_status = status;
    }

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SOAP %s to %s failed: %s", action, ip, esp_err_to_name(err));
        free(resp.data);
        return err;
    }
    if (resp.oom) {
        ESP_LOGE(TAG, "OOM receiving SOAP %s response from %s", action, ip);
        free(resp.data);
        return ESP_ERR_NO_MEM;
    }
    if (status < 200 || status >= 300) {
        int soap_err = 0;
        bool has_err = (status == 500 && resp.data != NULL &&
                        sonos_xml_parse_soap_error(resp.data, &soap_err));
        if (out_soap_err && has_err) {
            *out_soap_err = soap_err;
        }
        if (has_err && soap_err == 701) {
            ESP_LOGI(TAG, "SOAP %s to %s: UPnP error 701 (transition not available)", action, ip);
        } else if (has_err && soap_err == 711) {
            ESP_LOGI(TAG, "SOAP %s to %s: UPnP error 711 (illegal seek target)", action, ip);
        } else if (has_err) {
            ESP_LOGW(TAG, "SOAP %s to %s returned HTTP %d (UPnP error %d)",
                     action, ip, status, soap_err);
        } else {
            ESP_LOGW(TAG, "SOAP %s to %s returned HTTP %d", action, ip, status);
        }
        free(resp.data);
        return ESP_FAIL;
    }

    if (out_resp) {
        if (!resp.data) {
            resp.data = calloc(1, 1);
            if (!resp.data) {
                return ESP_ERR_NO_MEM;
            }
        }
        *out_resp = resp.data;
    } else {
        free(resp.data);
    }

    return ESP_OK;
}

static esp_err_t sonos_soap_post(const char *ip,
                                 const char *path,
                                 const char *service,
                                 const char *action,
                                 const char *args_xml,
                                 char **out_resp,
                                 size_t max_resp_bytes)
{
    return sonos_soap_post_ex(ip, path, service, action, args_xml,
                              out_resp, max_resp_bytes, SONOS_HTTP_TIMEOUT_MS, NULL, NULL);
}

static const char *get_coord_ip(const sonos_room_t *room)
{
    if (room->coordinator_ip[0] != '\0') {
        return room->coordinator_ip;
    }
    return room->ip;
}

esp_err_t sonos_discover_rooms(sonos_room_t *rooms, int max_rooms, int *out_count)
{
    if (out_count) {
        *out_count = 0;
    }
    if (!rooms || max_rooms <= 0) {
        return ESP_ERR_INVALID_ARG;
    }

    char seed_ip[16] = {0};
    esp_err_t err = sonos_ssdp_discover(seed_ip, sizeof(seed_ip), SONOS_SSDP_TIMEOUT_MS);
    if (err != ESP_OK) {
        return err;
    }

    char *resp = NULL;
    err = sonos_soap_post(seed_ip, PATH_ZGT, SVC_ZGT, "GetZoneGroupState", "",
                          &resp, SONOS_MAX_ZGS_RESP);
    if (err != ESP_OK) {
        return err;
    }

    int count = sonos_xml_parse_zone_groups(resp, rooms, max_rooms);
    free(resp);

    if (count < 0) {
        return ESP_FAIL;
    }
    if (count == 0) {
        ESP_LOGW(TAG, "ZoneGroupState contained no visible rooms");
        return ESP_ERR_NOT_FOUND;
    }

    if (out_count) {
        *out_count = count;
    }
    ESP_LOGI(TAG, "Discovered %d Sonos room(s)", count);
    return ESP_OK;
}

esp_err_t sonos_play(const char *coord_ip)
{
    return sonos_soap_post(coord_ip, PATH_AVT, SVC_AVT, "Play",
                           "<InstanceID>0</InstanceID><Speed>1</Speed>", NULL, 0);
}

esp_err_t sonos_pause(const char *coord_ip)
{
    return sonos_soap_post(coord_ip, PATH_AVT, SVC_AVT, "Pause",
                           "<InstanceID>0</InstanceID>", NULL, 0);
}

esp_err_t sonos_next(const char *coord_ip)
{
    return sonos_soap_post(coord_ip, PATH_AVT, SVC_AVT, "Next",
                           "<InstanceID>0</InstanceID>", NULL, 0);
}

esp_err_t sonos_previous(const char *coord_ip)
{
    return sonos_soap_post(coord_ip, PATH_AVT, SVC_AVT, "Previous",
                           "<InstanceID>0</InstanceID>", NULL, 0);
}

esp_err_t sonos_get_now_playing(const sonos_room_t *room, bool group_vol, sonos_now_playing_t *out)
{
    if (!room || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    const char *coord_ip = get_coord_ip(room);
    const char *vol_ip = group_vol ? coord_ip : room->ip;
    if (!coord_ip || coord_ip[0] == '\0' || !vol_ip || vol_ip[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    memset(out, 0, sizeof(*out));
    out->state = SONOS_STATE_UNKNOWN;

    /* 1. Transport state */
    char *resp = NULL;
    esp_err_t err = sonos_soap_post(coord_ip, PATH_AVT, SVC_AVT, "GetTransportInfo",
                                    "<InstanceID>0</InstanceID>", &resp, SONOS_MAX_SMALL_RESP);
    if (err != ESP_OK) {
        return err;
    }
    sonos_xml_parse_transport_info(resp, &out->state);
    free(resp);
    resp = NULL;

    /* 2. Track metadata + albumArtURI */
    err = sonos_soap_post(coord_ip, PATH_AVT, SVC_AVT, "GetPositionInfo",
                          "<InstanceID>0</InstanceID>", &resp, SONOS_MAX_POS_RESP);
    if (err == ESP_OK) {
        sonos_xml_parse_position_info(resp,
                                      out->title, sizeof(out->title),
                                      out->artist, sizeof(out->artist),
                                      out->album, sizeof(out->album),
                                      out->album_art_uri, sizeof(out->album_art_uri));
        if (out->album_art_uri[0] == '/') {
            char full_uri[sizeof(out->album_art_uri)];
            int n = snprintf(full_uri, sizeof(full_uri), "http://%s:%d%s",
                             coord_ip, SONOS_HTTP_PORT, out->album_art_uri);
            if (n > 0 && (size_t)n < sizeof(full_uri)) {
                memcpy(out->album_art_uri, full_uri, (size_t)n + 1);
            } else {
                out->album_art_uri[0] = '\0';
            }
        }
        free(resp);
        resp = NULL;
    }

    /* 3. Volume */
    if (group_vol) {
        err = sonos_soap_post(vol_ip, PATH_GRC, SVC_GRC, "GetGroupVolume",
                              "<InstanceID>0</InstanceID>", &resp, SONOS_MAX_SMALL_RESP);
    } else {
        err = sonos_soap_post(vol_ip, PATH_RC, SVC_RC, "GetVolume",
                              "<InstanceID>0</InstanceID><Channel>Master</Channel>",
                              &resp, SONOS_MAX_SMALL_RESP);
    }
    if (err == ESP_OK) {
        int vol = 0;
        if (sonos_xml_parse_int_tag(resp, "CurrentVolume", &vol)) {
            if (vol < 0) vol = 0;
            if (vol > 100) vol = 100;
            out->volume = vol;
        }
        free(resp);
        resp = NULL;
    }

    /* 4. Mute */
    if (group_vol) {
        err = sonos_soap_post(vol_ip, PATH_GRC, SVC_GRC, "GetGroupMute",
                              "<InstanceID>0</InstanceID>", &resp, SONOS_MAX_SMALL_RESP);
    } else {
        err = sonos_soap_post(vol_ip, PATH_RC, SVC_RC, "GetMute",
                              "<InstanceID>0</InstanceID><Channel>Master</Channel>",
                              &resp, SONOS_MAX_SMALL_RESP);
    }
    if (err == ESP_OK) {
        int muted = 0;
        if (sonos_xml_parse_int_tag(resp, "CurrentMute", &muted)) {
            out->muted = (muted != 0);
        }
        free(resp);
        resp = NULL;
    }

    return ESP_OK;
}

esp_err_t sonos_set_volume(const sonos_room_t *room, bool group_vol, int volume_0_100)
{
    if (!room) {
        return ESP_ERR_INVALID_ARG;
    }
    const char *vol_ip = group_vol ? get_coord_ip(room) : room->ip;
    if (!vol_ip || vol_ip[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    if (volume_0_100 < 0) volume_0_100 = 0;
    if (volume_0_100 > 100) volume_0_100 = 100;

    char args[96];
    if (group_vol) {
        snprintf(args, sizeof(args),
                 "<InstanceID>0</InstanceID><DesiredVolume>%d</DesiredVolume>",
                 volume_0_100);
        return sonos_soap_post(vol_ip, PATH_GRC, SVC_GRC, "SetGroupVolume", args, NULL, 0);
    } else {
        snprintf(args, sizeof(args),
                 "<InstanceID>0</InstanceID><Channel>Master</Channel><DesiredVolume>%d</DesiredVolume>",
                 volume_0_100);
        return sonos_soap_post(vol_ip, PATH_RC, SVC_RC, "SetVolume", args, NULL, 0);
    }
}

esp_err_t sonos_set_mute(const sonos_room_t *room, bool group_vol, bool mute)
{
    if (!room) {
        return ESP_ERR_INVALID_ARG;
    }
    const char *vol_ip = group_vol ? get_coord_ip(room) : room->ip;
    if (!vol_ip || vol_ip[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    char args[96];
    int m = mute ? 1 : 0;
    if (group_vol) {
        snprintf(args, sizeof(args),
                 "<InstanceID>0</InstanceID><DesiredMute>%d</DesiredMute>", m);
        return sonos_soap_post(vol_ip, PATH_GRC, SVC_GRC, "SetGroupMute", args, NULL, 0);
    } else {
        snprintf(args, sizeof(args),
                 "<InstanceID>0</InstanceID><Channel>Master</Channel><DesiredMute>%d</DesiredMute>", m);
        return sonos_soap_post(vol_ip, PATH_RC, SVC_RC, "SetMute", args, NULL, 0);
    }
}

esp_err_t sonos_get_favorites(const char *ip, sonos_favorite_t *out_favs, int max_favs, int *out_count)
{
    if (out_count) {
        *out_count = 0;
    }
    if (!ip || ip[0] == '\0' || !out_favs || max_favs <= 0) {
        return ESP_ERR_INVALID_ARG;
    }

    char args[256];
    snprintf(args, sizeof(args),
             "<ObjectID>FV:2</ObjectID>"
             "<BrowseFlag>BrowseDirectChildren</BrowseFlag>"
             "<Filter>*</Filter>"
             "<StartingIndex>0</StartingIndex>"
             "<RequestedCount>%d</RequestedCount>"
             "<SortCriteria></SortCriteria>",
             max_favs);

    char *resp = NULL;
    esp_err_t err = sonos_soap_post(ip, PATH_CD, SVC_CD, "Browse", args,
                                    &resp, SONOS_MAX_FAV_RESP);
    if (err != ESP_OK) {
        return err;
    }

    int count = sonos_xml_parse_favorites(resp, out_favs, max_favs);
    free(resp);

    if (count < 0) {
        return ESP_FAIL;
    }
    if (out_count) {
        *out_count = count;
    }
    ESP_LOGI(TAG, "Fetched %d Sonos favorite(s)", count);
    return ESP_OK;
}

static bool is_container_uri(const char *uri)
{
    if (!uri) {
        return false;
    }
    return strncmp(uri, "x-rincon-cpcontainer:", 21) == 0 ||
           strncmp(uri, "file:///jffs/settings/savedqueues", 33) == 0 ||
           strncmp(uri, "x-rincon-playlist:", 18) == 0;
}

static const char *get_coord_uuid(const sonos_room_t *room)
{
    if (room->coordinator_uuid[0] != '\0') {
        return room->coordinator_uuid;
    }
    return room->uuid;
}

esp_err_t sonos_set_play_mode(const char *coord_ip, const char *mode)
{
    if (!coord_ip || !mode || mode[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    char args[96];
    snprintf(args, sizeof(args),
             "<InstanceID>0</InstanceID><NewPlayMode>%s</NewPlayMode>", mode);
    return sonos_soap_post(coord_ip, PATH_AVT, SVC_AVT, "SetPlayMode", args, NULL, 0);
}

static esp_err_t play_favorite_via_queue(const char *coord_ip,
                                         const char *coord_uuid,
                                         const char *esc_uri,
                                         const char *esc_meta,
                                         bool shuffle)
{
    esp_err_t err = sonos_soap_post_ex(coord_ip, PATH_AVT, SVC_AVT, "RemoveAllTracksFromQueue",
                                       "<InstanceID>0</InstanceID>", NULL, 0,
                                       SONOS_FAV_HTTP_TIMEOUT_MS, NULL, NULL);
    if (err != ESP_OK) {
        return err;
    }

    size_t add_cap = 256 + strlen(esc_uri) + strlen(esc_meta);
    char *add_args = malloc(add_cap);
    if (!add_args) {
        return ESP_ERR_NO_MEM;
    }
    snprintf(add_args, add_cap,
             "<InstanceID>0</InstanceID>"
             "<EnqueuedURI>%s</EnqueuedURI>"
             "<EnqueuedURIMetaData>%s</EnqueuedURIMetaData>"
             "<DesiredFirstTrackNumberEnqueued>0</DesiredFirstTrackNumberEnqueued>"
             "<EnqueueAsNext>0</EnqueueAsNext>",
             esc_uri, esc_meta);

    err = sonos_soap_post_ex(coord_ip, PATH_AVT, SVC_AVT, "AddURIToQueue", add_args, NULL, 0,
                             SONOS_FAV_HTTP_TIMEOUT_MS, NULL, NULL);
    free(add_args);
    if (err != ESP_OK) {
        return err;
    }

    char q_args[192];
    snprintf(q_args, sizeof(q_args),
             "<InstanceID>0</InstanceID>"
             "<CurrentURI>x-rincon-queue:%s#0</CurrentURI>"
             "<CurrentURIMetaData></CurrentURIMetaData>",
             coord_uuid);
    err = sonos_soap_post_ex(coord_ip, PATH_AVT, SVC_AVT, "SetAVTransportURI", q_args, NULL, 0,
                             SONOS_FAV_HTTP_TIMEOUT_MS, NULL, NULL);
    if (err != ESP_OK) {
        return err;
    }

    /* Best-effort: a failure to set play mode must not prevent playback */
    char mode_args[96];
    snprintf(mode_args, sizeof(mode_args),
             "<InstanceID>0</InstanceID><NewPlayMode>%s</NewPlayMode>",
             shuffle ? "SHUFFLE_NOREPEAT" : "NORMAL");
    sonos_soap_post_ex(coord_ip, PATH_AVT, SVC_AVT, "SetPlayMode", mode_args, NULL, 0,
                       SONOS_FAV_HTTP_TIMEOUT_MS, NULL, NULL);

    return sonos_soap_post_ex(coord_ip, PATH_AVT, SVC_AVT, "Play",
                              "<InstanceID>0</InstanceID><Speed>1</Speed>", NULL, 0,
                              SONOS_FAV_HTTP_TIMEOUT_MS, NULL, NULL);
}

esp_err_t sonos_play_favorite(const sonos_room_t *room, const sonos_favorite_t *fav, bool shuffle)
{
    if (!room || !fav || fav->uri[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    const char *coord_ip = get_coord_ip(room);
    const char *coord_uuid = get_coord_uuid(room);
    if (!coord_ip || coord_ip[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    size_t esc_uri_cap = strlen(fav->uri) * 6 + 1;
    size_t esc_meta_cap = strlen(fav->meta) * 6 + 1;
    char *esc_uri = malloc(esc_uri_cap);
    char *esc_meta = malloc(esc_meta_cap);
    if (!esc_uri || !esc_meta) {
        free(esc_uri);
        free(esc_meta);
        return ESP_ERR_NO_MEM;
    }

    sonos_xml_escape(fav->uri, esc_uri, esc_uri_cap);
    sonos_xml_escape(fav->meta, esc_meta, esc_meta_cap);

    esp_err_t err = ESP_FAIL;

    if (is_container_uri(fav->uri) && coord_uuid[0] != '\0') {
        err = play_favorite_via_queue(coord_ip, coord_uuid, esc_uri, esc_meta, shuffle);
    } else {
        size_t args_cap = 160 + strlen(esc_uri) + strlen(esc_meta);
        char *args = malloc(args_cap);
        if (!args) {
            free(esc_uri);
            free(esc_meta);
            return ESP_ERR_NO_MEM;
        }
        snprintf(args, args_cap,
                 "<InstanceID>0</InstanceID>"
                 "<CurrentURI>%s</CurrentURI>"
                 "<CurrentURIMetaData>%s</CurrentURIMetaData>",
                 esc_uri, esc_meta);

        int http_status = -1;
        int soap_err = 0;
        err = sonos_soap_post_ex(coord_ip, PATH_AVT, SVC_AVT, "SetAVTransportURI",
                                 args, NULL, 0, SONOS_FAV_HTTP_TIMEOUT_MS,
                                 &http_status, &soap_err);
        free(args);

        if (err == ESP_OK) {
            err = sonos_soap_post_ex(coord_ip, PATH_AVT, SVC_AVT, "Play",
                                     "<InstanceID>0</InstanceID><Speed>1</Speed>", NULL, 0,
                                     SONOS_FAV_HTTP_TIMEOUT_MS, NULL, NULL);
        } else if ((http_status == 500 || soap_err == 714) && coord_uuid[0] != '\0') {
            ESP_LOGI(TAG, "SetAVTransportURI returned HTTP %d (UPnP %d), falling back to queue",
                     http_status, soap_err);
            err = play_favorite_via_queue(coord_ip, coord_uuid, esc_uri, esc_meta, shuffle);
        }
    }

    free(esc_uri);
    free(esc_meta);
    return err;
}
