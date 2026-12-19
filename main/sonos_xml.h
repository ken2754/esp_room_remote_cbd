#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "sonos_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Unescape XML entities (&amp;, &lt;, &gt;, &quot;, &apos;, &#NNN;, &#xHHH;)
 * into dst (UTF-8). Safe for in-place unescaping (src == dst).
 *
 * @return Number of bytes written to dst (excluding NUL terminator).
 */
size_t sonos_xml_unescape(const char *src, size_t src_len, char *dst, size_t dst_size);

/**
 * Escape XML special characters (&, <, >, ", ') into dst.
 *
 * @return Number of bytes written to dst (excluding NUL terminator).
 */
size_t sonos_xml_escape(const char *src, char *dst, size_t dst_size);

/**
 * Extract <errorCode> from a SOAP Fault XML response.
 *
 * @return true if <errorCode> was found and parsed, false otherwise.
 */
bool sonos_xml_parse_soap_error(const char *xml, int *out_error_code);

/**
 * Extract the text content of the first occurrence of <tag ...>...</tag>.
 *
 * @param xml       Input XML string (NUL-terminated).
 * @param tag       Element tag name (e.g. "CurrentTransportState", "dc:title").
 * @param out       Output buffer.
 * @param out_size  Size of output buffer.
 * @param unescape  If true, unescape XML entities in the extracted content.
 * @return true if the tag was found, false otherwise.
 */
bool sonos_xml_extract_tag(const char *xml, const char *tag,
                           char *out, size_t out_size, bool unescape);

/**
 * Extract an integer value from <tag>123</tag>.
 *
 * @return true if tag was found and parsed as an integer, false otherwise.
 */
bool sonos_xml_parse_int_tag(const char *xml, const char *tag, int *out_val);

/**
 * Parse ZoneGroupTopology GetZoneGroupState response (handles XML-escaped
 * <ZoneGroupState> or <CurrentZoneGroupState> payload).
 *
 * Extracts all visible rooms (skipping Invisible="1" and IsZoneBridge="1"),
 * populating each room's IP, coordinator IP, UUID, is_coordinator flag, and
 * group_member_count.
 *
 * @param xml        SOAP response XML (or raw ZoneGroupState XML).
 * @param rooms      Output array of sonos_room_t.
 * @param max_rooms  Maximum number of rooms to store.
 * @return Number of rooms parsed (>= 0), or -1 on invalid arguments / OOM.
 */
int sonos_xml_parse_zone_groups(const char *xml, sonos_room_t *rooms, int max_rooms);

/**
 * Parse AVTransport GetTransportInfo response for CurrentTransportState.
 *
 * @return true if <CurrentTransportState> was found, false otherwise.
 */
bool sonos_xml_parse_transport_info(const char *xml, sonos_transport_state_t *out_state);

/**
 * Parse AVTransport GetPositionInfo response for track metadata.
 *
 * Unescapes <TrackMetaData> DIDL-Lite XML and extracts dc:title, dc:creator
 * (fallback upnp:artist), upnp:album, upnp:albumArtURI, and radio stream
 * r:streamContent fallback.
 *
 * @return true if <TrackMetaData> was found (even if empty), false otherwise.
 */
bool sonos_xml_parse_position_info(const char *xml,
                                   char *title, size_t title_sz,
                                   char *artist, size_t artist_sz,
                                   char *album, size_t album_sz,
                                   char *album_art_uri, size_t album_art_uri_sz);

/**
 * Parse ContentDirectory:Browse (FV:2) SOAP response for Sonos Favorites.
 *
 * Unescapes <Result> DIDL-Lite XML and extracts each <item>'s dc:title,
 * <res> URI, and <r:resMD> metadata (unescaped once for CurrentURIMetaData).
 *
 * @param soap_resp  SOAP BrowseResponse XML.
 * @param out_favs   Output array of sonos_favorite_t.
 * @param max_favs   Maximum number of favorites to store.
 * @return Number of favorites parsed (>= 0), or -1 on invalid args / OOM.
 */
int sonos_xml_parse_favorites(const char *soap_resp, sonos_favorite_t *out_favs, int max_favs);

#ifdef __cplusplus
}
#endif
