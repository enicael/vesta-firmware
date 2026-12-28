#include "vesta_discovery.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "vesta_wifi.h"
#include "vesta_xbox.h"

static const char *TAG = "vesta_disc";

#define VESTA_MAX_TRACKED_DEVICES      16
#define VESTA_PROBE_RX_BUF_SIZE        1536
#define VESTA_PROBE_SSDP_TIMEOUT_MS    650
#define VESTA_PROBE_MDNS_TIMEOUT_MS    650
#define VESTA_PROBE_ONVIF_TIMEOUT_MS   550
#define VESTA_PROBE_XBOX_TIMEOUT_MS    450
#define VESTA_PROBE_PS4_TIMEOUT_MS     450
#define VESTA_PROBE_TCP_TIMEOUT_MS     280

typedef enum {
    VESTA_DEV_KIND_UNKNOWN = 0,
    VESTA_DEV_KIND_XBOX,
    VESTA_DEV_KIND_CHROMECAST,
    VESTA_DEV_KIND_FIRETV,
    VESTA_DEV_KIND_PS4,
    VESTA_DEV_KIND_CAMERA,
    VESTA_DEV_KIND_ECHO_DOT,
    VESTA_DEV_KIND_SIM_PLUG,
    VESTA_DEV_KIND_SIM_SWITCH,
} vesta_dev_kind_t;

typedef enum {
    VESTA_DEV_STATE_ABSENT = 0,
    VESTA_DEV_STATE_PRESENT,
    VESTA_DEV_STATE_STANDBY,
    VESTA_DEV_STATE_EXPIRED,
    VESTA_DEV_STATE_CLOSED_LOCAL,
    VESTA_DEV_STATE_SIMULATED,
} vesta_dev_state_t;

typedef enum {
    VESTA_CONF_NONE = 0,
    VESTA_CONF_LOW,
    VESTA_CONF_MEDIUM,
    VESTA_CONF_HIGH,
    VESTA_CONF_SIMULATED,
} vesta_confidence_t;

typedef struct {
    bool in_use;
    bool simulated;
    bool closed_local;
    vesta_dev_kind_t kind;
    char slug[32];
    char name[48];
    char type[24];
    /* Internal RAM-only probing data: NEVER logged or returned in MQTT JSON */
    uint32_t ipv4_net;
    uint16_t probe_port;
    bool ever_confirmed;
    int64_t last_confirmed_mono_s;
    vesta_dev_state_t state;
    vesta_confidence_t confidence;
} vesta_device_entry_t;

static SemaphoreHandle_t s_disc_lock = NULL;
static vesta_device_entry_t s_devices[VESTA_MAX_TRACKED_DEVICES];

static int64_t mono_now_s(void)
{
    return esp_timer_get_time() / 1000000LL;
}

static int64_t remaining_budget_ms(int64_t deadline_us)
{
    int64_t diff_us = deadline_us - esp_timer_get_time();
    return (diff_us > 0) ? (diff_us / 1000LL) : 0;
}

static int clamp_step_timeout_ms(int64_t deadline_us, int max_step_ms)
{
    int64_t rem = remaining_budget_ms(deadline_us);
    if (rem <= 60) {
        return 0;
    }
    return (rem < max_step_ms) ? (int)rem : max_step_ms;
}

static const char *state_to_str(vesta_dev_state_t st)
{
    switch (st) {
        case VESTA_DEV_STATE_PRESENT:      return "present";
        case VESTA_DEV_STATE_STANDBY:      return "standby";
        case VESTA_DEV_STATE_EXPIRED:      return "expired";
        case VESTA_DEV_STATE_CLOSED_LOCAL: return "closed_for_local_command";
        case VESTA_DEV_STATE_SIMULATED:    return "simulated";
        case VESTA_DEV_STATE_ABSENT:
        default:                           return "absent";
    }
}

static const char *confidence_to_str(vesta_confidence_t conf)
{
    switch (conf) {
        case VESTA_CONF_HIGH:      return "high";
        case VESTA_CONF_MEDIUM:    return "medium";
        case VESTA_CONF_LOW:       return "low";
        case VESTA_CONF_SIMULATED: return "simulated";
        case VESTA_CONF_NONE:
        default:                   return "none";
    }
}

/* Case-insensitive substring search */
static const char *strcasestr_local(const char *haystack, const char *needle)
{
    if (!haystack || !needle || needle[0] == '\0') {
        return NULL;
    }
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p != '\0'; p++) {
        size_t i = 0;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) {
            return p;
        }
    }
    return NULL;
}

/* Privacy guard: detect IPv4 or MAC patterns so they can never leak via device names */
static bool contains_ip_or_mac_pattern(const char *s)
{
    if (!s) {
        return false;
    }
    /* Detect 3+ dots with digits (IPv4-like) or 2+ colons with hex pairs (MAC-like) */
    int dot_groups = 0;
    int colon_hex_pairs = 0;
    for (const char *p = s; *p != '\0'; p++) {
        if (*p == '.' && p > s && isdigit((unsigned char)p[-1]) && isdigit((unsigned char)p[1])) {
            dot_groups++;
            if (dot_groups >= 3) {
                return true;
            }
        }
        if ((*p == ':' || *p == '-') && p >= s + 2 &&
            isxdigit((unsigned char)p[-1]) && isxdigit((unsigned char)p[-2]) &&
            isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            colon_hex_pairs++;
            if (colon_hex_pairs >= 2) {
                return true;
            }
        }
    }
    return false;
}

static void sanitize_device_name(const char *raw, const char *fallback, char *out, size_t out_len)
{
    if (!out || out_len == 0) {
        return;
    }
    if (!raw || raw[0] == '\0' || contains_ip_or_mac_pattern(raw)) {
        strlcpy(out, fallback, out_len);
        return;
    }
    size_t di = 0;
    for (size_t si = 0; raw[si] != '\0' && di + 1 < out_len; si++) {
        unsigned char c = (unsigned char)raw[si];
        if (c >= 0x20 && c <= 0x7E) {
            out[di++] = (char)c;
        }
    }
    out[di] = '\0';
    /* Trim trailing whitespace */
    while (di > 0 && isspace((unsigned char)out[di - 1])) {
        out[--di] = '\0';
    }
    if (di == 0 || contains_ip_or_mac_pattern(out)) {
        strlcpy(out, fallback, out_len);
    }
}

static uint32_t get_local_subnet_broadcast(void)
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

static uint32_t get_local_sta_ip(void)
{
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!sta) {
        return 0;
    }
    esp_netif_ip_info_t info = {0};
    if (esp_netif_get_ip_info(sta, &info) != ESP_OK) {
        return 0;
    }
    return info.ip.addr;
}

static void init_fixed_catalog_locked(void)
{
    memset(s_devices, 0, sizeof(s_devices));

    /* Entry 0: Echo Dot — always reported as closed for local command */
    s_devices[0].in_use = true;
    s_devices[0].simulated = false;
    s_devices[0].closed_local = true;
    s_devices[0].kind = VESTA_DEV_KIND_ECHO_DOT;
    strlcpy(s_devices[0].slug, "echo-dot", sizeof(s_devices[0].slug));
    strlcpy(s_devices[0].name, "Echo Dot", sizeof(s_devices[0].name));
    strlcpy(s_devices[0].type, "smart_speaker", sizeof(s_devices[0].type));
    s_devices[0].state = VESTA_DEV_STATE_CLOSED_LOCAL;
    s_devices[0].confidence = VESTA_CONF_NONE;

    /* Entry 1: Simulated Smart Plug — explicitly marked simulated end-to-end */
    s_devices[1].in_use = true;
    s_devices[1].simulated = true;
    s_devices[1].closed_local = false;
    s_devices[1].kind = VESTA_DEV_KIND_SIM_PLUG;
    strlcpy(s_devices[1].slug, "tomada-simulada", sizeof(s_devices[1].slug));
    strlcpy(s_devices[1].name, "Tomada Inteligente (Simulada)", sizeof(s_devices[1].name));
    strlcpy(s_devices[1].type, "smart_plug", sizeof(s_devices[1].type));
    s_devices[1].state = VESTA_DEV_STATE_SIMULATED;
    s_devices[1].confidence = VESTA_CONF_SIMULATED;

    /* Entry 2: Simulated Smart Switch — explicitly marked simulated end-to-end */
    s_devices[2].in_use = true;
    s_devices[2].simulated = true;
    s_devices[2].closed_local = false;
    s_devices[2].kind = VESTA_DEV_KIND_SIM_SWITCH;
    strlcpy(s_devices[2].slug, "interruptor-simulado", sizeof(s_devices[2].slug));
    strlcpy(s_devices[2].name, "Interruptor Inteligente (Simulado)", sizeof(s_devices[2].name));
    strlcpy(s_devices[2].type, "smart_switch", sizeof(s_devices[2].type));
    s_devices[2].state = VESTA_DEV_STATE_SIMULATED;
    s_devices[2].confidence = VESTA_CONF_SIMULATED;
}

