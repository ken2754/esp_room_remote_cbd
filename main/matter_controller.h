#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Default Matter endpoint ID for Tapo P110M / standard smart plugs. */
#define MATTER_PLUG_DEFAULT_ENDPOINT_ID 1

/** Matter OnOff cluster & command IDs. */
#define MATTER_CLUSTER_ON_OFF_ID        0x0006
#define MATTER_CMD_ON_OFF_OFF           0x00
#define MATTER_CMD_ON_OFF_ON            0x01
#define MATTER_CMD_ON_OFF_TOGGLE        0x02

/**
 * @brief Target Matter smart plug slot identifier.
 *
 * SAFETY INVARIANT:
 *   - MATTER_PLUG_NODE1_MACPRO (Node 1): STRICTLY OFF->ON ONE-WAY ONLY.
 *     OFF and TOGGLE commands are forbidden across UI, App Controller,
 *     Matter Controller API/CHIP thread, and CHIP Shell.
 *   - MATTER_PLUG_NODE2_CIRCULATOR (Node 2): Bidirectional ON/OFF + ECHONET Lite AC link.
 */
typedef enum {
    MATTER_PLUG_NODE1_MACPRO     = 0,  /* STRICTLY OFF->ON ONE-WAY ONLY! */
    MATTER_PLUG_NODE2_CIRCULATOR = 1,  /* Bidirectional ON/OFF + AC link */
    MATTER_PLUG_SLOT_COUNT       = 2,
} matter_plug_slot_t;

/**
 * @brief Matter OnOff cluster command to send to a plug.
 */
typedef enum {
    MATTER_PLUG_CMD_OFF    = 0,
    MATTER_PLUG_CMD_ON     = 1,
    MATTER_PLUG_CMD_TOGGLE = 2,
} matter_plug_cmd_t;

/**
 * @brief Asynchronous status events reported for Matter plug commands.
 */
typedef enum {
    MATTER_PLUG_EVT_SENDING  = 0,
    MATTER_PLUG_EVT_SUCCESS  = 1,
    MATTER_PLUG_EVT_RETRYING = 2,
    MATTER_PLUG_EVT_FAILED   = 3,
    MATTER_PLUG_EVT_REJECTED = 4,
} matter_plug_evt_t;

/**
 * @brief Persisted target Matter plug configuration.
 */
typedef struct {
    uint64_t node_id;     /**< Matter Node ID of the target plug (0 if unset). */
    uint16_t endpoint_id; /**< Matter Endpoint ID of the OnOff cluster (default: 1). */
    bool valid;           /**< True if a valid non-zero target Node ID is configured. */
} matter_plug_target_t;

/**
 * @brief Callback invoked on Matter plug command status changes.
 *        May be invoked from either the caller thread or the CHIP/Matter thread.
 */
typedef void (*matter_plug_status_cb_t)(matter_plug_slot_t slot,
                                        matter_plug_cmd_t cmd,
                                        matter_plug_evt_t evt,
                                        void *ctx);

/**
 * @brief Initialize the Matter Controller stack, console, and commissioner.
 *        Must be called after nvs_flash_init() and BEFORE wifi_mgr_init() and display backlight.
 */
esp_err_t matter_controller_init(void);

/**
 * @brief Start background ECHONET Lite AC monitoring -> Node 2 (Circulator) OFF<->ON.
 *        Reads AC IPv4 from NVS ("app_cfg"/"ac_ip") via app_config_get_ac_ip().
 *        Safe to call multiple times. NEVER touches Node 1 (Mac Pro).
 */
void matter_controller_start_ac_monitor(void);

/**
 * @brief Reload AC IP from NVS and restart (or stop, if cleared) the ECHONET Lite monitor.
 */
void matter_controller_refresh_ac_ip(void);

/**
 * @brief Get persisted Matter target plug info for the specified slot.
 */
esp_err_t matter_controller_get_plug_target(matter_plug_slot_t slot, matter_plug_target_t *out);

/**
 * @brief Save Matter target plug Node ID and Endpoint ID to NVS for the specified slot.
 */
esp_err_t matter_controller_set_plug_target(matter_plug_slot_t slot, uint64_t node_id, uint16_t endpoint_id);

/**
 * @brief Clear persisted Matter target plug configuration for the specified slot.
 */
esp_err_t matter_controller_clear_plug_target(matter_plug_slot_t slot);

/**
 * @brief Send a Matter OnOff cluster command to the specified plug slot.
 *
 * SAFETY GUARD:
 *   Returns ESP_ERR_NOT_ALLOWED (and fires MATTER_PLUG_EVT_REJECTED) if
 *   slot == MATTER_PLUG_NODE1_MACPRO and cmd != MATTER_PLUG_CMD_ON.
 */
esp_err_t matter_controller_send_plug_cmd(matter_plug_slot_t slot, matter_plug_cmd_t cmd);

/**
 * @brief Register a status callback for plug command lifecycle updates (pass NULL to unregister).
 */
void matter_controller_register_status_cb(matter_plug_status_cb_t cb, void *ctx);

/**
 * @brief Return true if the background ECHONET Lite AC monitor task is running.
 */
bool matter_controller_is_ac_monitor_running(void);

/**
 * @brief Return last confirmed AC power state (-1 = unknown, 0 = OFF, 1 = ON).
 */
int matter_controller_get_ac_power_state(void);

#ifdef __cplusplus
}
#endif
