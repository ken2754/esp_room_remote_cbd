#include "matter_controller.h"
#include "app_config.h"
#include "echonet_lite.h"

#include <inttypes.h>
#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "nvs.h"

#include <common_macros.h>
#include <esp_matter.h>
#include <esp_matter_client.h>
#include <esp_matter_console.h>
#include <esp_matter_controller_client.h>
#include <esp_matter_controller_cluster_command.h>
#include <esp_matter_controller_console.h>
#include <esp_matter_controller_pairing_command.h>
#include <esp_matter_controller_utils.h>
#include <platform/CHIPDeviceLayer.h>
#include <platform/PlatformManager.h>
#include <system/SystemClock.h>

static const char *TAG = "matter_ctrl";

static constexpr const char *NVS_NAMESPACE = "app_cfg";

struct plug_slot_meta_t {
    const char *label;
    const char *cmd_name;
    const char *nvs_key_node_id;
    const char *nvs_key_ep_id;
    bool one_way_on_only;
};

static constexpr plug_slot_meta_t PLUG_SLOT_META[MATTER_PLUG_SLOT_COUNT] = {
    {
        .label = "node1 (Mac Pro, 1-way ON ONLY)",
        .cmd_name = "target",
        .nvs_key_node_id = "plug_node_id",
        .nvs_key_ep_id = "plug_ep_id",
        .one_way_on_only = true,
    },
    {
        .label = "node2 (Circulator, ON/OFF + AC)",
        .cmd_name = "target2",
        .nvs_key_node_id = "plug2_node_id",
        .nvs_key_ep_id = "plug2_ep_id",
        .one_way_on_only = false,
    },
};

static inline bool is_valid_slot(matter_plug_slot_t slot)
{
    int s = static_cast<int>(slot);
    return s >= 0 && s < MATTER_PLUG_SLOT_COUNT;
}

static inline bool is_valid_cmd(matter_plug_cmd_t cmd)
{
    return cmd == MATTER_PLUG_CMD_OFF ||
           cmd == MATTER_PLUG_CMD_ON ||
           cmd == MATTER_PLUG_CMD_TOGGLE;
}

static inline bool is_cmd_permitted(matter_plug_slot_t slot, matter_plug_cmd_t cmd)
{
    if (!is_valid_slot(slot) || !is_valid_cmd(cmd)) {
        return false;
    }
    if (slot == MATTER_PLUG_NODE1_MACPRO || PLUG_SLOT_META[slot].one_way_on_only) {
        return cmd == MATTER_PLUG_CMD_ON;
    }
    return true;
}

static inline uint32_t plug_cmd_to_id(matter_plug_cmd_t cmd)
{
    switch (cmd) {
    case MATTER_PLUG_CMD_OFF:
        return MATTER_CMD_ON_OFF_OFF;
    case MATTER_PLUG_CMD_ON:
        return MATTER_CMD_ON_OFF_ON;
    case MATTER_PLUG_CMD_TOGGLE:
        return MATTER_CMD_ON_OFF_TOGGLE;
    default:
        return MATTER_CMD_ON_OFF_OFF;
    }
}

static inline const char *plug_cmd_to_str(matter_plug_cmd_t cmd)
{
    switch (cmd) {
    case MATTER_PLUG_CMD_OFF:
        return "Off";
    case MATTER_PLUG_CMD_ON:
        return "On";
    case MATTER_PLUG_CMD_TOGGLE:
        return "Toggle";
    default:
        return "Unknown";
    }
}

/* Controller identity on its local fabric */
static constexpr uint64_t CONTROLLER_NODE_ID = 112233;
static constexpr uint64_t CONTROLLER_FABRIC_ID = 1;
static constexpr uint16_t CONTROLLER_LISTEN_PORT = 5580;

static SemaphoreHandle_t s_target_mutex = nullptr;
static matter_plug_target_t s_targets[MATTER_PLUG_SLOT_COUNT] = {
    {.node_id = 0, .endpoint_id = MATTER_PLUG_DEFAULT_ENDPOINT_ID, .valid = false},
    {.node_id = 0, .endpoint_id = MATTER_PLUG_DEFAULT_ENDPOINT_ID, .valid = false},
};

/* Thread-safe status callback for UI notifications */
static portMUX_TYPE s_cb_lock = portMUX_INITIALIZER_UNLOCKED;
static matter_plug_status_cb_t s_status_cb = nullptr;
static void *s_status_cb_ctx = nullptr;

static void notify_status(matter_plug_slot_t slot, matter_plug_cmd_t cmd, matter_plug_evt_t evt)
{
    matter_plug_status_cb_t cb = nullptr;
    void *ctx = nullptr;

    portENTER_CRITICAL(&s_cb_lock);
    cb = s_status_cb;
    ctx = s_status_cb_ctx;
    portEXIT_CRITICAL(&s_cb_lock);

    if (cb != nullptr) {
        cb(slot, cmd, evt, ctx);
    }
}

/* Retry configuration for Matter OnOff commands */
static constexpr uint8_t PLUG_CMD_MAX_ATTEMPTS = 3;
static constexpr uint32_t PLUG_CMD_RETRY_DELAY_MS = 5000;

struct plug_cmd_work_t {
    matter_plug_slot_t slot;
    uint64_t node_id;
    uint16_t endpoint_id;
    matter_plug_cmd_t cmd;
};

struct plug_retry_state_t {
    uint32_t generation;
    uint64_t node_id;
    uint16_t endpoint_id;
    matter_plug_cmd_t cmd;
    uint8_t next_attempt;
    bool active;
};

/* Accessed exclusively on the CHIP/Matter event loop thread */
static uint32_t s_cmd_generation[MATTER_PLUG_SLOT_COUNT] = {};
static plug_retry_state_t s_pending_retry[MATTER_PLUG_SLOT_COUNT] = {};

/* -------------------------------------------------------------------------
 * ECHONET Lite AC -> Node 2 (Circulator) Bridge (NEVER touches Node 1!)
 * ------------------------------------------------------------------------- */
