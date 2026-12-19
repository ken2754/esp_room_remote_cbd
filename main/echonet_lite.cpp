#include "echonet_lite.h"

#include <atomic>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

namespace {

static const char *TAG = "echonet_lite";

// ECHONET Lite protocol constants
constexpr uint8_t EHD1_ECHONET_LITE = 0x10;
constexpr uint8_t EHD2_FORMAT1      = 0x81;

// SEOJ: Controller (0x05FF01)
constexpr uint8_t SEOJ_CLASS_GROUP  = 0x05;
constexpr uint8_t SEOJ_CLASS_CODE   = 0xFF;
constexpr uint8_t SEOJ_INSTANCE     = 0x01;

// DEOJ: Home Air Conditioner (0x013001)
constexpr uint8_t AC_CLASS_GROUP    = 0x01;
constexpr uint8_t AC_CLASS_CODE     = 0x30;
constexpr uint8_t AC_INSTANCE       = 0x01;

// ECHONET Lite Service (ESV)
constexpr uint8_t ESV_GET           = 0x62;
constexpr uint8_t ESV_GET_RES       = 0x72;
constexpr uint8_t ESV_GET_SNA       = 0x52;

// Property: Operation Status (EPC = 0x80)
constexpr uint8_t EPC_OP_STATUS     = 0x80;
constexpr uint8_t EDT_OP_STATUS_ON  = 0x30;
constexpr uint8_t EDT_OP_STATUS_OFF = 0x31;

constexpr size_t ECHONET_REQ_FRAME_LEN = 14;
constexpr size_t ECHONET_MIN_HDR_LEN   = 12;
constexpr size_t ECHONET_RX_BUF_SIZE   = 256;
constexpr int    MAX_DRAIN_PACKETS     = 16;

struct echonet_runtime_t {
    char ac_ip[INET_ADDRSTRLEN];
    struct sockaddr_in dest_addr;
    uint32_t poll_interval_sec;
    uint8_t debounce_count;
    uint32_t recv_timeout_ms;
    bool notify_initial_state;
    echonet_lite_state_cb_t callback;
    void *user_ctx;
    TaskHandle_t task_handle = nullptr;
    std::atomic<bool> stop_requested{false};
    std::atomic<int> confirmed_state{static_cast<int>(ECHONET_AC_STATE_UNKNOWN)};
};

static echonet_runtime_t s_ctx;

static int create_and_bind_socket(uint32_t recv_timeout_ms)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "socket() failed: errno=%d (%s)", errno, strerror(errno));
        return -1;
    }

    int reuse = 1;
    if (setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0) {
        ESP_LOGW(TAG, "setsockopt(SO_REUSEADDR) failed: errno=%d (%s)", errno, strerror(errno));
    }

    struct timeval tv = {};
    tv.tv_sec  = static_cast<time_t>(recv_timeout_ms / 1000);
    tv.tv_usec = static_cast<suseconds_t>((recv_timeout_ms % 1000) * 1000);
    if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
        ESP_LOGW(TAG, "setsockopt(SO_RCVTIMEO) failed: errno=%d (%s)", errno, strerror(errno));
    }

    struct sockaddr_in local_addr = {};
    local_addr.sin_family      = AF_INET;
    local_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    local_addr.sin_port        = htons(ECHONET_LITE_UDP_PORT);

    if (bind(sock, reinterpret_cast<struct sockaddr *>(&local_addr), sizeof(local_addr)) < 0) {
        ESP_LOGE(TAG, "bind(0.0.0.0:%u) failed: errno=%d (%s)",
                 ECHONET_LITE_UDP_PORT, errno, strerror(errno));
        close(sock);
        return -1;
    }

    ESP_LOGI(TAG, "UDP socket bound to 0.0.0.0:%u", ECHONET_LITE_UDP_PORT);
    return sock;
}

static void drain_rx_buffer(int sock)
{
    uint8_t discard[ECHONET_RX_BUF_SIZE];
    for (int i = 0; i < MAX_DRAIN_PACKETS; ++i) {
        ssize_t n = recvfrom(sock, discard, sizeof(discard), MSG_DONTWAIT, nullptr, nullptr);
        if (n < 0) {
            break;
        }
        ESP_LOGD(TAG, "Drained stale UDP packet (%d bytes)", static_cast<int>(n));
    }
}

