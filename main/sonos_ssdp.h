#pragma once

#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Discover at least one Sonos ZonePlayer on the local LAN via SSDP M-SEARCH.
 *
 * Sends an SSDP M-SEARCH to 239.255.255.250:1900 with
 * ST: urn:schemas-upnp-org:device:ZonePlayer:1 and parses
 * LOCATION: http://<ip>:1400/... from responses.
 *
 * @param out_ip      Output buffer for discovered IPv4 string (e.g. "192.168.1.50").
 * @param out_ip_len  Size of out_ip buffer (recommended >= 16).
 * @param timeout_ms  Total discovery timeout in milliseconds (e.g. 3000).
 * @return ESP_OK on success, ESP_ERR_NOT_FOUND if no Sonos speaker responded,
 *         or an ESP error code on socket/argument failure.
 */
esp_err_t sonos_ssdp_discover(char *out_ip, size_t out_ip_len, int timeout_ms);

#ifdef __cplusplus
}
#endif