static void on_ac_state_changed(echonet_ac_state_t prev_state,
                                echonet_ac_state_t new_state,
                                void *user_ctx)
{
    (void)user_ctx;
    bool is_initial_sync = (prev_state == ECHONET_AC_STATE_UNKNOWN);
    ESP_LOGI(TAG, "Confirmed AC %s: %s -> %s (linked exclusively to Node 2: Circulator)",
             is_initial_sync ? "initial state sync" : "transition",
             echonet_ac_state_to_str(prev_state),
             echonet_ac_state_to_str(new_state));

    if (new_state == ECHONET_AC_STATE_ON &&
        (prev_state == ECHONET_AC_STATE_OFF || prev_state == ECHONET_AC_STATE_UNKNOWN)) {
        esp_err_t err = matter_controller_send_plug_cmd(MATTER_PLUG_NODE2_CIRCULATOR, MATTER_PLUG_CMD_ON);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Failed to command Node 2 (Circulator) ON: %s", esp_err_to_name(err));
        }
    } else if (new_state == ECHONET_AC_STATE_OFF &&
               (prev_state == ECHONET_AC_STATE_ON || prev_state == ECHONET_AC_STATE_UNKNOWN)) {
        esp_err_t err = matter_controller_send_plug_cmd(MATTER_PLUG_NODE2_CIRCULATOR, MATTER_PLUG_CMD_OFF);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Failed to command Node 2 (Circulator) OFF: %s", esp_err_to_name(err));
        }
    }
}

void matter_controller_start_ac_monitor(void)
{
    if (echonet_lite_is_running()) {
        return;
    }

    char ac_ip[INET_ADDRSTRLEN] = {0};
    if (app_config_get_ac_ip(ac_ip, sizeof(ac_ip)) != ESP_OK || ac_ip[0] == '\0') {
        ESP_LOGI(TAG, "No AC IP in NVS ('app_cfg'/'ac_ip'); set via Settings UI or 'matter esp ac set <ipv4>'");
        return;
    }

    echonet_lite_config_t cfg = ECHONET_LITE_CONFIG_DEFAULT();
    cfg.ac_ip = ac_ip;
    cfg.poll_interval_sec = ECHONET_LITE_DEFAULT_POLL_INTERVAL_SEC;
    cfg.debounce_count = ECHONET_LITE_DEFAULT_DEBOUNCE_COUNT;
    cfg.notify_initial_state = true;
    cfg.callback = on_ac_state_changed;
    cfg.user_ctx = nullptr;

    esp_err_t err = echonet_lite_start(&cfg);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "ECHONET Lite AC monitor started (AC IP=%s, target=Node 2 Circulator, interval=%ds, debounce=%d)",
                 ac_ip, ECHONET_LITE_DEFAULT_POLL_INTERVAL_SEC, ECHONET_LITE_DEFAULT_DEBOUNCE_COUNT);
    } else {
        ESP_LOGE(TAG, "Failed to start ECHONET Lite monitor: %s", esp_err_to_name(err));
    }
}

void matter_controller_refresh_ac_ip(void)
{
    if (echonet_lite_is_running()) {
        (void)echonet_lite_stop();
    }
    matter_controller_start_ac_monitor();
}

bool matter_controller_is_ac_monitor_running(void)
{
    return echonet_lite_is_running();
}

int matter_controller_get_ac_power_state(void)
{
    return echonet_lite_get_last_power_state();
}

/* -------------------------------------------------------------------------
 * Matter Event Callback & Target Plug NVS Persistence
 * ------------------------------------------------------------------------- */
static void matter_app_event_cb(const ChipDeviceEvent *event, intptr_t arg)
{
    (void)arg;
    if (!event) {
        return;
    }

    switch (event->Type) {
    case chip::DeviceLayer::DeviceEventType::PublicEventTypes::kInterfaceIpAddressChanged:
        ESP_LOGI(TAG, "Matter interface IP address changed");
        break;
    default:
        break;
    }
}

static esp_err_t load_target_from_nvs(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "No persisted target plugs in NVS yet");
        return ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to open NVS namespace '%s': %s", NVS_NAMESPACE, esp_err_to_name(err));
        return err;
    }

    for (int i = 0; i < MATTER_PLUG_SLOT_COUNT; ++i) {
        const auto &meta = PLUG_SLOT_META[i];
        uint64_t node_id = 0;
        uint16_t endpoint_id = MATTER_PLUG_DEFAULT_ENDPOINT_ID;
        esp_err_t node_err = nvs_get_u64(handle, meta.nvs_key_node_id, &node_id);
        if (nvs_get_u16(handle, meta.nvs_key_ep_id, &endpoint_id) != ESP_OK || endpoint_id == 0) {
            endpoint_id = MATTER_PLUG_DEFAULT_ENDPOINT_ID;
        }

        if (node_err == ESP_OK && node_id != 0) {
            if (s_target_mutex) {
                xSemaphoreTake(s_target_mutex, portMAX_DELAY);
            }
            s_targets[i].node_id = node_id;
            s_targets[i].endpoint_id = endpoint_id;
            s_targets[i].valid = true;
            if (s_target_mutex) {
                xSemaphoreGive(s_target_mutex);
            }
            ESP_LOGI(TAG, "Restored [%s] from NVS: node_id=0x%" PRIX64 " (%" PRIu64 "), endpoint=%u",
                     meta.label, node_id, node_id, endpoint_id);
        } else {
            ESP_LOGI(TAG, "No [%s] Node ID persisted in NVS. Run 'matter esp %s set <node_id> [ep]'",
                     meta.label, meta.cmd_name);
        }
    }

    nvs_close(handle);
    return ESP_OK;
}

