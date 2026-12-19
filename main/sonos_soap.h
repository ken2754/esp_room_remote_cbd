#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "sonos_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Discover Sonos rooms on the local LAN via SSDP + ZoneGroupTopology:GetZoneGroupState.
 *
 * @param rooms      Output array to populate with visible Sonos rooms.
 * @param max_rooms  Maximum number of rooms to store.
 * @param out_count  Optional pointer receiving the number of discovered rooms.
 * @return ESP_OK on success, ESP_ERR_NOT_FOUND if no rooms found, or ESP error code.
 */
esp_err_t sonos_discover_rooms(sonos_room_t *rooms, int max_rooms, int *out_count);

/**
 * AVTransport playback commands targeting a group coordinator's IPv4 address.
 */
esp_err_t sonos_play(const char *coord_ip);
esp_err_t sonos_pause(const char *coord_ip);
esp_err_t sonos_next(const char *coord_ip);
esp_err_t sonos_previous(const char *coord_ip);

/**
 * Fetch current transport state, track metadata (including albumArtURI),
 * volume, and mute state for a room.
 *
 * @param room       Target room (uses coordinator_ip for transport/group-vol, ip for room-vol).
 * @param group_vol  If true, query GroupRenderingControl; otherwise RenderingControl.
 * @param out        Output struct receiving now-playing info.
 */
esp_err_t sonos_get_now_playing(const sonos_room_t *room, bool group_vol, sonos_now_playing_t *out);

/**
 * Set volume (clamped to 0..100) for a room or its group.
 */
esp_err_t sonos_set_volume(const sonos_room_t *room, bool group_vol, int volume_0_100);

/**
 * Set mute state for a room or its group.
 */
esp_err_t sonos_set_mute(const sonos_room_t *room, bool group_vol, bool mute);

/**
 * Fetch Sonos Favorites (FV:2) via ContentDirectory:Browse.
 *
 * @param ip         IPv4 address of any reachable Sonos speaker (e.g. room->coordinator_ip).
 * @param out_favs   Output array to populate (recommended heap-allocated).
 * @param max_favs   Maximum number of favorites to fetch.
 * @param out_count  Optional pointer receiving the number of parsed favorites.
 * @return ESP_OK on success (even if 0 favorites), or ESP error code on network/parse failure.
 */
esp_err_t sonos_get_favorites(const char *ip, sonos_favorite_t *out_favs, int max_favs, int *out_count);

/**
 * Play a Sonos Favorite on the target room's group coordinator.
 *
 * Uses SetAVTransportURI + Play, automatically falling back to queue playback
 * (RemoveAllTracksFromQueue -> AddURIToQueue -> SetAVTransportURI(x-rincon-queue) -> Play)
 * for container/playlist URIs or if SetAVTransportURI returns HTTP 500 / UPnP 714.
 */
esp_err_t sonos_play_favorite(const sonos_room_t *room, const sonos_favorite_t *fav, bool shuffle);

/**
 * AVTransport:SetPlayMode (e.g. "NORMAL", "SHUFFLE_NOREPEAT", "SHUFFLE", "REPEAT_ALL").
 */
esp_err_t sonos_set_play_mode(const char *coord_ip, const char *mode);

#ifdef __cplusplus
}
#endif
