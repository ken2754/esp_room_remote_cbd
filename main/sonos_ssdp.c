#include "sonos_ssdp.h"

#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

static const char *TAG = "sonos_ssdp";

#define SSDP_MCAST_ADDR "239.255.255.250"
#define SSDP_MCAST_PORT 1900
#define SSDP_RX_BUF_SZ  1024

static const char SSDP_MSEARCH_REQ[] =
    "M-SEARCH * HTTP/1.1\r\n"
    "HOST: 239.255.255.250:1900\r\n"
    "MAN: \"ssdp:discover\"\r\n"
    "MX: 2\r\n"
    "ST: urn:schemas-upnp-org:device:ZonePlayer:1\r\n"
    "\r\n";

/* Case-insensitive substring search */
static const char *strcasestr_local(const char *haystack, const char *needle)
{
    size_t nlen = strlen(needle);
    if (nlen == 0) {
        return haystack;
    }
    for (; *haystack != '\0'; haystack++) {
        size_t i = 0;
        while (i < nlen && haystack[i] != '\0' &&
               tolower((unsigned char)haystack[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) {
            return haystack;
        }
    }
    return NULL;
}

/* Parse "LOCATION: http://<ip>:1400/..." from an SSDP response packet */
static bool parse_sonos_location_ip(const char *resp, char *out_ip, size_t out_ip_len)
{
    const char *p = resp;
    while (p && *p) {
        const char *line_end = strstr(p, "\r\n");
        size_t line_len = line_end ? (size_t)(line_end - p) : strlen(p);

        if (line_len > 9 && strncasecmp(p, "LOCATION:", 9) == 0) {
            const char *val = p + 9;
            const char *end = p + line_len;
            while (val < end && (*val == ' ' || *val == '\t')) {
                val++;
            }

            const char *http = strcasestr_local(val, "http://");
            if (http && http < end) {
                const char *ip_start = http + 7;
                const char *port = strstr(ip_start, ":1400");
                if (port && port < end && port > ip_start) {
                    size_t ip_len = (size_t)(port - ip_start);
                    if (ip_len >= 7 && ip_len < out_ip_len && ip_len < 16) {
                        char candidate[16];
                        memcpy(candidate, ip_start, ip_len);
                        candidate[ip_len] = '\0';

                        struct in_addr addr;
                        if (inet_aton(candidate, &addr) != 0) {
                            memcpy(out_ip, candidate, ip_len + 1);
                            return true;
                        }
                    }
                }
            }
        }

        if (!line_end) {
            break;
        }
        p = line_end + 2;
    }
    return false;
}

esp_err_t sonos_ssdp_discover(char *out_ip, size_t out_ip_len, int timeout_ms)
{
    if (!out_ip || out_ip_len < 16) {
        return ESP_ERR_INVALID_ARG;
    }
    out_ip[0] = '\0';
    if (timeout_ms <= 0) {
        timeout_ms = 3000;
    }

    char *rx_buf = malloc(SSDP_RX_BUF_SZ);
    if (!rx_buf) {
        return ESP_ERR_NO_MEM;
    }

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGE(TAG, "socket() failed: errno=%d", errno);
        free(rx_buf);
        return ESP_FAIL;
    }

    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    uint8_t ttl = 2;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));

    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bind_addr.sin_port = htons(0);

    if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
        ESP_LOGE(TAG, "bind() failed: errno=%d", errno);
        close(sock);
        free(rx_buf);
        return ESP_FAIL;
    }

    struct sockaddr_in dest_addr;
    memset(&dest_addr, 0, sizeof(dest_addr));
    dest_addr.sin_family = AF_INET;
    dest_addr.sin_port = htons(SSDP_MCAST_PORT);
    inet_aton(SSDP_MCAST_ADDR, &dest_addr.sin_addr);

    int64_t start_us = esp_timer_get_time();
    int64_t deadline_us = start_us + (int64_t)timeout_ms * 1000LL;
    bool resent = false;
    esp_err_t ret = ESP_ERR_NOT_FOUND;

    ssize_t sent = sendto(sock, SSDP_MSEARCH_REQ, sizeof(SSDP_MSEARCH_REQ) - 1, 0,
                          (struct sockaddr *)&dest_addr, sizeof(dest_addr));
    if (sent < 0) {
        ESP_LOGE(TAG, "sendto() failed: errno=%d", errno);
        close(sock);
        free(rx_buf);
        return ESP_FAIL;
    }

    while (true) {
        int64_t now_us = esp_timer_get_time();
        if (now_us >= deadline_us) {
            break;
        }

        /* Re-send M-SEARCH once after 600ms in case the first UDP packet was dropped */
        if (!resent && (now_us - start_us) >= 600000LL) {
            sendto(sock, SSDP_MSEARCH_REQ, sizeof(SSDP_MSEARCH_REQ) - 1, 0,
                   (struct sockaddr *)&dest_addr, sizeof(dest_addr));
            resent = true;
        }

        int64_t rem_us = deadline_us - now_us;
        int64_t wait_us = (rem_us > 300000LL) ? 300000LL : rem_us;

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);

        struct timeval tv;
        tv.tv_sec = (long)(wait_us / 1000000LL);
        tv.tv_usec = (long)(wait_us % 1000000LL);

        int sel = select(sock + 1, &rfds, NULL, NULL, &tv);
        if (sel < 0) {
            if (errno == EINTR) {
                continue;
            }
            ESP_LOGE(TAG, "select() failed: errno=%d", errno);
            ret = ESP_FAIL;
            break;
        }
        if (sel == 0) {
            continue;
        }

        struct sockaddr_in src_addr;
        socklen_t src_len = sizeof(src_addr);
        ssize_t n = recvfrom(sock, rx_buf, SSDP_RX_BUF_SZ - 1, 0,
                             (struct sockaddr *)&src_addr, &src_len);
        if (n <= 0) {
            continue;
        }
        rx_buf[n] = '\0';

        if (parse_sonos_location_ip(rx_buf, out_ip, out_ip_len)) {
            ESP_LOGI(TAG, "Discovered Sonos device at %s", out_ip);
            ret = ESP_OK;
            break;
        }
    }

    close(sock);
    free(rx_buf);
    if (ret == ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "SSDP discovery timed out after %d ms", timeout_ms);
    }
    return ret;
}