esp_err_t matter_controller_set_plug_target(matter_plug_slot_t slot, uint64_t node_id, uint16_t endpoint_id)
{
    if (!is_valid_slot(slot)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (node_id == 0) {
        ESP_LOGE(TAG, "Target Node ID must be non-zero");
        return ESP_ERR_INVALID_ARG;
    }
    if (endpoint_id == 0) {
        endpoint_id = MATTER_PLUG_DEFAULT_ENDPOINT_ID;
    }

    const auto &meta = PLUG_SLOT_META[slot];
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open NVS for writing: %s", esp_err_to_name(err));
        return err;
    }

    err = nvs_set_u64(handle, meta.nvs_key_node_id, node_id);
    if (err == ESP_OK) {
        err = nvs_set_u16(handle, meta.nvs_key_ep_id, endpoint_id);
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to persist [%s] in NVS: %s", meta.label, esp_err_to_name(err));
        return err;
    }

    if (s_target_mutex) {
        xSemaphoreTake(s_target_mutex, portMAX_DELAY);
    }
    s_targets[slot].node_id = node_id;
    s_targets[slot].endpoint_id = endpoint_id;
    s_targets[slot].valid = true;
    if (s_target_mutex) {
        xSemaphoreGive(s_target_mutex);
    }

    ESP_LOGI(TAG, "Saved [%s] to NVS: node_id=0x%" PRIX64 " (%" PRIu64 "), endpoint=%u",
             meta.label, node_id, node_id, endpoint_id);
    return ESP_OK;
}

esp_err_t matter_controller_get_plug_target(matter_plug_slot_t slot, matter_plug_target_t *out)
{
    if (!is_valid_slot(slot) || !out) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_target_mutex) {
        xSemaphoreTake(s_target_mutex, portMAX_DELAY);
    }
    *out = s_targets[slot];
    if (s_target_mutex) {
        xSemaphoreGive(s_target_mutex);
    }
    return ESP_OK;
}

esp_err_t matter_controller_clear_plug_target(matter_plug_slot_t slot)
{
    if (!is_valid_slot(slot)) {
        return ESP_ERR_INVALID_ARG;
    }

    const auto &meta = PLUG_SLOT_META[slot];
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        nvs_erase_key(handle, meta.nvs_key_node_id);
        nvs_erase_key(handle, meta.nvs_key_ep_id);
        err = nvs_commit(handle);
        nvs_close(handle);
    } else if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }

    if (s_target_mutex) {
        xSemaphoreTake(s_target_mutex, portMAX_DELAY);
    }
    s_targets[slot].node_id = 0;
    s_targets[slot].endpoint_id = MATTER_PLUG_DEFAULT_ENDPOINT_ID;
    s_targets[slot].valid = false;
    if (s_target_mutex) {
        xSemaphoreGive(s_target_mutex);
    }

    ESP_LOGI(TAG, "Cleared [%s] configuration", meta.label);
    return err;
}

void matter_controller_register_status_cb(matter_plug_status_cb_t cb, void *ctx)
{
    portENTER_CRITICAL(&s_cb_lock);
    s_status_cb = cb;
    s_status_cb_ctx = ctx;
    portEXIT_CRITICAL(&s_cb_lock);
}

/* -------------------------------------------------------------------------
 * CHIP Thread Dispatch, Retry Logic & Multi-Layer Safety Enforcement
 * ------------------------------------------------------------------------- */
static void dispatch_plug_command(matter_plug_slot_t slot, uint32_t generation,
                                  uint64_t node_id, uint16_t endpoint_id,
                                  matter_plug_cmd_t cmd, uint8_t attempt);

static void retry_timer_cb(chip::System::Layer *system_layer, void *app_state)
{
    (void)system_layer;
    matter_plug_slot_t slot = static_cast<matter_plug_slot_t>(reinterpret_cast<uintptr_t>(app_state));
    if (!is_valid_slot(slot) || !s_pending_retry[slot].active) {
        return;
    }
    plug_retry_state_t retry = s_pending_retry[slot];
    s_pending_retry[slot].active = false;

    if (retry.generation != s_cmd_generation[slot]) {
        ESP_LOGI(TAG, "Dropping superseded retry for [%s] OnOff::%s (gen %" PRIu32 " != %" PRIu32 ")",
                 PLUG_SLOT_META[slot].label, plug_cmd_to_str(retry.cmd),
                 retry.generation, s_cmd_generation[slot]);
        return;
    }

    dispatch_plug_command(slot, retry.generation, retry.node_id, retry.endpoint_id, retry.cmd, retry.next_attempt);
}

static void schedule_retry_if_needed(matter_plug_slot_t slot, uint32_t generation,
                                     uint64_t node_id, uint16_t endpoint_id,
                                     matter_plug_cmd_t cmd, uint8_t attempt)
{
    if (!is_valid_slot(slot)) {
        return;
    }
    const char *slot_label = PLUG_SLOT_META[slot].label;
    const char *cmd_str = plug_cmd_to_str(cmd);

    if (generation != s_cmd_generation[slot]) {
        ESP_LOGI(TAG, "Not retrying superseded [%s] OnOff::%s (gen %" PRIu32 " != %" PRIu32 ")",
                 slot_label, cmd_str, generation, s_cmd_generation[slot]);
        return;
    }

    if (attempt >= PLUG_CMD_MAX_ATTEMPTS) {
        ESP_LOGE(TAG, "Matter [%s] OnOff::%s exhausted all %u attempts -> node=0x%" PRIX64 " ep=%u",
                 slot_label, cmd_str, PLUG_CMD_MAX_ATTEMPTS, node_id, endpoint_id);
        notify_status(slot, cmd, MATTER_PLUG_EVT_FAILED);
        return;
    }

    s_pending_retry[slot] = {
        .generation = generation,
        .node_id = node_id,
        .endpoint_id = endpoint_id,
        .cmd = cmd,
        .next_attempt = static_cast<uint8_t>(attempt + 1),
        .active = true,
    };

    ESP_LOGW(TAG, "Scheduling Matter [%s] OnOff::%s retry in %" PRIu32 " ms (next attempt %u/%u) -> node=0x%" PRIX64 " ep=%u",
             slot_label, cmd_str, PLUG_CMD_RETRY_DELAY_MS, s_pending_retry[slot].next_attempt, PLUG_CMD_MAX_ATTEMPTS,
             node_id, endpoint_id);

    void *slot_arg = reinterpret_cast<void *>(static_cast<uintptr_t>(slot));
    chip::DeviceLayer::SystemLayer().CancelTimer(retry_timer_cb, slot_arg);
    CHIP_ERROR timer_err = chip::DeviceLayer::SystemLayer().StartTimer(
        chip::System::Clock::Milliseconds32(PLUG_CMD_RETRY_DELAY_MS), retry_timer_cb, slot_arg);
    if (timer_err != CHIP_NO_ERROR) {
        s_pending_retry[slot].active = false;
        ESP_LOGE(TAG, "Failed to start retry timer: %" CHIP_ERROR_FORMAT, timer_err.Format());
        notify_status(slot, cmd, MATTER_PLUG_EVT_FAILED);
        return;
    }

    notify_status(slot, cmd, MATTER_PLUG_EVT_RETRYING);
}

