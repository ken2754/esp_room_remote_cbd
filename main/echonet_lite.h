#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Standard ECHONET Lite UDP port (must be used as both source and destination port). */
#define ECHONET_LITE_UDP_PORT 3610

/** Default configuration values. */
#define ECHONET_LITE_DEFAULT_AC_IP              ""
#define ECHONET_LITE_DEFAULT_POLL_INTERVAL_SEC  15
#define ECHONET_LITE_DEFAULT_DEBOUNCE_COUNT     3
#define ECHONET_LITE_DEFAULT_RECV_TIMEOUT_MS    2000
#define ECHONET_LITE_DEFAULT_TASK_STACK_SIZE    4096
#define ECHONET_LITE_DEFAULT_TASK_PRIORITY      5

/**
 * @brief Confirmed operation status of the monitored Air Conditioner.
 */
typedef enum {
    ECHONET_AC_STATE_UNKNOWN = -1, /**< Initial state before N consecutive valid readings. */
    ECHONET_AC_STATE_OFF     = 0,  /**< Operation status OFF (EDT = 0x31). */
    ECHONET_AC_STATE_ON      = 1,  /**< Operation status ON  (EDT = 0x30). */
} echonet_ac_state_t;

/**
 * @brief Callback invoked on confirmed AC state transitions.
 */
typedef void (*echonet_lite_state_cb_t)(echonet_ac_state_t prev_state,
                                        echonet_ac_state_t new_state,
                                        void *user_ctx);

/**
 * @brief Configuration for the ECHONET Lite AC monitor task.
 */
typedef struct {
    const char *ac_ip;                 /**< IPv4 address string of the target AC. */
    uint32_t poll_interval_sec;        /**< Polling interval in seconds (default: 15). */
    uint8_t debounce_count;            /**< Consecutive identical valid readings required (default: 3). */
    uint32_t recv_timeout_ms;          /**< UDP receive timeout per poll in milliseconds (default: 2000). */
    uint32_t task_stack_size;          /**< FreeRTOS task stack size in bytes (default: 4096). */
    uint32_t task_priority;            /**< FreeRTOS task priority (default: 5). */
    bool notify_initial_state;         /**< If true, also invoke callback when initial UNKNOWN -> ON/OFF is confirmed. */
    echonet_lite_state_cb_t callback;  /**< State-change callback (may be NULL). */
    void *user_ctx;                    /**< User context passed to callback. */
} echonet_lite_config_t;

/**
 * @brief Default initializer for echonet_lite_config_t.
 */
#define ECHONET_LITE_CONFIG_DEFAULT()                                \
    {                                                                \
        .ac_ip                = ECHONET_LITE_DEFAULT_AC_IP,          \
        .poll_interval_sec    = ECHONET_LITE_DEFAULT_POLL_INTERVAL_SEC, \
        .debounce_count       = ECHONET_LITE_DEFAULT_DEBOUNCE_COUNT, \
        .recv_timeout_ms      = ECHONET_LITE_DEFAULT_RECV_TIMEOUT_MS,\
        .task_stack_size      = ECHONET_LITE_DEFAULT_TASK_STACK_SIZE,\
        .task_priority        = ECHONET_LITE_DEFAULT_TASK_PRIORITY,  \
        .notify_initial_state = false,                               \
        .callback             = NULL,                                \
        .user_ctx             = NULL,                                \
    }

esp_err_t echonet_lite_start(const echonet_lite_config_t *config);
esp_err_t echonet_lite_stop(void);
bool echonet_lite_is_running(void);
echonet_ac_state_t echonet_lite_get_state(void);

/**
 * @brief Return last confirmed AC power state as integer:
 *        -1 = UNKNOWN, 0 = OFF, 1 = ON.
 */
int echonet_lite_get_last_power_state(void);

const char *echonet_ac_state_to_str(echonet_ac_state_t state);

#ifdef __cplusplus
}
#endif