static bool parse_op_status_response(const uint8_t *buf,
                                     size_t len,
                                     uint16_t expected_tid,
                                     echonet_ac_state_t *out_state)
{
    if (len < ECHONET_MIN_HDR_LEN) {
        return false;
    }

    if (buf[0] != EHD1_ECHONET_LITE || buf[1] != EHD2_FORMAT1) {
        return false;
    }

    uint16_t tid = static_cast<uint16_t>((static_cast<uint16_t>(buf[2]) << 8) | buf[3]);
    if (tid != expected_tid) {
        return false;
    }

    if (buf[4] != AC_CLASS_GROUP || buf[5] != AC_CLASS_CODE || buf[6] != AC_INSTANCE) {
        return false;
    }

    uint8_t esv = buf[10];
    if (esv != ESV_GET_RES) {
        if (esv == ESV_GET_SNA) {
            ESP_LOGW(TAG, "AC returned Get_SNA (0x52) for TID 0x%04X", tid);
        }
        return false;
    }

    uint8_t opc = buf[11];
    if (opc < 1) {
        return false;
    }

    size_t offset = ECHONET_MIN_HDR_LEN;
    for (uint8_t i = 0; i < opc; ++i) {
        if (offset + 2 > len) {
            return false;
        }
        uint8_t epc = buf[offset];
        uint8_t pdc = buf[offset + 1];
        offset += 2;

        if (offset + pdc > len) {
            return false;
        }

        if (epc == EPC_OP_STATUS) {
            if (pdc != 1) {
                return false;
            }
            uint8_t edt = buf[offset];
            if (edt == EDT_OP_STATUS_ON) {
                *out_state = ECHONET_AC_STATE_ON;
                return true;
            }
            if (edt == EDT_OP_STATUS_OFF) {
                *out_state = ECHONET_AC_STATE_OFF;
                return true;
            }
            return false;
        }

        offset += pdc;
    }

    return false;
}

static bool poll_ac_once(int sock, uint16_t tid, echonet_ac_state_t *out_state)
{
    const uint8_t req[ECHONET_REQ_FRAME_LEN] = {
        EHD1_ECHONET_LITE,
        EHD2_FORMAT1,
        static_cast<uint8_t>((tid >> 8) & 0xFF),
        static_cast<uint8_t>(tid & 0xFF),
        SEOJ_CLASS_GROUP,
        SEOJ_CLASS_CODE,
        SEOJ_INSTANCE,
        AC_CLASS_GROUP,
        AC_CLASS_CODE,
        AC_INSTANCE,
        ESV_GET,
        0x01,
        EPC_OP_STATUS,
        0x00,
    };

    drain_rx_buffer(sock);

    ssize_t sent = sendto(sock,
                          req,
                          sizeof(req),
                          0,
                          reinterpret_cast<const struct sockaddr *>(&s_ctx.dest_addr),
                          sizeof(s_ctx.dest_addr));
    if (sent != static_cast<ssize_t>(sizeof(req))) {
        ESP_LOGW(TAG, "sendto(%s:%u) failed: sent=%d errno=%d (%s)",
                 s_ctx.ac_ip, ECHONET_LITE_UDP_PORT, static_cast<int>(sent), errno, strerror(errno));
        return false;
    }

    const int64_t deadline_us = esp_timer_get_time() + static_cast<int64_t>(s_ctx.recv_timeout_ms) * 1000LL;
    uint8_t rx_buf[ECHONET_RX_BUF_SIZE];

    while (!s_ctx.stop_requested.load()) {
        int64_t remaining_us = deadline_us - esp_timer_get_time();
        if (remaining_us <= 0) {
            ESP_LOGW(TAG, "Receive timeout waiting for AC response (TID=0x%04X)", tid);
            return false;
        }

        struct timeval tv = {};
        tv.tv_sec  = static_cast<time_t>(remaining_us / 1000000LL);
        tv.tv_usec = static_cast<suseconds_t>(remaining_us % 1000000LL);
        if (tv.tv_sec == 0 && tv.tv_usec < 1000) {
            tv.tv_usec = 1000;
        }
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        struct sockaddr_in src_addr = {};
        socklen_t src_len = sizeof(src_addr);
        ssize_t n = recvfrom(sock,
                             rx_buf,
                             sizeof(rx_buf),
                             0,
                             reinterpret_cast<struct sockaddr *>(&src_addr),
                             &src_len);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                ESP_LOGW(TAG, "Receive timeout waiting for AC response (TID=0x%04X)", tid);
                return false;
            }
            if (errno == EINTR) {
                continue;
            }
            ESP_LOGW(TAG, "recvfrom() error: errno=%d (%s)", errno, strerror(errno));
            return false;
        }

        if (src_addr.sin_addr.s_addr != s_ctx.dest_addr.sin_addr.s_addr) {
            continue;
        }

        if (parse_op_status_response(rx_buf, static_cast<size_t>(n), tid, out_state)) {
            uint8_t edt = (*out_state == ECHONET_AC_STATE_ON) ? EDT_OP_STATUS_ON : EDT_OP_STATUS_OFF;
            ESP_LOGI(TAG, "Poll OK (TID=0x%04X): EDT=0x%02X (%s)",
                     tid, edt, echonet_ac_state_to_str(*out_state));
            return true;
        }
    }

    return false;
}