class plug_invoke_ctx {
public:
    plug_invoke_ctx(matter_plug_slot_t slot, uint32_t generation, uint64_t node_id,
                    uint16_t endpoint_id, matter_plug_cmd_t cmd, uint8_t attempt)
        : m_slot(slot)
        , m_generation(generation)
        , m_node_id(node_id)
        , m_endpoint_id(endpoint_id)
        , m_cmd(cmd)
        , m_attempt(attempt)
        , m_on_connected_cb(on_device_connected_fcn, this)
        , m_on_conn_failure_cb(on_device_connection_failure_fcn, this)
    {
    }

    chip::Callback::Callback<chip::OnDeviceConnected> &connected_cb() { return m_on_connected_cb; }
    chip::Callback::Callback<chip::OnDeviceConnectionFailure> &conn_failure_cb() { return m_on_conn_failure_cb; }

private:
    static void on_device_connected_fcn(void *context, chip::Messaging::ExchangeManager &exchange_mgr,
                                        const chip::SessionHandle &session_handle)
    {
        auto *self = static_cast<plug_invoke_ctx *>(context);
        matter_plug_slot_t slot = self->m_slot;
        uint32_t generation = self->m_generation;
        uint64_t node_id = self->m_node_id;
        uint16_t endpoint_id = self->m_endpoint_id;
        matter_plug_cmd_t cmd = self->m_cmd;
        uint8_t attempt = self->m_attempt;
        chip::Platform::Delete(self);

        /* Defense-in-depth safety guard immediately prior to Matter IM Invoke */
        if (slot == MATTER_PLUG_NODE1_MACPRO && cmd != MATTER_PLUG_CMD_ON) {
            ESP_LOGE(TAG, "SAFETY BLOCK (CHIP invoke): Node 1 (Mac Pro) strictly forbids OnOff::%s",
                     plug_cmd_to_str(cmd));
            notify_status(slot, cmd, MATTER_PLUG_EVT_REJECTED);
            return;
        }

        const char *slot_label = PLUG_SLOT_META[slot].label;
        const char *cmd_str = plug_cmd_to_str(cmd);

        if (generation != s_cmd_generation[slot]) {
            ESP_LOGI(TAG, "Skipping superseded [%s] OnOff::%s after CASE connect (gen %" PRIu32 " != %" PRIu32 ")",
                     slot_label, cmd_str, generation, s_cmd_generation[slot]);
            return;
        }

        uint32_t command_id = plug_cmd_to_id(cmd);
        chip::OperationalDeviceProxy device_proxy(&exchange_mgr, session_handle);
        chip::app::CommandPathParams command_path = {
            endpoint_id, 0, MATTER_CLUSTER_ON_OFF_ID, command_id,
            chip::app::CommandPathFlags::kEndpointIdValid
        };

        auto on_success = [slot, generation, node_id, endpoint_id, cmd, attempt](
                              void *ctx, const chip::app::ConcreteCommandPath &path,
                              const chip::app::StatusIB &status, chip::TLV::TLVReader *response_data) {
            (void)ctx;
            (void)path;
            (void)response_data;
            const char *s_lbl = PLUG_SLOT_META[slot].label;
            const char *c_str = plug_cmd_to_str(cmd);
            if (status.IsSuccess()) {
                ESP_LOGI(TAG, "Matter [%s] OnOff::%s SUCCEEDED -> node=0x%" PRIX64 " ep=%u (attempt %u/%u)",
                         s_lbl, c_str, node_id, endpoint_id, attempt, PLUG_CMD_MAX_ATTEMPTS);
                if (generation == s_cmd_generation[slot]) {
                    notify_status(slot, cmd, MATTER_PLUG_EVT_SUCCESS);
                }
            } else {
                ESP_LOGW(TAG, "Matter [%s] OnOff::%s returned IM status 0x%02X -> node=0x%" PRIX64 " ep=%u (attempt %u/%u)",
                         s_lbl, c_str, static_cast<unsigned>(status.mStatus), node_id, endpoint_id,
                         attempt, PLUG_CMD_MAX_ATTEMPTS);
                schedule_retry_if_needed(slot, generation, node_id, endpoint_id, cmd, attempt);
            }
        };

        auto on_error = [slot, generation, node_id, endpoint_id, cmd, attempt](void *ctx, CHIP_ERROR error) {
            (void)ctx;
            ESP_LOGW(TAG, "Matter [%s] OnOff::%s FAILED -> node=0x%" PRIX64 " ep=%u (attempt %u/%u): %" CHIP_ERROR_FORMAT,
                     PLUG_SLOT_META[slot].label, plug_cmd_to_str(cmd), node_id, endpoint_id,
                     attempt, PLUG_CMD_MAX_ATTEMPTS, error.Format());
            schedule_retry_if_needed(slot, generation, node_id, endpoint_id, cmd, attempt);
        };

        esp_err_t err = esp_matter::client::interaction::invoke::send_request(
            nullptr, &device_proxy, command_path, "{}", on_success, on_error, chip::NullOptional);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Matter [%s] OnOff::%s send_request failed (%s) -> node=0x%" PRIX64 " ep=%u (attempt %u/%u)",
                     slot_label, cmd_str, esp_err_to_name(err), node_id, endpoint_id, attempt, PLUG_CMD_MAX_ATTEMPTS);
            schedule_retry_if_needed(slot, generation, node_id, endpoint_id, cmd, attempt);
        }
    }

    static void on_device_connection_failure_fcn(void *context, const chip::ScopedNodeId &peer_id, CHIP_ERROR error)
    {
        (void)peer_id;
        auto *self = static_cast<plug_invoke_ctx *>(context);
        matter_plug_slot_t slot = self->m_slot;
        uint32_t generation = self->m_generation;
        uint64_t node_id = self->m_node_id;
        uint16_t endpoint_id = self->m_endpoint_id;
        matter_plug_cmd_t cmd = self->m_cmd;
        uint8_t attempt = self->m_attempt;
        chip::Platform::Delete(self);

        ESP_LOGW(TAG, "Matter CASE connection FAILED for [%s] OnOff::%s -> node=0x%" PRIX64 " ep=%u (attempt %u/%u): %" CHIP_ERROR_FORMAT,
                 PLUG_SLOT_META[slot].label, plug_cmd_to_str(cmd), node_id, endpoint_id,
                 attempt, PLUG_CMD_MAX_ATTEMPTS, error.Format());
        schedule_retry_if_needed(slot, generation, node_id, endpoint_id, cmd, attempt);
    }

    matter_plug_slot_t m_slot;
    uint32_t m_generation;
    uint64_t m_node_id;
    uint16_t m_endpoint_id;
    matter_plug_cmd_t m_cmd;
    uint8_t m_attempt;
    chip::Callback::Callback<chip::OnDeviceConnected> m_on_connected_cb;
    chip::Callback::Callback<chip::OnDeviceConnectionFailure> m_on_conn_failure_cb;
};