esp_err_t vesta_discovery_init(void)
{
    if (!s_disc_lock) {
        s_disc_lock = xSemaphoreCreateMutex();
        if (!s_disc_lock) {
            return ESP_ERR_NO_MEM;
        }
    }
    xSemaphoreTake(s_disc_lock, portMAX_DELAY);
    init_fixed_catalog_locked();
    xSemaphoreGive(s_disc_lock);
    ESP_LOGI(TAG, "Discovery registry initialized (presence_ttl=%ds, privacy_mode=strict)",
             VESTA_PRESENCE_TTL_S);
    return ESP_OK;
}

static void expire_stale_entries_locked(int64_t now_s)
{
    for (int i = 0; i < VESTA_MAX_TRACKED_DEVICES; i++) {
        vesta_device_entry_t *e = &s_devices[i];
        if (!e->in_use || e->simulated) {
            continue;
        }
        if (e->closed_local) {
            e->state = VESTA_DEV_STATE_CLOSED_LOCAL;
            if (e->ever_confirmed && (now_s - e->last_confirmed_mono_s) > VESTA_PRESENCE_TTL_S) {
                e->confidence = VESTA_CONF_NONE;
            }
            continue;
        }
        if (e->ever_confirmed && (now_s - e->last_confirmed_mono_s) > VESTA_PRESENCE_TTL_S) {
            e->state = VESTA_DEV_STATE_EXPIRED;
            e->confidence = VESTA_CONF_NONE;
        }
    }
}

static void record_real_device_locked(vesta_dev_kind_t kind,
                                      uint32_t ipv4_net,
                                      uint16_t probe_port,
                                      const char *friendly_name,
                                      vesta_dev_state_t state,
                                      vesta_confidence_t conf)
{
    if (ipv4_net == 0 || ipv4_net == get_local_sta_ip()) {
        return;
    }

    int64_t now_s = mono_now_s();

    /* Echo Dot: never command locally; only record passive presence timestamp if observed */
    if (kind == VESTA_DEV_KIND_ECHO_DOT) {
        s_devices[0].ipv4_net = ipv4_net;
        s_devices[0].ever_confirmed = true;
        s_devices[0].last_confirmed_mono_s = now_s;
        s_devices[0].state = VESTA_DEV_STATE_CLOSED_LOCAL;
        s_devices[0].confidence = conf;
        return;
    }

    const char *default_slug = "dispositivo-lan";
    const char *default_name = "Dispositivo LAN";
    const char *type_str = "network_device";
    switch (kind) {
        case VESTA_DEV_KIND_XBOX:
            default_slug = "xbox-series-s";
            default_name = "Xbox Series S";
            type_str = "console";
            break;
        case VESTA_DEV_KIND_CHROMECAST:
            default_slug = "chromecast";
            default_name = "Chromecast";
            type_str = "media_player";
            break;
        case VESTA_DEV_KIND_FIRETV:
            default_slug = "fire-tv-stick";
            default_name = "Fire TV Stick";
            type_str = "media_player";
            break;
        case VESTA_DEV_KIND_PS4:
            default_slug = "playstation-4";
            default_name = "PlayStation 4";
            type_str = "console";
            break;
        case VESTA_DEV_KIND_CAMERA:
            default_slug = "camera-wifi";
            default_name = "Camera Wi-Fi";
            type_str = "camera";
            break;
        default:
            return;
    }

    /* Match existing entry by same IP (or same singleton kind for consoles/streamers) */
    vesta_device_entry_t *slot = NULL;
    int cam_count = 0;
    for (int i = 0; i < VESTA_MAX_TRACKED_DEVICES; i++) {
        vesta_device_entry_t *e = &s_devices[i];
        if (!e->in_use || e->simulated || e->closed_local) {
            continue;
        }
        if (e->kind == VESTA_DEV_KIND_CAMERA) {
            cam_count++;
        }
        if (e->ipv4_net == ipv4_net) {
            slot = e;
            break;
        }
        if (kind != VESTA_DEV_KIND_CAMERA && e->kind == kind) {
            slot = e;
            break;
        }
    }

    if (!slot) {
        for (int i = 0; i < VESTA_MAX_TRACKED_DEVICES; i++) {
            if (!s_devices[i].in_use) {
                slot = &s_devices[i];
                memset(slot, 0, sizeof(*slot));
                slot->in_use = true;
                slot->kind = kind;
                strlcpy(slot->type, type_str, sizeof(slot->type));
                if (kind == VESTA_DEV_KIND_CAMERA) {
                    int idx = cam_count + 1;
                    snprintf(slot->slug, sizeof(slot->slug), "camera-wifi-%d", idx);
                    snprintf(slot->name, sizeof(slot->name), "Camera Wi-Fi %d", idx);
                } else {
                    strlcpy(slot->slug, default_slug, sizeof(slot->slug));
                    strlcpy(slot->name, default_name, sizeof(slot->name));
                }
                break;
            }
        }
    }

    if (!slot) {
        return;
    }

    slot->kind = kind;
    strlcpy(slot->type, type_str, sizeof(slot->type));
    slot->ipv4_net = ipv4_net;
    if (probe_port != 0) {
        slot->probe_port = probe_port;
    }
    if (friendly_name && friendly_name[0] != '\0') {
        char safe[48] = {0};
        sanitize_device_name(friendly_name, slot->name[0] ? slot->name : default_name,
                             safe, sizeof(safe));
        strlcpy(slot->name, safe, sizeof(slot->name));
    }
    slot->ever_confirmed = true;
    slot->last_confirmed_mono_s = now_s;
    slot->state = state;
    if (conf > slot->confidence || state == VESTA_DEV_STATE_PRESENT ||
        state == VESTA_DEV_STATE_STANDBY) {
        slot->confidence = conf;
    }
}

/* ---- Local LAN Probes (bounded timeouts, zero IP/MAC leakage) ---- */