static void echonet_task(void *arg)
{
    (void)arg;

    ESP_LOGI(TAG, "ECHONET Lite monitor started (target=%s:%u, poll=%lus, debounce=%u, timeout=%lums, notify_initial=%s)",
             s_ctx.ac_ip,
             ECHONET_LITE_UDP_PORT,
             static_cast<unsigned long>(s_ctx.poll_interval_sec),
             static_cast<unsigned>(s_ctx.debounce_count),
             static_cast<unsigned long>(s_ctx.recv_timeout_ms),
             s_ctx.notify_initial_state ? "true" : "false");

    int sock = -1;
    uint16_t tid = 1;

    echonet_ac_state_t confirmed_state = ECHONET_AC_STATE_UNKNOWN;
    echonet_ac_state_t candidate_state = ECHONET_AC_STATE_UNKNOWN;
    uint8_t candidate_count = 0;

    while (!s_ctx.stop_requested.load()) {
        if (sock < 0) {
            sock = create_and_bind_socket(s_ctx.recv_timeout_ms);
            if (sock < 0) {
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(s_ctx.poll_interval_sec * 1000U));
                continue;
            }
        }

        echonet_ac_state_t sample = ECHONET_AC_STATE_UNKNOWN;
        bool ok = poll_ac_once(sock, tid, &sample);
        tid = static_cast<uint16_t>(tid + 1);
        if (tid == 0) {
            tid = 1;
        }

        if (ok && (sample == ECHONET_AC_STATE_ON || sample == ECHONET_AC_STATE_OFF)) {
            if (sample == confirmed_state) {
                candidate_state = ECHONET_AC_STATE_UNKNOWN;
                candidate_count = 0;
            } else {
                if (sample == candidate_state) {
                    candidate_count++;
                } else {
                    candidate_state = sample;
                    candidate_count = 1;
                }

                ESP_LOGI(TAG, "Debounce candidate %s (%u/%u)",
                         echonet_ac_state_to_str(candidate_state),
                         static_cast<unsigned>(candidate_count),
                         static_cast<unsigned>(s_ctx.debounce_count));

                if (candidate_count >= s_ctx.debounce_count) {
                    echonet_ac_state_t prev = confirmed_state;
                    confirmed_state = candidate_state;
                    s_ctx.confirmed_state.store(static_cast<int>(confirmed_state));
                    candidate_state = ECHONET_AC_STATE_UNKNOWN;
                    candidate_count = 0;

                    if (prev == ECHONET_AC_STATE_UNKNOWN) {
                        ESP_LOGI(TAG, "Initial AC state confirmed: %s (notify_initial=%s)",
                                 echonet_ac_state_to_str(confirmed_state),
                                 s_ctx.notify_initial_state ? "true" : "false");
                        if (s_ctx.notify_initial_state && s_ctx.callback != nullptr) {
                            s_ctx.callback(prev, confirmed_state, s_ctx.user_ctx);
                        }
                    } else {
                        ESP_LOGI(TAG, "Confirmed AC state transition: %s -> %s",
                                 echonet_ac_state_to_str(prev),
                                 echonet_ac_state_to_str(confirmed_state));
                        if (s_ctx.callback != nullptr) {
                            s_ctx.callback(prev, confirmed_state, s_ctx.user_ctx);
                        }
                    }
                }
            }
        } else {
            if (candidate_count > 0) {
                ESP_LOGI(TAG, "Poll failed; resetting debounce candidate (%s, %u/%u)",
                         echonet_ac_state_to_str(candidate_state),
                         static_cast<unsigned>(candidate_count),
                         static_cast<unsigned>(s_ctx.debounce_count));
                candidate_state = ECHONET_AC_STATE_UNKNOWN;
                candidate_count = 0;
            }
        }

        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(s_ctx.poll_interval_sec * 1000U));
    }

    if (sock >= 0) {
        close(sock);
        sock = -1;
    }

    s_ctx.confirmed_state.store(static_cast<int>(ECHONET_AC_STATE_UNKNOWN));
    ESP_LOGI(TAG, "ECHONET Lite monitor task stopped");
    s_ctx.task_handle = nullptr;
    vTaskDelete(nullptr);
}

} // namespace