static void dispatch_plug_command(matter_plug_slot_t slot, uint32_t generation,
                                  uint64_t node_id, uint16_t endpoint_id,
                                  matter_plug_cmd_t cmd, uint8_t attempt)
{
    /* Defense-in-depth CHIP thread safety guard before CASE GetConnectedDevice */
    if (slot == MATTER_PLUG_NODE1_MACPRO && cmd != MATTER_PLUG_CMD_ON) {
        ESP_LOGE(TAG, "SAFETY BLOCK (CHIP dispatch): Node 1 (Mac Pro) strictly forbids OnOff::%s",
                 plug_cmd_to_str(cmd));
        notify_status(slot, cmd, MATTER_PLUG_EVT_REJECTED);
        return;
    }
    if (!is_cmd_permitted(slot, cmd)) {
        ESP_LOGE(TAG, "SAFETY BLOCK (CHIP dispatch): cmd=%d not permitted for slot=%d",
                 static_cast<int>(cmd), static_cast<int>(slot));
        notify_status(slot, cmd, MATTER_PLUG_EVT_REJECTED);
        return;
    }

    uint32_t command_id = plug_cmd_to_id(cmd);
    const char *slot_label = PLUG_SLOT_META[slot].label;
    const char *cmd_str = plug_cmd_to_str(cmd);

    ESP_LOGI(TAG, "Sending Matter [%s] OnOff::%s (cluster=0x%04X, cmd=0x%02" PRIX32 ") -> node=0x%" PRIX64 " ep=%u (attempt %u/%u)",
             slot_label, cmd_str, MATTER_CLUSTER_ON_OFF_ID, command_id, node_id, endpoint_id, attempt, PLUG_CMD_MAX_ATTEMPTS);

    auto *ctx = chip::Platform::New<plug_invoke_ctx>(slot, generation, node_id, endpoint_id, cmd, attempt);
    if (!ctx) {
        ESP_LOGE(TAG, "Out of memory allocating plug_invoke_ctx");
        schedule_retry_if_needed(slot, generation, node_id, endpoint_id, cmd, attempt);
        return;
    }

    auto &controller_instance = esp_matter::controller::matter_controller_client::get_instance();
#ifdef CONFIG_ESP_MATTER_COMMISSIONER_ENABLE
    CHIP_ERROR err = controller_instance.get_commissioner()->GetConnectedDevice(
        node_id, &ctx->connected_cb(), &ctx->conn_failure_cb());
#else
    CHIP_ERROR err = controller_instance.get_controller()->GetConnectedDevice(
        node_id, &ctx->connected_cb(), &ctx->conn_failure_cb());
#endif
    if (err != CHIP_NO_ERROR) {
        chip::Platform::Delete(ctx);
        ESP_LOGW(TAG, "GetConnectedDevice failed for [%s] OnOff::%s -> node=0x%" PRIX64 " ep=%u (attempt %u/%u): %" CHIP_ERROR_FORMAT,
                 slot_label, cmd_str, node_id, endpoint_id, attempt, PLUG_CMD_MAX_ATTEMPTS, err.Format());
        schedule_retry_if_needed(slot, generation, node_id, endpoint_id, cmd, attempt);
    }
}

static void plug_cmd_work_handler(intptr_t arg)
{
    plug_cmd_work_t *work = reinterpret_cast<plug_cmd_work_t *>(arg);
    if (!work) {
        return;
    }

    matter_plug_slot_t slot = work->slot;
    uint64_t node_id = work->node_id;
    uint16_t endpoint_id = work->endpoint_id;
    matter_plug_cmd_t cmd = work->cmd;
    delete work;

    if (!is_valid_slot(slot)) {
        return;
    }

    /* Defense-in-depth CHIP thread safety guard on work queue entry */
    if (slot == MATTER_PLUG_NODE1_MACPRO && cmd != MATTER_PLUG_CMD_ON) {
        ESP_LOGE(TAG, "SAFETY BLOCK (CHIP work): Node 1 (Mac Pro) strictly forbids OnOff::%s",
                 plug_cmd_to_str(cmd));
        notify_status(slot, cmd, MATTER_PLUG_EVT_REJECTED);
        return;
    }

    void *slot_arg = reinterpret_cast<void *>(static_cast<uintptr_t>(slot));
    chip::DeviceLayer::SystemLayer().CancelTimer(retry_timer_cb, slot_arg);
    s_pending_retry[slot].active = false;
    s_cmd_generation[slot]++;

    dispatch_plug_command(slot, s_cmd_generation[slot], node_id, endpoint_id, cmd, 1);
}