static void probe_ssdp(int64_t deadline_us, char *rx_buf, size_t rx_buf_len)
{
    int step_ms = clamp_step_timeout_ms(deadline_us, VESTA_PROBE_SSDP_TIMEOUT_MS);
    if (step_ms <= 0) {
        return;
    }

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        return;
    }

    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    unsigned char ttl = 2;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));

    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(1900);
    inet_aton("239.255.255.250", &dst.sin_addr);

    static const char *const queries[] = {
        "M-SEARCH * HTTP/1.1\r\n"
        "HOST: 239.255.255.250:1900\r\n"
        "MAN: \"ssdp:discover\"\r\n"
        "MX: 1\r\n"
        "ST: urn:dial-multiscreen-org:service:dial:1\r\n\r\n",

        "M-SEARCH * HTTP/1.1\r\n"
        "HOST: 239.255.255.250:1900\r\n"
        "MAN: \"ssdp:discover\"\r\n"
        "MX: 1\r\n"
        "ST: ssdp:all\r\n\r\n",
    };

    for (size_t q = 0; q < sizeof(queries) / sizeof(queries[0]); q++) {
        sendto(sock, queries[q], strlen(queries[q]), 0,
               (struct sockaddr *)&dst, sizeof(dst));
    }

    int64_t step_end_us = esp_timer_get_time() + (int64_t)step_ms * 1000LL;
    if (step_end_us > deadline_us) {
        step_end_us = deadline_us;
    }

    while (true) {
        int64_t rem_us = step_end_us - esp_timer_get_time();
        if (rem_us <= 0) {
            break;
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        struct timeval tv = {
            .tv_sec = (long)(rem_us / 1000000LL),
            .tv_usec = (long)(rem_us % 1000000LL),
        };
        int ready = select(sock + 1, &rfds, NULL, NULL, &tv);
        if (ready <= 0) {
            break;
        }

        struct sockaddr_in src = {0};
        socklen_t slen = sizeof(src);
        ssize_t n = recvfrom(sock, rx_buf, rx_buf_len - 1, 0,
                             (struct sockaddr *)&src, &slen);
        if (n <= 0) {
            continue;
        }
        rx_buf[n] = '\0';

        vesta_dev_kind_t kind = VESTA_DEV_KIND_UNKNOWN;
        uint16_t port = 0;
        vesta_confidence_t conf = VESTA_CONF_MEDIUM;

        if (strcasestr_local(rx_buf, "chromecast") ||
            strcasestr_local(rx_buf, "eureka") ||
            strcasestr_local(rx_buf, "google cast")) {
            kind = VESTA_DEV_KIND_CHROMECAST;
            port = 8008;
            conf = VESTA_CONF_HIGH;
        } else if (strcasestr_local(rx_buf, "firetv") ||
                   strcasestr_local(rx_buf, "fire tv") ||
                   strcasestr_local(rx_buf, "aftm") ||
                   strcasestr_local(rx_buf, "afts") ||
                   strcasestr_local(rx_buf, "aftb") ||
                   strcasestr_local(rx_buf, "aftt") ||
                   strcasestr_local(rx_buf, "aftka") ||
                   (strcasestr_local(rx_buf, "amazon") && strcasestr_local(rx_buf, "dial"))) {
            kind = VESTA_DEV_KIND_FIRETV;
            port = 8008;
            conf = VESTA_CONF_HIGH;
        } else if (strcasestr_local(rx_buf, "xbox")) {
            kind = VESTA_DEV_KIND_XBOX;
            port = 2869;
            conf = VESTA_CONF_HIGH;
        } else if (strcasestr_local(rx_buf, "playstation") ||
                   strcasestr_local(rx_buf, "ps4") ||
                   strcasestr_local(rx_buf, "sce-")) {
            kind = VESTA_DEV_KIND_PS4;
            port = 9295;
            conf = VESTA_CONF_HIGH;
        } else if (strcasestr_local(rx_buf, "echo") ||
                   strcasestr_local(rx_buf, "alexa")) {
            kind = VESTA_DEV_KIND_ECHO_DOT;
            port = 0;
            conf = VESTA_CONF_MEDIUM;
        } else if (strcasestr_local(rx_buf, "camera") ||
                   strcasestr_local(rx_buf, "ipcam") ||
                   strcasestr_local(rx_buf, "onvif") ||
                   strcasestr_local(rx_buf, "hikvision") ||
                   strcasestr_local(rx_buf, "intelbras") ||
                   strcasestr_local(rx_buf, "dahua") ||
                   strcasestr_local(rx_buf, "ezviz") ||
                   strcasestr_local(rx_buf, "tapo") ||
                   strcasestr_local(rx_buf, "imou") ||
                   strcasestr_local(rx_buf, "rtsp")) {
            kind = VESTA_DEV_KIND_CAMERA;
            port = 554;
            conf = VESTA_CONF_HIGH;
        }

        if (kind != VESTA_DEV_KIND_UNKNOWN) {
            xSemaphoreTake(s_disc_lock, portMAX_DELAY);
            record_real_device_locked(kind, src.sin_addr.s_addr, port, NULL,
                                      VESTA_DEV_STATE_PRESENT, conf);
            xSemaphoreGive(s_disc_lock);
        }
    }

    close(sock);
}

static size_t build_mdns_ptr_query(const char *qname, uint8_t *out, size_t out_max)
{
    if (out_max < 32) {
        return 0;
    }
    memset(out, 0, 12);
    out[5] = 1; /* QDCOUNT = 1 */
    size_t pos = 12;

    const char *p = qname;
    while (*p != '\0') {
        const char *dot = strchr(p, '.');
        size_t len = dot ? (size_t)(dot - p) : strlen(p);
        if (len == 0 || len > 63 || pos + 1 + len + 5 > out_max) {
            return 0;
        }
        out[pos++] = (uint8_t)len;
        memcpy(out + pos, p, len);
        pos += len;
        p = dot ? (dot + 1) : (p + len);
    }
    out[pos++] = 0;    /* Root label */
    out[pos++] = 0x00; /* QTYPE = PTR (12) */
    out[pos++] = 0x0C;
    out[pos++] = 0x00; /* QCLASS = IN (1), unicast-response bit clear */
    out[pos++] = 0x01;
    return pos;
}

/* Safe printable ASCII scan over mDNS packet (never dereferences pointers unsafely) */
static bool buf_contains_ci(const uint8_t *buf, size_t len, const char *needle)
{
    size_t nlen = strlen(needle);
    if (nlen == 0 || len < nlen) {
        return false;
    }
    for (size_t i = 0; i + nlen <= len; i++) {
        size_t j = 0;
        while (j < nlen && tolower(buf[i + j]) == tolower((unsigned char)needle[j])) {
            j++;
        }
        if (j == nlen) {
            return true;
        }
    }
    return false;
}

/* Extract Chromecast TXT friendly name ("fn=<name>") if present */
static void extract_mdns_txt_fn(const uint8_t *buf, size_t len, char *out, size_t out_len)
{
    out[0] = '\0';
    for (size_t i = 0; i + 4 < len; i++) {
        uint8_t rec_len = buf[i];
        if (rec_len > 3 && rec_len < 48 && i + 1 + rec_len <= len &&
            buf[i + 1] == 'f' && buf[i + 2] == 'n' && buf[i + 3] == '=') {
            size_t copy_len = rec_len - 3;
            if (copy_len >= out_len) {
                copy_len = out_len - 1;
            }
            memcpy(out, buf + i + 4, copy_len);
            out[copy_len] = '\0';
            return;
        }
    }
}

