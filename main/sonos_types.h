#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char room_name[64];
    char ip[16];
    char coordinator_ip[16];
    char uuid[48];
    char coordinator_uuid[48];
    bool is_coordinator;
    int  group_member_count;
} sonos_room_t;

typedef struct {
    char title[96];
    char uri[256];
    char meta[1024];
} sonos_favorite_t;

typedef enum {
    SONOS_STATE_UNKNOWN = 0,
    SONOS_STATE_STOPPED,
    SONOS_STATE_PLAYING,
    SONOS_STATE_PAUSED,
    SONOS_STATE_TRANSITIONING,
} sonos_transport_state_t;

typedef struct {
    sonos_transport_state_t state;
    char title[128];
    char artist[96];
    char album[96];
    char album_art_uri[384];
    int  volume;   /* 0-100 */
    bool muted;
} sonos_now_playing_t;

static inline const char *sonos_transport_state_str(sonos_transport_state_t state)
{
    switch (state) {
    case SONOS_STATE_PLAYING:       return "PLAYING";
    case SONOS_STATE_PAUSED:        return "PAUSED";
    case SONOS_STATE_STOPPED:       return "STOPPED";
    case SONOS_STATE_TRANSITIONING: return "TRANSITIONING";
    default:                        return "UNKNOWN";
    }
}

#ifdef __cplusplus
}
#endif