esp_err_t matter_controller_send_plug_cmd(matter_plug_slot_t slot, matter_plug_cmd_t cmd)
{
    if (!is_valid_slot(slot) || !is_valid_cmd(cmd)) {
        return ESP_ERR_INVALID_ARG;
    }

    /* MANDATORY SAFETY GUARD: Node 1 (Mac Pro) is STRICTLY OFF->ON ONE-WAY ONLY! */
    if (slot == MATTER_PLUG_NODE1_MACPRO && cmd != MATTER_PLUG_CMD_ON) {
        ESP_LOGE(TAG, "SAFETY BLOCK: Node 1 (Mac Pro) strictly forbids OnOff::%s (OFF->ON one-way ONLY)",
                 plug_cmd_to_str(cmd));
        notify_status(slot, cmd, MATTER_PLUG_EVT_REJECTED);
        return ESP_ERR_NOT_ALLOWED;
    }

    matter_plug_target_t target;
    matter_controller_get_plug_target(slot, &target);

    if (!target.valid || target.node_id == 0) {
        ESP_LOGW(TAG, "Cannot send [%s] OnOff::%s: target plug Node ID is not set. "
                      "Run 'matter esp %s set <node_id> [endpoint_id]'",
                 PLUG_SLOT_META[slot].label, plug_cmd_to_str(cmd), PLUG_SLOT_META[slot].cmd_name);
        notify_status(slot, cmd, MATTER_PLUG_EVT_FAILED);
        return ESP_ERR_INVALID_STATE;
    }

    plug_cmd_work_t *work = new (std::nothrow) plug_cmd_work_t{
        .slot = slot,
        .node_id = target.node_id,
        .endpoint_id = target.endpoint_id,
        .cmd = cmd,
    };
    if (!work) {
        ESP_LOGE(TAG, "Out of memory allocating plug command work item");
        notify_status(slot, cmd, MATTER_PLUG_EVT_FAILED);
        return ESP_ERR_NO_MEM;
    }

    notify_status(slot, cmd, MATTER_PLUG_EVT_SENDING);

    CHIP_ERROR chip_err = chip::DeviceLayer::PlatformMgr().ScheduleWork(
        plug_cmd_work_handler, reinterpret_cast<intptr_t>(work));
    if (chip_err != CHIP_NO_ERROR) {
        ESP_LOGE(TAG, "Failed to schedule Matter work: %" CHIP_ERROR_FORMAT, chip_err.Format());
        delete work;
        notify_status(slot, cmd, MATTER_PLUG_EVT_FAILED);
        return ESP_FAIL;
    }

    return ESP_OK;
}

#if CONFIG_ESP_MATTER_COMMISSIONER_ENABLE
static void on_commissioning_success(chip::ScopedNodeId peer_id)
{
    (void)peer_id;
    ESP_LOGI(TAG, "Commissioning completed successfully! Save your target plug with:");
    ESP_LOGI(TAG, "  Node 1 (Mac Pro, 1-way ON ONLY):     matter esp target set <node_id> [endpoint_id]");
    ESP_LOGI(TAG, "  Node 2 (Circulator, ON/OFF + AC):    matter esp target2 set <node_id> [endpoint_id]");
}

static void on_commissioning_failure(
    chip::ScopedNodeId peer_id, CHIP_ERROR error, chip::Controller::CommissioningStage stage,
    std::optional<chip::Credentials::AttestationVerificationResult> additional_err_info)
{
    (void)peer_id;
    (void)additional_err_info;
    ESP_LOGE(TAG, "Commissioning failed at stage %d: %" CHIP_ERROR_FORMAT,
             static_cast<int>(stage), error.Format());
}
#endif // CONFIG_ESP_MATTER_COMMISSIONER_ENABLE

/* -------------------------------------------------------------------------
 * CHIP Shell Console Commands
 * ------------------------------------------------------------------------- */
#if CONFIG_ENABLE_CHIP_SHELL
static esp_matter::console::engine s_target_console;
static esp_matter::console::engine s_target2_console;
static esp_matter::console::engine s_ac_console;

static esp_err_t target_set_slot_handler(matter_plug_slot_t slot, int argc, char **argv)
{
    const auto &meta = PLUG_SLOT_META[slot];
    if (argc < 1 || argc > 2) {
        ESP_LOGE(TAG, "Usage: matter esp %s set <node_id> [endpoint_id]", meta.cmd_name);
        return ESP_ERR_INVALID_ARG;
    }

    char *endptr = nullptr;
    uint64_t node_id = strtoull(argv[0], &endptr, 0);
    if (!endptr || *endptr != '\0' || node_id == 0) {
        ESP_LOGE(TAG, "Invalid node_id '%s' (use decimal or 0x hex, non-zero)", argv[0]);
        return ESP_ERR_INVALID_ARG;
    }

    uint16_t endpoint_id = MATTER_PLUG_DEFAULT_ENDPOINT_ID;
    if (argc == 2) {
        unsigned long ep = strtoul(argv[1], &endptr, 0);
        if (!endptr || *endptr != '\0' || ep == 0 || ep > 0xFFFF) {
            ESP_LOGE(TAG, "Invalid endpoint_id '%s'", argv[1]);
            return ESP_ERR_INVALID_ARG;
        }
        endpoint_id = static_cast<uint16_t>(ep);
    }

    return matter_controller_set_plug_target(slot, node_id, endpoint_id);
}

static esp_err_t target_show_slot_handler(matter_plug_slot_t slot)
{
    const auto &meta = PLUG_SLOT_META[slot];
    matter_plug_target_t target;
    matter_controller_get_plug_target(slot, &target);

    if (target.valid) {
        ESP_LOGI(TAG, "Target plug [%s]: node_id=0x%" PRIX64 " (%" PRIu64 "), endpoint=%u",
                 meta.label, target.node_id, target.node_id, target.endpoint_id);
    } else {
        ESP_LOGI(TAG, "Target plug [%s]: <not set> (use: matter esp %s set <node_id> [endpoint_id])",
                 meta.label, meta.cmd_name);
    }
    return ESP_OK;
}