static void probe_mdns(int64_t deadline_us, char *rx_buf, size_t rx_buf_len)
{
    int step_ms = clamp_step_timeout_ms(deadline_us, VESTA_PROBE_MDNS_TIMEOUT_MS);
    if (step_ms <= 0) {
        return;
    }

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        return;
    }

    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    unsigned char ttl = 1;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));

    struct sockaddr_in bind_addr = {0};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(5353);
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    bool bound_5353 = (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) == 0);
    if (bound_5353) {
        struct ip_mreq mreq = {0};
        inet_aton("224.0.0.251", &mreq.imr_multiaddr);
        mreq.imr_interface.s_addr = htonl(INADDR_ANY);
        setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));
    }

    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(5353);
    inet_aton("224.0.0.251", &dst.sin_addr);

    static const char *const services[] = {
        "_googlecast._tcp.local",
        "_amzn-wplay._tcp.local",
        "_adb._tcp.local",
        "_rtsp._tcp.local",
        "_onvif._tcp.local",
        "_alexa._tcp.local",
    };

    uint8_t qbuf[96];
    for (size_t i = 0; i < sizeof(services) / sizeof(services[0]); i++) {
        size_t qlen = build_mdns_ptr_query(services[i], qbuf, sizeof(qbuf));
        if (qlen > 0) {
            sendto(sock, qbuf, qlen, 0, (struct sockaddr *)&dst, sizeof(dst));
        }
    }

    int64_t step_end_us = esp_timer_get_time() + (int64_t)step_ms * 1000LL;
    if (step_end_us > deadline_us) {
        step_end_us = deadline_us;
    }

    while (true) {
        int64_t rem_us = step_end_us - esp_timer_get_time();
        if (rem_us <= 0) {
            break;
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        struct timeval tv = {
            .tv_sec = (long)(rem_us / 1000000LL),
            .tv_usec = (long)(rem_us % 1000000LL),
        };
        int ready = select(sock + 1, &rfds, NULL, NULL, &tv);
        if (ready <= 0) {
            break;
        }

        struct sockaddr_in src = {0};
        socklen_t slen = sizeof(src);
        ssize_t n = recvfrom(sock, rx_buf, rx_buf_len, 0,
                             (struct sockaddr *)&src, &slen);
        if (n < 12) {
            continue;
        }
        /* Ignore queries (QR bit 0x80 in byte 2 must be 1 for response) */
        const uint8_t *ubuf = (const uint8_t *)rx_buf;
        if ((ubuf[2] & 0x80) == 0) {
            continue;
        }

        vesta_dev_kind_t kind = VESTA_DEV_KIND_UNKNOWN;
        uint16_t port = 0;
        char fn[48] = {0};

        if (buf_contains_ci(ubuf, (size_t)n, "_googlecast") ||
            buf_contains_ci(ubuf, (size_t)n, "chromecast")) {
            kind = VESTA_DEV_KIND_CHROMECAST;
            port = 8009;
            extract_mdns_txt_fn(ubuf, (size_t)n, fn, sizeof(fn));
        } else if (buf_contains_ci(ubuf, (size_t)n, "_amzn-wplay") ||
                   buf_contains_ci(ubuf, (size_t)n, "_adb") ||
                   buf_contains_ci(ubuf, (size_t)n, "firetv") ||
                   buf_contains_ci(ubuf, (size_t)n, "fire tv")) {
            kind = VESTA_DEV_KIND_FIRETV;
            port = 5555;
        } else if (buf_contains_ci(ubuf, (size_t)n, "_onvif") ||
                   buf_contains_ci(ubuf, (size_t)n, "_rtsp") ||
                   buf_contains_ci(ubuf, (size_t)n, "ipcam") ||
                   buf_contains_ci(ubuf, (size_t)n, "camera")) {
            kind = VESTA_DEV_KIND_CAMERA;
            port = 554;
        } else if (buf_contains_ci(ubuf, (size_t)n, "_alexa") ||
                   buf_contains_ci(ubuf, (size_t)n, "echo")) {
            kind = VESTA_DEV_KIND_ECHO_DOT;
            port = 0;
        }

        if (kind != VESTA_DEV_KIND_UNKNOWN) {
            xSemaphoreTake(s_disc_lock, portMAX_DELAY);
            record_real_device_locked(kind, src.sin_addr.s_addr, port,
                                      fn[0] ? fn : NULL,
                                      VESTA_DEV_STATE_PRESENT, VESTA_CONF_HIGH);
            xSemaphoreGive(s_disc_lock);
        }
    }

    close(sock);
}

static void probe_onvif_ws_discovery(int64_t deadline_us, char *rx_buf, size_t rx_buf_len)
{
    int step_ms = clamp_step_timeout_ms(deadline_us, VESTA_PROBE_ONVIF_TIMEOUT_MS);
    if (step_ms <= 0) {
        return;
    }

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        return;
    }

    unsigned char ttl = 2;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));

    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(3702);
    inet_aton("239.255.255.250", &dst.sin_addr);

    static const char WS_PROBE[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<e:Envelope xmlns:e=\"http://www.w3.org/2003/05/soap-envelope\" "
        "xmlns:w=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\" "
        "xmlns:d=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\" "
        "xmlns:dn=\"http://www.onvif.org/ver10/network/wsdl\">"
        "<e:Header>"
        "<w:MessageID>uuid:vesta-onvif-probe-1</w:MessageID>"
        "<w:To>urn:schemas-xmlsoap-org:ws:2005:04:discovery</w:To>"
        "<w:Action>http://schemas.xmlsoap.org/ws/2005/04/discovery/Probe</w:Action>"
        "</e:Header>"
        "<e:Body><d:Probe><d:Types>dn:NetworkVideoTransmitter</d:Types></d:Probe></e:Body>"
        "</e:Envelope>";

    sendto(sock, WS_PROBE, strlen(WS_PROBE), 0, (struct sockaddr *)&dst, sizeof(dst));

    int64_t step_end_us = esp_timer_get_time() + (int64_t)step_ms * 1000LL;
    if (step_end_us > deadline_us) {
        step_end_us = deadline_us;
    }

    while (true) {
        int64_t rem_us = step_end_us - esp_timer_get_time();
        if (rem_us <= 0) {
            break;
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        struct timeval tv = {
            .tv_sec = (long)(rem_us / 1000000LL),
            .tv_usec = (long)(rem_us % 1000000LL),
        };
        int ready = select(sock + 1, &rfds, NULL, NULL, &tv);
        if (ready <= 0) {
            break;
        }

        struct sockaddr_in src = {0};
        socklen_t slen = sizeof(src);
        ssize_t n = recvfrom(sock, rx_buf, rx_buf_len - 1, 0,
                             (struct sockaddr *)&src, &slen);
        if (n <= 0) {
            continue;
        }
        rx_buf[n] = '\0';

        if (strcasestr_local(rx_buf, "ProbeMatch") ||
            strcasestr_local(rx_buf, "NetworkVideoTransmitter") ||
            strcasestr_local(rx_buf, "onvif")) {
            xSemaphoreTake(s_disc_lock, portMAX_DELAY);
            record_real_device_locked(VESTA_DEV_KIND_CAMERA, src.sin_addr.s_addr, 554, NULL,
                                      VESTA_DEV_STATE_PRESENT, VESTA_CONF_HIGH);
            xSemaphoreGive(s_disc_lock);
        }
    }

    close(sock);
}

static bool probe_xbox_udp(uint32_t target_ipv4_net, int64_t deadline_us,
                           char *rx_buf, size_t rx_buf_len)
{
    int step_ms = clamp_step_timeout_ms(deadline_us, VESTA_PROBE_XBOX_TIMEOUT_MS);
    if (step_ms <= 0) {
        return false;
    }

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        return false;
    }

    int bcast = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));

    /* Xbox SmartGlass / Discovery request packet (UDP 5050) */
    static const uint8_t XBOX_DD_REQ[16] = {
        0xdd, 0x00, 0x00, 0x0a, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x02
    };

    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(5050);

    if (target_ipv4_net != 0) {
        dst.sin_addr.s_addr = target_ipv4_net;
        sendto(sock, XBOX_DD_REQ, sizeof(XBOX_DD_REQ), 0, (struct sockaddr *)&dst, sizeof(dst));
    } else {
        dst.sin_addr.s_addr = get_local_subnet_broadcast();
        sendto(sock, XBOX_DD_REQ, sizeof(XBOX_DD_REQ), 0, (struct sockaddr *)&dst, sizeof(dst));
        dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
        sendto(sock, XBOX_DD_REQ, sizeof(XBOX_DD_REQ), 0, (struct sockaddr *)&dst, sizeof(dst));
    }

    bool confirmed = false;
    int64_t step_end_us = esp_timer_get_time() + (int64_t)step_ms * 1000LL;
    if (step_end_us > deadline_us) {
        step_end_us = deadline_us;
    }

    while (true) {
        int64_t rem_us = step_end_us - esp_timer_get_time();
        if (rem_us <= 0) {
            break;
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        struct timeval tv = {
            .tv_sec = (long)(rem_us / 1000000LL),
            .tv_usec = (long)(rem_us % 1000000LL),
        };
        int ready = select(sock + 1, &rfds, NULL, NULL, &tv);
        if (ready <= 0) {
            break;
        }

        struct sockaddr_in src = {0};
        socklen_t slen = sizeof(src);
        ssize_t n = recvfrom(sock, rx_buf, rx_buf_len, 0,
                             (struct sockaddr *)&src, &slen);
        if (n >= 4 && (uint8_t)rx_buf[0] == 0xdd && (uint8_t)rx_buf[1] == 0x01) {
            vesta_xbox_learn_from_discovery_packet((const uint8_t *)rx_buf, (size_t)n);
            xSemaphoreTake(s_disc_lock, portMAX_DELAY);
            record_real_device_locked(VESTA_DEV_KIND_XBOX, src.sin_addr.s_addr, 5050,
                                      "Xbox Series S", VESTA_DEV_STATE_PRESENT, VESTA_CONF_HIGH);
            xSemaphoreGive(s_disc_lock);
            confirmed = true;
            if (target_ipv4_net != 0) {
                break;
            }
        }
    }

    close(sock);
    return confirmed;
}