extern "C" {

esp_err_t echonet_lite_start(const echonet_lite_config_t *config)
{
    if (config == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_ctx.task_handle != nullptr) {
        ESP_LOGW(TAG, "ECHONET Lite monitor already running");
        return ESP_ERR_INVALID_STATE;
    }

    const char *ip_str = (config->ac_ip != nullptr) ? config->ac_ip : "";
    if (ip_str[0] == '\0') {
        ESP_LOGW(TAG, "AC IP is not configured; ECHONET Lite monitor not started");
        return ESP_ERR_NOT_FOUND;
    }

    struct sockaddr_in dest = {};
    dest.sin_family = AF_INET;
    dest.sin_port   = htons(ECHONET_LITE_UDP_PORT);
    if (inet_pton(AF_INET, ip_str, &dest.sin_addr) != 1) {
        ESP_LOGE(TAG, "Invalid target AC IPv4 address: '%s'", ip_str);
        return ESP_ERR_INVALID_ARG;
    }

    memset(s_ctx.ac_ip, 0, sizeof(s_ctx.ac_ip));
    snprintf(s_ctx.ac_ip, sizeof(s_ctx.ac_ip), "%s", ip_str);
    s_ctx.dest_addr            = dest;
    s_ctx.poll_interval_sec    = (config->poll_interval_sec > 0)
                                     ? config->poll_interval_sec
                                     : ECHONET_LITE_DEFAULT_POLL_INTERVAL_SEC;
    s_ctx.debounce_count       = (config->debounce_count > 0)
                                     ? config->debounce_count
                                     : ECHONET_LITE_DEFAULT_DEBOUNCE_COUNT;
    s_ctx.recv_timeout_ms      = (config->recv_timeout_ms > 0)
                                     ? config->recv_timeout_ms
                                     : ECHONET_LITE_DEFAULT_RECV_TIMEOUT_MS;
    s_ctx.notify_initial_state = config->notify_initial_state;
    s_ctx.callback             = config->callback;
    s_ctx.user_ctx             = config->user_ctx;
    s_ctx.task_handle          = nullptr;
    s_ctx.stop_requested.store(false);
    s_ctx.confirmed_state.store(static_cast<int>(ECHONET_AC_STATE_UNKNOWN));

    uint32_t stack_size = (config->task_stack_size >= 2048)
                              ? config->task_stack_size
                              : ECHONET_LITE_DEFAULT_TASK_STACK_SIZE;
    UBaseType_t priority = (config->task_priority > 0)
                               ? static_cast<UBaseType_t>(config->task_priority)
                               : static_cast<UBaseType_t>(ECHONET_LITE_DEFAULT_TASK_PRIORITY);

    BaseType_t ret = xTaskCreate(echonet_task,
                                 "echonet_lite",
                                 stack_size,
                                 nullptr,
                                 priority,
                                 &s_ctx.task_handle);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create echonet_lite task");
        s_ctx.task_handle = nullptr;
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

esp_err_t echonet_lite_stop(void)
{
    if (s_ctx.task_handle == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }

    s_ctx.stop_requested.store(true);
    xTaskNotifyGive(s_ctx.task_handle);

    for (int i = 0; i < 50 && s_ctx.task_handle != nullptr; ++i) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    s_ctx.confirmed_state.store(static_cast<int>(ECHONET_AC_STATE_UNKNOWN));
    return ESP_OK;
}

bool echonet_lite_is_running(void)
{
    return s_ctx.task_handle != nullptr;
}

echonet_ac_state_t echonet_lite_get_state(void)
{
    return static_cast<echonet_ac_state_t>(s_ctx.confirmed_state.load());
}

int echonet_lite_get_last_power_state(void)
{
    return s_ctx.confirmed_state.load();
}

const char *echonet_ac_state_to_str(echonet_ac_state_t state)
{
    switch (state) {
    case ECHONET_AC_STATE_ON:
        return "ON";
    case ECHONET_AC_STATE_OFF:
        return "OFF";
    case ECHONET_AC_STATE_UNKNOWN:
    default:
        return "UNKNOWN";
    }
}

} // extern "C"