static esp_err_t target_test_slot_handler(matter_plug_slot_t slot, int argc, char **argv)
{
    const auto &meta = PLUG_SLOT_META[slot];

    /* Layer 4 Safety Guard: Node 1 (Mac Pro) strictly accepts ONLY 'on' / '1' */
    if (slot == MATTER_PLUG_NODE1_MACPRO) {
        if (argc != 1) {
            ESP_LOGE(TAG, "Usage: matter esp target test <on>  (Node 1: Mac Pro is 1-way ON ONLY)");
            return ESP_ERR_INVALID_ARG;
        }
        if (strcmp(argv[0], "on") == 0 || strcmp(argv[0], "1") == 0) {
            return matter_controller_send_plug_cmd(MATTER_PLUG_NODE1_MACPRO, MATTER_PLUG_CMD_ON);
        }
        if (strcmp(argv[0], "off") == 0 || strcmp(argv[0], "0") == 0 ||
            strcmp(argv[0], "toggle") == 0 || strcmp(argv[0], "2") == 0) {
            ESP_LOGE(TAG, "SAFETY BLOCK: Node 1 (Mac Pro) is strictly 1-way OFF->ON ONLY! Command '%s' is forbidden.",
                     argv[0]);
            notify_status(MATTER_PLUG_NODE1_MACPRO,
                          (strcmp(argv[0], "toggle") == 0 || strcmp(argv[0], "2") == 0)
                              ? MATTER_PLUG_CMD_TOGGLE
                              : MATTER_PLUG_CMD_OFF,
                          MATTER_PLUG_EVT_REJECTED);
            return ESP_ERR_NOT_ALLOWED;
        }
        ESP_LOGE(TAG, "Invalid argument '%s'. Usage: matter esp target test <on>  (Node 1: Mac Pro is 1-way ON ONLY)",
                 argv[0]);
        return ESP_ERR_INVALID_ARG;
    }

    /* Node 2 (Circulator): bidirectional ON / OFF / TOGGLE */
    if (argc != 1) {
        ESP_LOGE(TAG, "Usage: matter esp %s test <on|off|toggle>", meta.cmd_name);
        return ESP_ERR_INVALID_ARG;
    }

    if (strcmp(argv[0], "on") == 0 || strcmp(argv[0], "1") == 0) {
        return matter_controller_send_plug_cmd(slot, MATTER_PLUG_CMD_ON);
    }
    if (strcmp(argv[0], "off") == 0 || strcmp(argv[0], "0") == 0) {
        return matter_controller_send_plug_cmd(slot, MATTER_PLUG_CMD_OFF);
    }
    if (strcmp(argv[0], "toggle") == 0 || strcmp(argv[0], "2") == 0) {
        return matter_controller_send_plug_cmd(slot, MATTER_PLUG_CMD_TOGGLE);
    }

    ESP_LOGE(TAG, "Invalid argument '%s'. Usage: matter esp %s test <on|off|toggle>", argv[0], meta.cmd_name);
    return ESP_ERR_INVALID_ARG;
}

static esp_err_t target_set_handler(int argc, char **argv) { return target_set_slot_handler(MATTER_PLUG_NODE1_MACPRO, argc, argv); }
static esp_err_t target_show_handler(int argc, char **argv) { (void)argc; (void)argv; return target_show_slot_handler(MATTER_PLUG_NODE1_MACPRO); }
static esp_err_t target_clear_handler(int argc, char **argv) { (void)argc; (void)argv; return matter_controller_clear_plug_target(MATTER_PLUG_NODE1_MACPRO); }
static esp_err_t target_test_handler(int argc, char **argv) { return target_test_slot_handler(MATTER_PLUG_NODE1_MACPRO, argc, argv); }

static esp_err_t target2_set_handler(int argc, char **argv) { return target_set_slot_handler(MATTER_PLUG_NODE2_CIRCULATOR, argc, argv); }
static esp_err_t target2_show_handler(int argc, char **argv) { (void)argc; (void)argv; return target_show_slot_handler(MATTER_PLUG_NODE2_CIRCULATOR); }
static esp_err_t target2_clear_handler(int argc, char **argv) { (void)argc; (void)argv; return matter_controller_clear_plug_target(MATTER_PLUG_NODE2_CIRCULATOR); }
static esp_err_t target2_test_handler(int argc, char **argv) { return target_test_slot_handler(MATTER_PLUG_NODE2_CIRCULATOR, argc, argv); }

static esp_err_t ac_set_handler(int argc, char **argv)
{
    if (argc != 1) {
        ESP_LOGE(TAG, "Usage: matter esp ac set <ipv4_address>");
        return ESP_ERR_INVALID_ARG;
    }

    struct in_addr addr;
    if (inet_pton(AF_INET, argv[0], &addr) != 1) {
        ESP_LOGE(TAG, "Invalid IPv4 address: '%s'", argv[0]);
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = app_config_set_ac_ip(argv[0]);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to save AC IP to NVS: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "Saved AC IP '%s' to NVS (linked to Node 2: Circulator)", argv[0]);
    matter_controller_refresh_ac_ip();
    return ESP_OK;
}

static esp_err_t ac_show_handler(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    char ac_ip[INET_ADDRSTRLEN] = {0};
    bool has_ip = (app_config_get_ac_ip(ac_ip, sizeof(ac_ip)) == ESP_OK && ac_ip[0] != '\0');
    ESP_LOGI(TAG, "AC IP: %s, running=%s, state=%s (linked to Node 2: Circulator)",
             has_ip ? ac_ip : "<unset>",
             echonet_lite_is_running() ? "yes" : "no",
             echonet_ac_state_to_str(echonet_lite_get_state()));
    return ESP_OK;
}

static esp_err_t ac_clear_handler(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    esp_err_t err = app_config_set_ac_ip("");
    matter_controller_refresh_ac_ip();
    ESP_LOGI(TAG, "Cleared AC IP from NVS and stopped ECHONET Lite monitor");
    return err;
}

static esp_err_t target_dispatch(int argc, char **argv)
{
    if (argc <= 0) {
        s_target_console.for_each_command(esp_matter::console::print_description, nullptr);
        return ESP_OK;
    }
    return s_target_console.exec_command(argc, argv);
}

static esp_err_t target2_dispatch(int argc, char **argv)
{
    if (argc <= 0) {
        s_target2_console.for_each_command(esp_matter::console::print_description, nullptr);
        return ESP_OK;
    }
    return s_target2_console.exec_command(argc, argv);
}

static esp_err_t ac_dispatch(int argc, char **argv)
{
    if (argc <= 0) {
        s_ac_console.for_each_command(esp_matter::console::print_description, nullptr);
        return ESP_OK;
    }
    return s_ac_console.exec_command(argc, argv);
}