static bool probe_ps4_udp(uint32_t target_ipv4_net, int64_t deadline_us,
                          char *rx_buf, size_t rx_buf_len)
{
    int step_ms = clamp_step_timeout_ms(deadline_us, VESTA_PROBE_PS4_TIMEOUT_MS);
    if (step_ms <= 0) {
        return false;
    }

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        return false;
    }

    int bcast = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));

    static const char PS4_SRCH[] =
        "SRCH * HTTP/1.1\n"
        "device-discovery-protocol-version:00020020\n";

    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(987);

    if (target_ipv4_net != 0) {
        dst.sin_addr.s_addr = target_ipv4_net;
        sendto(sock, PS4_SRCH, strlen(PS4_SRCH), 0, (struct sockaddr *)&dst, sizeof(dst));
    } else {
        dst.sin_addr.s_addr = get_local_subnet_broadcast();
        sendto(sock, PS4_SRCH, strlen(PS4_SRCH), 0, (struct sockaddr *)&dst, sizeof(dst));
        dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
        sendto(sock, PS4_SRCH, strlen(PS4_SRCH), 0, (struct sockaddr *)&dst, sizeof(dst));
    }

    bool confirmed = false;
    int64_t step_end_us = esp_timer_get_time() + (int64_t)step_ms * 1000LL;
    if (step_end_us > deadline_us) {
        step_end_us = deadline_us;
    }

    while (true) {
        int64_t rem_us = step_end_us - esp_timer_get_time();
        if (rem_us <= 0) {
            break;
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        struct timeval tv = {
            .tv_sec = (long)(rem_us / 1000000LL),
            .tv_usec = (long)(rem_us % 1000000LL),
        };
        int ready = select(sock + 1, &rfds, NULL, NULL, &tv);
        if (ready <= 0) {
            break;
        }

        struct sockaddr_in src = {0};
        socklen_t slen = sizeof(src);
        ssize_t n = recvfrom(sock, rx_buf, rx_buf_len - 1, 0,
                             (struct sockaddr *)&src, &slen);
        if (n <= 0) {
            continue;
        }
        rx_buf[n] = '\0';

        if (strcasestr_local(rx_buf, "PS4") || strcasestr_local(rx_buf, "host-type")) {
            vesta_dev_state_t st = strcasestr_local(rx_buf, "620")
                                       ? VESTA_DEV_STATE_STANDBY
                                       : VESTA_DEV_STATE_PRESENT;
            xSemaphoreTake(s_disc_lock, portMAX_DELAY);
            record_real_device_locked(VESTA_DEV_KIND_PS4, src.sin_addr.s_addr, 987,
                                      "PlayStation 4", st, VESTA_CONF_HIGH);
            xSemaphoreGive(s_disc_lock);
            confirmed = true;
            if (target_ipv4_net != 0) {
                break;
            }
        }
    }

    close(sock);
    return confirmed;
}

static bool probe_tcp_port(uint32_t ipv4_net, uint16_t port, int64_t deadline_us)
{
    if (ipv4_net == 0 || port == 0) {
        return false;
    }
    int step_ms = clamp_step_timeout_ms(deadline_us, VESTA_PROBE_TCP_TIMEOUT_MS);
    if (step_ms <= 0) {
        return false;
    }

    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock < 0) {
        return false;
    }

    int flags = fcntl(sock, F_GETFL, 0);
    fcntl(sock, F_SETFL, flags | O_NONBLOCK);

    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    dst.sin_addr.s_addr = ipv4_net;

    int rc = connect(sock, (struct sockaddr *)&dst, sizeof(dst));
    bool ok = false;
    if (rc == 0) {
        ok = true;
    } else if (errno == EINPROGRESS) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(sock, &wfds);
        struct timeval tv = {
            .tv_sec = step_ms / 1000,
            .tv_usec = (step_ms % 1000) * 1000,
        };
        if (select(sock + 1, NULL, &wfds, NULL, &tv) > 0) {
            int so_err = 0;
            socklen_t len = sizeof(so_err);
            if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0) {
                ok = true;
            }
        }
    }

    close(sock);
    return ok;
}

/* Serialize one device entry strictly following privacy rules (NO IP, MAC, or SSID) */
static cJSON *serialize_device_locked(const vesta_device_entry_t *e, int64_t now_s)
{
    cJSON *obj = cJSON_CreateObject();
    if (!obj) {
        return NULL;
    }

    cJSON_AddStringToObject(obj, "name", e->name);
    cJSON_AddStringToObject(obj, "type", e->type);
    cJSON_AddStringToObject(obj, "state", state_to_str(e->state));
    cJSON_AddStringToObject(obj, "confidence", confidence_to_str(e->confidence));

    if (e->simulated) {
        cJSON_AddNumberToObject(obj, "last_confirmed_ago_s", 0);
    } else if (e->ever_confirmed && e->state != VESTA_DEV_STATE_EXPIRED &&
               e->state != VESTA_DEV_STATE_ABSENT) {
        int64_t ago = now_s - e->last_confirmed_mono_s;
        if (ago < 0) ago = 0;
        cJSON_AddNumberToObject(obj, "last_confirmed_ago_s", (double)ago);
    } else {
        cJSON_AddNullToObject(obj, "last_confirmed_ago_s");
    }

    cJSON_AddBoolToObject(obj, "simulated", e->simulated);
    if (e->closed_local) {
        cJSON_AddStringToObject(obj, "local_control", "closed");
    }
    return obj;
}

