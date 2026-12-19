#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ARTWORK_MAX_PIXELS (320 * 480)
#define ARTWORK_BUF_BYTES  (ARTWORK_MAX_PIXELS * sizeof(uint16_t))

/**
 * @brief Initialize PSRAM artwork buffers, 4-slot LRU cache, and background worker task.
 *
 * @param width   Initial display width in pixels (e.g. 320 or 480).
 * @param height  Initial display height in pixels (e.g. 480 or 320).
 * @return ESP_OK on success or ESP_ERR_NO_MEM.
 */
esp_err_t artwork_mgr_init(int width, int height);

/**
 * @brief Request asynchronous artwork fetch/decode for the given track metadata.
 *
 * Uses a 1-slot overwrite mailbox with 400ms debounce so rapid track skips cancel
 * stale requests immediately without blocking the caller.
 */
void artwork_mgr_request(const char *artist, const char *title,
                         const char *album, const char *album_art_uri);

/**
 * @brief Update target full-screen dimensions (e.g. on portrait <-> landscape rotation).
 *
 * Invalidates the 4-slot PSRAM LRU cache when dimensions change and immediately
 * re-renders/re-fetches the active track (or idle gradient) for the new size.
 */
void artwork_mgr_set_target_size(int width, int height);

/**
 * @brief Clear active artwork and display the idle dark gradient.
 */
void artwork_mgr_clear(void);

/**
 * @brief Return monotonically increasing version number bumped whenever the front buffer updates.
 */
uint32_t artwork_mgr_get_version(void);

/**
 * @brief Lock the active front RGB565 artwork buffer for reading/display.
 *
 * Pixels are stored in native little-endian uint16_t RGB565 (not pre-byte-swapped).
 * Always pair a `true` return with artwork_mgr_unlock_buffer().
 */
bool artwork_mgr_lock_buffer(const uint16_t **out_pixels, int *out_w, int *out_h,
                             bool *out_has_art, uint32_t *out_ver);

/**
 * @brief Release the front artwork buffer lock acquired by artwork_mgr_lock_buffer().
 */
void artwork_mgr_unlock_buffer(void);

/**
 * @brief Retrieve cumulative cache hits, network fetch attempts, and fetch errors.
 */
void artwork_mgr_get_stats(uint32_t *out_hits, uint32_t *out_fetches, uint32_t *out_errors);

#ifdef __cplusplus
}
#endif
