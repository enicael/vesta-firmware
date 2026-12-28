#include "vesta_xbox.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "nvs.h"

static const char *TAG = "vesta_xbox";

#define XBOX_PORT           5050
#define XBOX_LIVE_ID_LEN    16
#define XBOX_NVS_PART       "storage"
#define XBOX_NVS_NS         "vesta_xbox"
#define XBOX_NVS_KEY_LIVEID "live_id"

static bool is_upper_hex(uint8_t c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F');
}

static bool extract_live_id_from_dd01(const uint8_t *pkt, size_t len, char out_id[17])
{
    if (!pkt || len < 24 || pkt[0] != 0xdd || pkt[1] != 0x01) {
        return false;
    }
    /*
     * In Xbox One / Series S Discovery Response (0xdd 0x01), the console's
     * 16-char uppercase hex Live ID (e.g. FD00XXXXXXXXXXXX) is embedded in
     * the X.509 certificate CN field. Scan safely without relying on variable offsets.
     */
    for (size_t i = 4; i + XBOX_LIVE_ID_LEN <= len; i++) {
        if (pkt[i] == 'F' && (pkt[i + 1] == 'D' || pkt[i + 1] == '0') && pkt[i + 2] == '0') {
            bool all_hex = true;
            for (size_t j = 0; j < XBOX_LIVE_ID_LEN; j++) {
                if (!is_upper_hex(pkt[i + j])) {
                    all_hex = false;
                    break;
                }
            }
            if (!all_hex) {
                continue;
            }
            bool left_ok = (i == 0 || !isalnum(pkt[i - 1]));
            bool right_ok = (i + XBOX_LIVE_ID_LEN == len || !isalnum(pkt[i + XBOX_LIVE_ID_LEN]));
            if (left_ok && right_ok) {
                memcpy(out_id, pkt + i, XBOX_LIVE_ID_LEN);
                out_id[XBOX_LIVE_ID_LEN] = '\0';
                return true;
            }
        }
    }
    return false;
}