esp_err_t vesta_discovery_run_discover(int64_t deadline_us,
                                       int *out_real_confirmed,
                                       cJSON **out_data)
{
    if (!out_real_confirmed || !out_data) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_real_confirmed = 0;
    *out_data = NULL;

    if (!s_disc_lock) {
        return ESP_ERR_INVALID_STATE;
    }

    int64_t scan_start_us = esp_timer_get_time();

    char *rx_buf = calloc(1, VESTA_PROBE_RX_BUF_SIZE);
    if (!rx_buf) {
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_disc_lock, portMAX_DELAY);
    expire_stale_entries_locked(mono_now_s());
    xSemaphoreGive(s_disc_lock);

    if (vesta_wifi_is_connected()) {
        probe_ssdp(deadline_us, rx_buf, VESTA_PROBE_RX_BUF_SIZE);
        probe_mdns(deadline_us, rx_buf, VESTA_PROBE_RX_BUF_SIZE);
        probe_onvif_ws_discovery(deadline_us, rx_buf, VESTA_PROBE_RX_BUF_SIZE);
        probe_xbox_udp(0, deadline_us, rx_buf, VESTA_PROBE_RX_BUF_SIZE);
        probe_ps4_udp(0, deadline_us, rx_buf, VESTA_PROBE_RX_BUF_SIZE);
    }

    free(rx_buf);

    cJSON *data = cJSON_CreateObject();
    if (!data) {
        return ESP_ERR_NO_MEM;
    }
    cJSON *arr = cJSON_AddArrayToObject(data, "devices");
    if (!arr) {
        cJSON_Delete(data);
        return ESP_ERR_NO_MEM;
    }

    int real_confirmed = 0;
    int simulated_count = 0;
    int64_t now_s = mono_now_s();

    xSemaphoreTake(s_disc_lock, portMAX_DELAY);
    expire_stale_entries_locked(now_s);
    for (int i = 0; i < VESTA_MAX_TRACKED_DEVICES; i++) {
        const vesta_device_entry_t *e = &s_devices[i];
        if (!e->in_use) {
            continue;
        }
        cJSON *item = serialize_device_locked(e, now_s);
        if (item) {
            cJSON_AddItemToArray(arr, item);
        }
        if (e->simulated) {
            simulated_count++;
        } else if (!e->closed_local &&
                   (e->state == VESTA_DEV_STATE_PRESENT || e->state == VESTA_DEV_STATE_STANDBY)) {
            real_confirmed++;
        }
    }
    xSemaphoreGive(s_disc_lock);

    int64_t elapsed_ms = (esp_timer_get_time() - scan_start_us) / 1000LL;
    cJSON_AddNumberToObject(data, "real_confirmed_count", real_confirmed);
    cJSON_AddNumberToObject(data, "simulated_count", simulated_count);
    cJSON_AddNumberToObject(data, "presence_ttl_s", VESTA_PRESENCE_TTL_S);
    cJSON_AddNumberToObject(data, "scan_duration_ms", (double)elapsed_ms);

    ESP_LOGI(TAG, "LAN discovery completed in %lld ms: real_confirmed=%d, simulated=%d",
             (long long)elapsed_ms, real_confirmed, simulated_count);

    *out_real_confirmed = real_confirmed;
    *out_data = data;
    return ESP_OK;
}

static bool target_matches_entry(const char *target, const vesta_device_entry_t *e)
{
    if (!target || !e || !e->in_use) {
        return false;
    }
    if (strcasecmp(target, e->slug) == 0 || strcasecmp(target, e->name) == 0) {
        return true;
    }
    switch (e->kind) {
        case VESTA_DEV_KIND_XBOX:
            return strcasecmp(target, "xbox") == 0 || strcasecmp(target, "xbox-series-s") == 0;
        case VESTA_DEV_KIND_CHROMECAST:
            return strcasecmp(target, "chromecast") == 0 ||
                   strcasecmp(target, "sala-de-estar") == 0 ||
                   strcasecmp(target, "sala de estar") == 0 ||
                   strcasecmp(target, "chromecast-sala") == 0;
        case VESTA_DEV_KIND_FIRETV:
            return strcasecmp(target, "fire-tv") == 0 || strcasecmp(target, "firetv") == 0 ||
                   strcasecmp(target, "fire-tv-stick") == 0;
        case VESTA_DEV_KIND_PS4:
            return strcasecmp(target, "ps4") == 0 || strcasecmp(target, "playstation") == 0 ||
                   strcasecmp(target, "playstation-4") == 0;
        case VESTA_DEV_KIND_CAMERA:
            return strcasecmp(target, "camera") == 0 || strcasecmp(target, "cameras") == 0 ||
                   strcasestr_local(e->slug, target) != NULL;
        case VESTA_DEV_KIND_ECHO_DOT:
            return strcasecmp(target, "echo") == 0 || strcasecmp(target, "echo-dot") == 0 ||
                   strcasecmp(target, "alexa") == 0;
        case VESTA_DEV_KIND_SIM_PLUG:
            return strcasecmp(target, "tomada") == 0 || strcasecmp(target, "smart-plug") == 0 ||
                   strcasecmp(target, "tomada-simulada") == 0;
        case VESTA_DEV_KIND_SIM_SWITCH:
            return strcasecmp(target, "interruptor") == 0 ||
                   strcasecmp(target, "smart-switch") == 0 ||
                   strcasecmp(target, "interruptor-simulado") == 0;
        default:
            return false;
    }
}

static vesta_dev_kind_t target_alias_to_kind(const char *target)
{
    if (!target) return VESTA_DEV_KIND_UNKNOWN;
    if (strcasecmp(target, "xbox") == 0 || strcasecmp(target, "xbox-series-s") == 0) {
        return VESTA_DEV_KIND_XBOX;
    }
    if (strcasecmp(target, "chromecast") == 0) {
        return VESTA_DEV_KIND_CHROMECAST;
    }
    if (strcasecmp(target, "fire-tv") == 0 || strcasecmp(target, "firetv") == 0 ||
        strcasecmp(target, "fire-tv-stick") == 0) {
        return VESTA_DEV_KIND_FIRETV;
    }
    if (strcasecmp(target, "ps4") == 0 || strcasecmp(target, "playstation") == 0 ||
        strcasecmp(target, "playstation-4") == 0) {
        return VESTA_DEV_KIND_PS4;
    }
    if (strcasestr_local(target, "camera") != NULL) {
        return VESTA_DEV_KIND_CAMERA;
    }
    return VESTA_DEV_KIND_UNKNOWN;
}

static void active_probe_entry(int idx, int64_t deadline_us, char *rx_buf, size_t rx_buf_len)
{
    vesta_dev_kind_t kind = VESTA_DEV_KIND_UNKNOWN;
    uint32_t ipv4_net = 0;
    uint16_t port = 0;

    xSemaphoreTake(s_disc_lock, portMAX_DELAY);
    if (idx >= 0 && idx < VESTA_MAX_TRACKED_DEVICES &&
        s_devices[idx].in_use && !s_devices[idx].simulated && !s_devices[idx].closed_local) {
        kind = s_devices[idx].kind;
        ipv4_net = s_devices[idx].ipv4_net;
        port = s_devices[idx].probe_port;
    }
    xSemaphoreGive(s_disc_lock);

    if (ipv4_net == 0 || kind == VESTA_DEV_KIND_UNKNOWN) {
        return;
    }

    bool live_ok = false;
    if (kind == VESTA_DEV_KIND_XBOX) {
        live_ok = probe_xbox_udp(ipv4_net, deadline_us, rx_buf, rx_buf_len);
    } else if (kind == VESTA_DEV_KIND_PS4) {
        live_ok = probe_ps4_udp(ipv4_net, deadline_us, rx_buf, rx_buf_len);
    } else if (port != 0) {
        live_ok = probe_tcp_port(ipv4_net, port, deadline_us);
        if (live_ok) {
            xSemaphoreTake(s_disc_lock, portMAX_DELAY);
            if (s_devices[idx].in_use && s_devices[idx].ipv4_net == ipv4_net) {
                s_devices[idx].ever_confirmed = true;
                s_devices[idx].last_confirmed_mono_s = mono_now_s();
                s_devices[idx].state = VESTA_DEV_STATE_PRESENT;
                s_devices[idx].confidence = VESTA_CONF_HIGH;
            }
            xSemaphoreGive(s_disc_lock);
        }
    }

    /* If live probe failed, downgrade confidence if still within TTL, or expire if past TTL */
    if (!live_ok) {
        int64_t now_s = mono_now_s();
        xSemaphoreTake(s_disc_lock, portMAX_DELAY);
        if (s_devices[idx].in_use && s_devices[idx].ipv4_net == ipv4_net) {
            if (!s_devices[idx].ever_confirmed ||
                (now_s - s_devices[idx].last_confirmed_mono_s) > VESTA_PRESENCE_TTL_S) {
                s_devices[idx].state = VESTA_DEV_STATE_EXPIRED;
                s_devices[idx].confidence = VESTA_CONF_NONE;
            } else {
                s_devices[idx].confidence = VESTA_CONF_LOW;
            }
        }
        xSemaphoreGive(s_disc_lock);
    }
}