static esp_err_t register_custom_commands(void)
{
    static const esp_matter::console::command_t sub_cmds[] = {
        {
            .name = "set",
            .description = "Save Node 1 (Mac Pro, 1-way ON ONLY) Node ID & endpoint. Usage: matter esp target set <node_id> [endpoint_id]",
            .handler = target_set_handler,
        },
        {
            .name = "show",
            .description = "Show Node 1 (Mac Pro, 1-way ON ONLY) Node ID & endpoint. Usage: matter esp target show",
            .handler = target_show_handler,
        },
        {
            .name = "clear",
            .description = "Clear Node 1 (Mac Pro) from NVS. Usage: matter esp target clear",
            .handler = target_clear_handler,
        },
        {
            .name = "test",
            .description = "Send ON to Node 1 (Mac Pro, 1-way ON ONLY; off/toggle forbidden). Usage: matter esp target test <on>",
            .handler = target_test_handler,
        },
    };

    static const esp_matter::console::command_t sub_cmds2[] = {
        {
            .name = "set",
            .description = "Save Node 2 (Circulator, ON/OFF + AC linked) Node ID & endpoint. Usage: matter esp target2 set <node_id> [endpoint_id]",
            .handler = target2_set_handler,
        },
        {
            .name = "show",
            .description = "Show Node 2 (Circulator, ON/OFF + AC linked) Node ID & endpoint. Usage: matter esp target2 show",
            .handler = target2_show_handler,
        },
        {
            .name = "clear",
            .description = "Clear Node 2 (Circulator) from NVS. Usage: matter esp target2 clear",
            .handler = target2_clear_handler,
        },
        {
            .name = "test",
            .description = "Send OnOff command to Node 2 (Circulator). Usage: matter esp target2 test <on|off|toggle>",
            .handler = target2_test_handler,
        },
    };

    static const esp_matter::console::command_t ac_sub_cmds[] = {
        {
            .name = "set",
            .description = "Save AC IPv4 in NVS & start monitor (linked to Node 2: Circulator). Usage: matter esp ac set <ipv4>",
            .handler = ac_set_handler,
        },
        {
            .name = "show",
            .description = "Show AC IP and confirmed ECHONET Lite state. Usage: matter esp ac show",
            .handler = ac_show_handler,
        },
        {
            .name = "status",
            .description = "Alias for 'ac show'. Usage: matter esp ac status",
            .handler = ac_show_handler,
        },
        {
            .name = "clear",
            .description = "Clear AC IP from NVS & stop monitor. Usage: matter esp ac clear",
            .handler = ac_clear_handler,
        },
    };

    static const esp_matter::console::command_t top_cmds[] = {
        {
            .name = "target",
            .description = "Node 1: Mac Pro (1-way ON ONLY). Usage: matter esp target <set|show|clear|test>",
            .handler = target_dispatch,
        },
        {
            .name = "target2",
            .description = "Node 2: Circulator (ON/OFF + AC linked). Usage: matter esp target2 <set|show|clear|test>",
            .handler = target2_dispatch,
        },
        {
            .name = "ac",
            .description = "ECHONET Lite AC monitor (linked to Node 2: Circulator). Usage: matter esp ac <set|show|status|clear>",
            .handler = ac_dispatch,
        },
    };

    s_target_console.register_commands(sub_cmds, sizeof(sub_cmds) / sizeof(sub_cmds[0]));
    s_target2_console.register_commands(sub_cmds2, sizeof(sub_cmds2) / sizeof(sub_cmds2[0]));
    s_ac_console.register_commands(ac_sub_cmds, sizeof(ac_sub_cmds) / sizeof(ac_sub_cmds[0]));
    return esp_matter::console::add_commands(top_cmds, sizeof(top_cmds) / sizeof(top_cmds[0]));
}
#endif // CONFIG_ENABLE_CHIP_SHELL

esp_err_t matter_controller_init(void)
{
    if (!s_target_mutex) {
        s_target_mutex = xSemaphoreCreateMutex();
        if (!s_target_mutex) {
            ESP_LOGE(TAG, "Failed to create target mutex");
            return ESP_ERR_NO_MEM;
        }
    }

    load_target_from_nvs();

#if CONFIG_ENABLE_CHIP_SHELL
    esp_matter::console::diagnostics_register_commands();
    esp_matter::console::factoryreset_register_commands();
#if CONFIG_ESP_MATTER_CONTROLLER_ENABLE
    esp_matter::console::controller_register_commands();
#endif // CONFIG_ESP_MATTER_CONTROLLER_ENABLE
    register_custom_commands();
#endif // CONFIG_ENABLE_CHIP_SHELL

    esp_err_t err = esp_matter::start(matter_app_event_cb);
    ABORT_APP_ON_FAILURE(err == ESP_OK, ESP_LOGE(TAG, "Failed to start Matter stack: %s", esp_err_to_name(err)));

#if CONFIG_ESP_MATTER_COMMISSIONER_ENABLE
    esp_matter::lock::chip_stack_lock(portMAX_DELAY);
    esp_err_t client_err = esp_matter::controller::matter_controller_client::get_instance().init(
        CONTROLLER_NODE_ID, CONTROLLER_FABRIC_ID, CONTROLLER_LISTEN_PORT);
    if (client_err == ESP_OK) {
        client_err = esp_matter::controller::matter_controller_client::get_instance().setup_commissioner();
    }
    if (client_err == ESP_OK) {
        esp_matter::controller::pairing_command_callbacks_t pairing_cbs = {
            .pase_callback = nullptr,
            .commissioning_success_callback = on_commissioning_success,
            .commissioning_failure_callback = on_commissioning_failure,
        };
        esp_matter::controller::pairing_command::get_instance().set_callbacks(pairing_cbs);
    }
    esp_matter::lock::chip_stack_unlock();

    if (client_err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize Matter commissioner: %s", esp_err_to_name(client_err));
        return client_err;
    }
    ESP_LOGI(TAG, "Matter Controller & Commissioner ready (controller node=%" PRIu64 ", fabric=%" PRIu64 ")",
             CONTROLLER_NODE_ID, CONTROLLER_FABRIC_ID);
#endif // CONFIG_ESP_MATTER_COMMISSIONER_ENABLE

#if CONFIG_ENABLE_CHIP_SHELL
    esp_matter::console::init();
#endif // CONFIG_ENABLE_CHIP_SHELL

    return ESP_OK;
}