static bool load_persisted_live_id(char out_id[17])
{
    out_id[0] = '\0';
    nvs_handle_t h;
    if (nvs_open_from_partition(XBOX_NVS_PART, XBOX_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = 17;
    esp_err_t err = nvs_get_str(h, XBOX_NVS_KEY_LIVEID, out_id, &len);
    nvs_close(h);
    if (err != ESP_OK || strlen(out_id) != XBOX_LIVE_ID_LEN) {
        out_id[0] = '\0';
        return false;
    }
    return true;
}

void vesta_xbox_learn_from_discovery_packet(const uint8_t *pkt, size_t len)
{
    char live_id[17] = {0};
    if (!extract_live_id_from_dd01(pkt, len, live_id)) {
        return;
    }

    char existing[17] = {0};
    if (load_persisted_live_id(existing) && strcmp(existing, live_id) == 0) {
        return;
    }

    nvs_handle_t h;
    if (nvs_open_from_partition(XBOX_NVS_PART, XBOX_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_str(h, XBOX_NVS_KEY_LIVEID, live_id) == ESP_OK && nvs_commit(h) == ESP_OK) {
            ESP_LOGI(TAG, "Learned and persisted Xbox local Live ID in storage partition");
        }
        nvs_close(h);
    }
}

static int64_t rem_ms(int64_t deadline_us)
{
    int64_t d = deadline_us - esp_timer_get_time();
    return (d > 0) ? (d / 1000LL) : 0;
}

static uint32_t get_subnet_broadcast(void)
{
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!sta) {
        return htonl(INADDR_BROADCAST);
    }
    esp_netif_ip_info_t info = {0};
    if (esp_netif_get_ip_info(sta, &info) != ESP_OK || info.ip.addr == 0) {
        return htonl(INADDR_BROADCAST);
    }
    return (info.ip.addr & info.netmask.addr) | (~info.netmask.addr);
}

static bool probe_xbox_alive(int sock, uint32_t cached_ipv4_net, int wait_ms,
                             uint8_t *rx_buf, size_t rx_cap)
{
    static const uint8_t DD_REQ[16] = {
        0xdd, 0x00, 0x00, 0x0a, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x02
    };

    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(XBOX_PORT);

    if (cached_ipv4_net != 0) {
        dst.sin_addr.s_addr = cached_ipv4_net;
        sendto(sock, DD_REQ, sizeof(DD_REQ), 0, (struct sockaddr *)&dst, sizeof(dst));
    }
    dst.sin_addr.s_addr = get_subnet_broadcast();
    sendto(sock, DD_REQ, sizeof(DD_REQ), 0, (struct sockaddr *)&dst, sizeof(dst));
    dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    sendto(sock, DD_REQ, sizeof(DD_REQ), 0, (struct sockaddr *)&dst, sizeof(dst));

    int64_t end_us = esp_timer_get_time() + (int64_t)wait_ms * 1000LL;
    while (true) {
        int64_t left_us = end_us - esp_timer_get_time();
        if (left_us <= 0) {
            break;
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        struct timeval tv = {
            .tv_sec = (long)(left_us / 1000000LL),
            .tv_usec = (long)(left_us % 1000000LL),
        };
        if (select(sock + 1, &rfds, NULL, NULL, &tv) <= 0) {
            break;
        }
        struct sockaddr_in src = {0};
        socklen_t slen = sizeof(src);
        ssize_t n = recvfrom(sock, rx_buf, rx_cap, 0, (struct sockaddr *)&src, &slen);
        if (n >= 4 && rx_buf[0] == 0xdd && rx_buf[1] == 0x01) {
            vesta_xbox_learn_from_discovery_packet(rx_buf, (size_t)n);
            return true;
        }
    }
    return false;
}

static void send_xbox_power_on(int sock, uint32_t cached_ipv4_net, const char live_id[17])
{
    uint8_t pkt[25] = {0};
    pkt[0] = 0xdd;
    pkt[1] = 0x02;
    pkt[2] = 0x00;
    pkt[3] = 0x13; /* payload length = 19 */
    pkt[4] = 0x00;
    pkt[5] = 0x00;
    pkt[6] = 0x00;
    pkt[7] = 0x10; /* live_id length = 16 */
    memcpy(pkt + 8, live_id, XBOX_LIVE_ID_LEN);
    pkt[24] = 0x00;

    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(XBOX_PORT);

    if (cached_ipv4_net != 0) {
        dst.sin_addr.s_addr = cached_ipv4_net;
        sendto(sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&dst, sizeof(dst));
    }
    dst.sin_addr.s_addr = get_subnet_broadcast();
    sendto(sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&dst, sizeof(dst));
    dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    sendto(sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&dst, sizeof(dst));
}

void vesta_xbox_wake_local(uint32_t cached_ipv4_net,
                           int64_t deadline_us,
                           vesta_xbox_wake_report_t *out_report)
{
    if (!out_report) return;
    memset(out_report, 0, sizeof(*out_report));
    out_report->result = VESTA_XBOX_RES_ERROR;
    strlcpy(out_report->initial_state, "asleep_or_off", sizeof(out_report->initial_state));
    strlcpy(out_report->final_state, "unknown", sizeof(out_report->final_state));

    uint8_t *rx = calloc(1, 1536);
    if (!rx) return;

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        free(rx);
        return;
    }

    int bcast = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));

    /* 1. State-first: check if Xbox Series S is already awake */
    int pre_wait = (rem_ms(deadline_us) < 600) ? (int)rem_ms(deadline_us) : 600;
    if (pre_wait > 50 && probe_xbox_alive(sock, cached_ipv4_net, pre_wait, rx, 1536)) {
        char id_check[17] = {0};
        out_report->live_id_known = load_persisted_live_id(id_check);
        strlcpy(out_report->initial_state, "awake", sizeof(out_report->initial_state));
        strlcpy(out_report->final_state, "awake", sizeof(out_report->final_state));
        out_report->state_confirmed = true;
        out_report->woke_before_exec = false;
        out_report->result = VESTA_XBOX_RES_CONFIRMED;
        ESP_LOGI(TAG, "Xbox Series S pre-check: already awake (state confirmed)");
        close(sock);
        free(rx);
        return;
    }

    ESP_LOGI(TAG, "Xbox Series S pre-check: asleep_or_off");

    /* 2. Check if local Live ID was learned previously (required by UDP 5050 Power-On) */
    char live_id[17] = {0};
    if (!load_persisted_live_id(live_id)) {
        out_report->live_id_known = false;
        strlcpy(out_report->final_state, "unconfirmed", sizeof(out_report->final_state));
        out_report->result = VESTA_XBOX_RES_NEEDS_LEARN;
        ESP_LOGW(TAG, "Xbox local Live ID not yet learned; power-on requires one prior awake discovery");
        close(sock);
        free(rx);
        return;
    }

    out_report->live_id_known = true;
    out_report->woke_before_exec = true;

    /* 3. Send local SmartGlass Power-On bursts (no credentials) and wait for real 0xdd 0x01 reply */
    for (int burst = 0; burst < 3 && rem_ms(deadline_us) > 500; burst++) {
        send_xbox_power_on(sock, cached_ipv4_net, live_id);
        vTaskDelay(pdMS_TO_TICKS(300));
    }

    bool woke_confirmed = false;
    for (int attempt = 0; attempt < 4 && rem_ms(deadline_us) > 350; attempt++) {
        int step = (rem_ms(deadline_us) < 1200) ? (int)rem_ms(deadline_us) : 1200;
        if (probe_xbox_alive(sock, cached_ipv4_net, step, rx, 1536)) {
            woke_confirmed = true;
            break;
        }
        if (rem_ms(deadline_us) > 500) {
            send_xbox_power_on(sock, cached_ipv4_net, live_id);
        }
    }

    close(sock);
    free(rx);

    if (woke_confirmed) {
        strlcpy(out_report->final_state, "awake", sizeof(out_report->final_state));
        out_report->state_confirmed = true;
        out_report->result = VESTA_XBOX_RES_CONFIRMED;
        ESP_LOGI(TAG, "Xbox Series S local wake confirmed (power_state=awake)");
    } else if (rem_ms(deadline_us) <= 0) {
        strlcpy(out_report->final_state, "unconfirmed", sizeof(out_report->final_state));
        out_report->result = VESTA_XBOX_RES_TIMEOUT;
    } else {
        strlcpy(out_report->final_state, "unconfirmed", sizeof(out_report->final_state));
        out_report->result = VESTA_XBOX_RES_UNVERIFIED;
        ESP_LOGW(TAG, "Xbox Series S local power-on sent, but wake not confirmed (may be in Energy Saver mode)");
    }
}