esp_err_t vesta_discovery_run_presence(const char *target,
                                       const char *channel_vesta_id,
                                       int64_t deadline_us,
                                       bool *out_confirmed,
                                       bool *out_is_simulated,
                                       bool *out_is_closed_local,
                                       bool *out_target_unknown,
                                       cJSON **out_data)
{
    if (!target || !out_confirmed || !out_is_simulated || !out_is_closed_local ||
        !out_target_unknown || !out_data) {
        return ESP_ERR_INVALID_ARG;
    }

    *out_confirmed = false;
    *out_is_simulated = false;
    *out_is_closed_local = false;
    *out_target_unknown = false;
    *out_data = NULL;

    if (!s_disc_lock) {
        return ESP_ERR_INVALID_STATE;
    }

    bool check_all = (strcasecmp(target, "all") == 0 ||
                      strcasecmp(target, "lan") == 0 ||
                      strcasecmp(target, "self") == 0 ||
                      (channel_vesta_id && strcmp(target, channel_vesta_id) == 0));

    char *rx_buf = calloc(1, VESTA_PROBE_RX_BUF_SIZE);
    if (!rx_buf) {
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_disc_lock, portMAX_DELAY);
    expire_stale_entries_locked(mono_now_s());
    xSemaphoreGive(s_disc_lock);

    if (check_all) {
        /* Actively re-probe known real devices in RAM within budget */
        for (int i = 0; i < VESTA_MAX_TRACKED_DEVICES; i++) {
            if (remaining_budget_ms(deadline_us) <= 80) {
                break;
            }
            active_probe_entry(i, deadline_us, rx_buf, VESTA_PROBE_RX_BUF_SIZE);
        }
        free(rx_buf);

        cJSON *data = cJSON_CreateObject();
        if (!data) {
            return ESP_ERR_NO_MEM;
        }
        cJSON *arr = cJSON_AddArrayToObject(data, "devices");
        if (!arr) {
            cJSON_Delete(data);
            return ESP_ERR_NO_MEM;
        }

        int present_real = 0;
        int64_t now_s = mono_now_s();
        xSemaphoreTake(s_disc_lock, portMAX_DELAY);
        expire_stale_entries_locked(now_s);
        for (int i = 0; i < VESTA_MAX_TRACKED_DEVICES; i++) {
            const vesta_device_entry_t *e = &s_devices[i];
            if (!e->in_use) {
                continue;
            }
            cJSON *item = serialize_device_locked(e, now_s);
            if (item) {
                cJSON_AddItemToArray(arr, item);
            }
            if (!e->simulated && !e->closed_local &&
                (e->state == VESTA_DEV_STATE_PRESENT || e->state == VESTA_DEV_STATE_STANDBY)) {
                present_real++;
            }
        }
        xSemaphoreGive(s_disc_lock);

        cJSON_AddNumberToObject(data, "present_real_count", present_real);
        cJSON_AddNumberToObject(data, "presence_ttl_s", VESTA_PRESENCE_TTL_S);

        *out_confirmed = (present_real > 0);
        *out_data = data;
        return ESP_OK;
    }

    /* Specific device target */
    int matched_idx = -1;
    xSemaphoreTake(s_disc_lock, portMAX_DELAY);
    for (int i = 0; i < VESTA_MAX_TRACKED_DEVICES; i++) {
        if (target_matches_entry(target, &s_devices[i])) {
            matched_idx = i;
            break;
        }
    }
    xSemaphoreGive(s_disc_lock);

    /* If target is a known real device alias not yet in cache, run a quick targeted probe */
    if (matched_idx < 0 && vesta_wifi_is_connected()) {
        vesta_dev_kind_t alias_kind = target_alias_to_kind(target);
        if (alias_kind == VESTA_DEV_KIND_XBOX) {
            probe_xbox_udp(0, deadline_us, rx_buf, VESTA_PROBE_RX_BUF_SIZE);
        } else if (alias_kind == VESTA_DEV_KIND_PS4) {
            probe_ps4_udp(0, deadline_us, rx_buf, VESTA_PROBE_RX_BUF_SIZE);
        } else if (alias_kind == VESTA_DEV_KIND_CHROMECAST || alias_kind == VESTA_DEV_KIND_FIRETV) {
            probe_ssdp(deadline_us, rx_buf, VESTA_PROBE_RX_BUF_SIZE);
            probe_mdns(deadline_us, rx_buf, VESTA_PROBE_RX_BUF_SIZE);
        } else if (alias_kind == VESTA_DEV_KIND_CAMERA) {
            probe_onvif_ws_discovery(deadline_us, rx_buf, VESTA_PROBE_RX_BUF_SIZE);
            probe_ssdp(deadline_us, rx_buf, VESTA_PROBE_RX_BUF_SIZE);
        }

        if (alias_kind != VESTA_DEV_KIND_UNKNOWN) {
            xSemaphoreTake(s_disc_lock, portMAX_DELAY);
            for (int i = 0; i < VESTA_MAX_TRACKED_DEVICES; i++) {
                if (target_matches_entry(target, &s_devices[i])) {
                    matched_idx = i;
                    break;
                }
            }
            xSemaphoreGive(s_disc_lock);

            if (matched_idx < 0) {
                free(rx_buf);
                /* Known real equipment type, but did not confirm presence on LAN */
                cJSON *data = cJSON_CreateObject();
                if (!data) return ESP_ERR_NO_MEM;
                cJSON_AddStringToObject(data, "name", target);
                cJSON_AddStringToObject(data, "type",
                                        (alias_kind == VESTA_DEV_KIND_CAMERA) ? "camera" :
                                        (alias_kind == VESTA_DEV_KIND_XBOX || alias_kind == VESTA_DEV_KIND_PS4) ? "console" : "media_player");
                cJSON_AddStringToObject(data, "state", "absent");
                cJSON_AddStringToObject(data, "confidence", "none");
                cJSON_AddNullToObject(data, "last_confirmed_ago_s");
                cJSON_AddBoolToObject(data, "simulated", false);
                cJSON_AddNumberToObject(data, "presence_ttl_s", VESTA_PRESENCE_TTL_S);
                *out_confirmed = false;
                *out_data = data;
                return ESP_OK;
            }
        }
    }

    if (matched_idx < 0) {
        free(rx_buf);
        *out_target_unknown = true;
        return ESP_OK;
    }

    active_probe_entry(matched_idx, deadline_us, rx_buf, VESTA_PROBE_RX_BUF_SIZE);
    free(rx_buf);

    int64_t now_s = mono_now_s();
    xSemaphoreTake(s_disc_lock, portMAX_DELAY);
    expire_stale_entries_locked(now_s);
    const vesta_device_entry_t *e = &s_devices[matched_idx];
    cJSON *data = serialize_device_locked(e, now_s);
    if (data) {
        cJSON_AddNumberToObject(data, "presence_ttl_s", VESTA_PRESENCE_TTL_S);
    }
    *out_is_simulated = e->simulated;
    *out_is_closed_local = e->closed_local;
    *out_confirmed = (!e->simulated && !e->closed_local &&
                      (e->state == VESTA_DEV_STATE_PRESENT || e->state == VESTA_DEV_STATE_STANDBY));
    xSemaphoreGive(s_disc_lock);

    if (!data) {
        return ESP_ERR_NO_MEM;
    }
    *out_data = data;
    return ESP_OK;
}

static bool scan_subnet_for_adb_5555(int64_t deadline_us, uint32_t *out_ipv4_net)
{
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!sta) {
        return false;
    }
    esp_netif_ip_info_t info = {0};
    if (esp_netif_get_ip_info(sta, &info) != ESP_OK || info.ip.addr == 0) {
        return false;
    }

    uint32_t self_host = ntohl(info.ip.addr);
    uint32_t net_base = self_host & 0xFFFFFF00U;
    uint32_t gw_host = ntohl(info.gw.addr);

    /* Keep concurrency <= 4 sockets to stay safely within CONFIG_LWIP_MAX_SOCKETS=10 */
    const int batch_max = 4;
    int socks[4];
    uint32_t addrs[4];

    for (uint32_t host = 1; host <= 254; ) {
        if (remaining_budget_ms(deadline_us) <= 150) {
            break;
        }

        int count = 0;
        int max_fd = -1;
        fd_set wfds;
        FD_ZERO(&wfds);

        while (host <= 254 && count < batch_max) {
            uint32_t cand_host = net_base | host;
            host++;
            if (cand_host == self_host || cand_host == gw_host) {
                continue;
            }
            int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s < 0) {
                break;
            }
            int fl = fcntl(s, F_GETFL, 0);
            fcntl(s, F_SETFL, fl | O_NONBLOCK);

            struct sockaddr_in dst = {0};
            dst.sin_family = AF_INET;
            dst.sin_port = htons(5555);
            dst.sin_addr.s_addr = htonl(cand_host);

            int rc = connect(s, (struct sockaddr *)&dst, sizeof(dst));
            if (rc == 0) {
                /* Immediate connect success */
                for (int k = 0; k < count; k++) close(socks[k]);
                close(s);
                *out_ipv4_net = htonl(cand_host);
                return true;
            }
            if (errno != EINPROGRESS) {
                close(s);
                continue;
            }
            socks[count] = s;
            addrs[count] = htonl(cand_host);
            FD_SET(s, &wfds);
            if (s > max_fd) max_fd = s;
            count++;
        }

        if (count == 0) {
            continue;
        }

        int step_ms = clamp_step_timeout_ms(deadline_us, 85);
        if (step_ms <= 0) {
            for (int k = 0; k < count; k++) close(socks[k]);
            break;
        }

        struct timeval tv = { .tv_sec = step_ms / 1000, .tv_usec = (step_ms % 1000) * 1000 };
        int ready = select(max_fd + 1, NULL, &wfds, NULL, &tv);
        bool found = false;
        uint32_t found_ip = 0;

        if (ready > 0) {
            for (int k = 0; k < count; k++) {
                if (FD_ISSET(socks[k], &wfds)) {
                    int so_err = 0;
                    socklen_t len = sizeof(so_err);
                    if (getsockopt(socks[k], SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 &&
                        so_err == 0) {
                        found = true;
                        found_ip = addrs[k];
                        break;
                    }
                }
            }
        }

        for (int k = 0; k < count; k++) {
            close(socks[k]);
        }

        if (found) {
            *out_ipv4_net = found_ip;
            return true;
        }
    }

    return false;
}

bool vesta_discovery_locate_firetv_adb(int64_t deadline_us, uint32_t *out_ipv4_net)
{
    if (!out_ipv4_net || !s_disc_lock) {
        return false;
    }
    *out_ipv4_net = 0;

    /* 1. Fast path: check in-RAM discovery cache */
    xSemaphoreTake(s_disc_lock, portMAX_DELAY);
    for (int i = 0; i < VESTA_MAX_TRACKED_DEVICES; i++) {
        if (s_devices[i].in_use && s_devices[i].kind == VESTA_DEV_KIND_FIRETV &&
            s_devices[i].ipv4_net != 0) {
            *out_ipv4_net = s_devices[i].ipv4_net;
            xSemaphoreGive(s_disc_lock);
            return true;
        }
    }
    xSemaphoreGive(s_disc_lock);

    if (!vesta_wifi_is_connected()) {
        return false;
    }

    /* 2. Quick SSDP + mDNS lookup */
    char *rx_buf = calloc(1, VESTA_PROBE_RX_BUF_SIZE);
    if (rx_buf) {
        probe_ssdp(deadline_us, rx_buf, VESTA_PROBE_RX_BUF_SIZE);
        probe_mdns(deadline_us, rx_buf, VESTA_PROBE_RX_BUF_SIZE);
        free(rx_buf);
    }

    xSemaphoreTake(s_disc_lock, portMAX_DELAY);
    for (int i = 0; i < VESTA_MAX_TRACKED_DEVICES; i++) {
        if (s_devices[i].in_use && s_devices[i].kind == VESTA_DEV_KIND_FIRETV &&
            s_devices[i].ipv4_net != 0) {
            *out_ipv4_net = s_devices[i].ipv4_net;
            xSemaphoreGive(s_disc_lock);
            return true;
        }
    }
    xSemaphoreGive(s_disc_lock);

    /* 3. Bounded local /24 TCP port 5555 fallback (handles routers that filter 2.4/5GHz multicast) */
    uint32_t adb_ip = 0;
    if (scan_subnet_for_adb_5555(deadline_us, &adb_ip) && adb_ip != 0) {
        xSemaphoreTake(s_disc_lock, portMAX_DELAY);
        record_real_device_locked(VESTA_DEV_KIND_FIRETV, adb_ip, 5555,
                                  "Fire TV Stick", VESTA_DEV_STATE_PRESENT, VESTA_CONF_HIGH);
        xSemaphoreGive(s_disc_lock);
        ESP_LOGI(TAG, "Located Fire TV Stick via local ADB port probe (address kept in RAM only)");
        *out_ipv4_net = adb_ip;
        return true;
    }

    return false;
}

bool vesta_discovery_locate_chromecast(int64_t deadline_us, uint32_t *out_ipv4_net)
{
    if (!out_ipv4_net || !s_disc_lock) {
        return false;
    }
    *out_ipv4_net = 0;

    /* 1. Fast path: check in-RAM discovery cache */
    xSemaphoreTake(s_disc_lock, portMAX_DELAY);
    for (int i = 0; i < VESTA_MAX_TRACKED_DEVICES; i++) {
        if (s_devices[i].in_use && s_devices[i].kind == VESTA_DEV_KIND_CHROMECAST &&
            s_devices[i].ipv4_net != 0) {
            *out_ipv4_net = s_devices[i].ipv4_net;
            xSemaphoreGive(s_disc_lock);
            return true;
        }
    }
    xSemaphoreGive(s_disc_lock);

    if (!vesta_wifi_is_connected()) {
        return false;
    }

    /* 2. Quick mDNS + SSDP lookup */
    char *rx_buf = calloc(1, VESTA_PROBE_RX_BUF_SIZE);
    if (rx_buf) {
        probe_mdns(deadline_us, rx_buf, VESTA_PROBE_RX_BUF_SIZE);
        probe_ssdp(deadline_us, rx_buf, VESTA_PROBE_RX_BUF_SIZE);
        free(rx_buf);
    }

    xSemaphoreTake(s_disc_lock, portMAX_DELAY);
    for (int i = 0; i < VESTA_MAX_TRACKED_DEVICES; i++) {
        if (s_devices[i].in_use && s_devices[i].kind == VESTA_DEV_KIND_CHROMECAST &&
            s_devices[i].ipv4_net != 0) {
            *out_ipv4_net = s_devices[i].ipv4_net;
            xSemaphoreGive(s_disc_lock);
            return true;
        }
    }
    xSemaphoreGive(s_disc_lock);

    return false;
}

bool vesta_discovery_get_xbox_cached_ipv4(uint32_t *out_ipv4_net)
{
    if (!out_ipv4_net || !s_disc_lock) {
        return false;
    }
    *out_ipv4_net = 0;
    xSemaphoreTake(s_disc_lock, portMAX_DELAY);
    for (int i = 0; i < VESTA_MAX_TRACKED_DEVICES; i++) {
        if (s_devices[i].in_use && s_devices[i].kind == VESTA_DEV_KIND_XBOX &&
            s_devices[i].ipv4_net != 0) {
            *out_ipv4_net = s_devices[i].ipv4_net;
            xSemaphoreGive(s_disc_lock);
            return true;
        }
    }
    xSemaphoreGive(s_disc_lock);
    return false;
}
