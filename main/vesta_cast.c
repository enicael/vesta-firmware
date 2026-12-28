#include "vesta_cast.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include "cJSON.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/ssl.h"

static const char *TAG = "vesta_cast";

#define CAST_PORT                 8009
#define CAST_CONNECT_TIMEOUT_MS   1200
#define CAST_IO_STEP_TIMEOUT_MS   500
#define CAST_MAX_FRAME_BYTES      6144
#define CAST_DEFAULT_RECEIVER_ID  "CC1AD845"
#define CAST_BACKDROP_APP_ID      "E8C28D3C"

#define NS_CONNECTION             "urn:x-cast:com.google.cast.tp.connection"
#define NS_HEARTBEAT              "urn:x-cast:com.google.cast.tp.heartbeat"
#define NS_RECEIVER               "urn:x-cast:com.google.cast.receiver"
#define NS_MEDIA                  "urn:x-cast:com.google.cast.media"

/*
 * Fixed allowlist catalog of Chromecast demo media stored in flash (.rodata).
 * Zero arbitrary URLs, zero user string interpolation.
 */
typedef struct {
    vesta_cast_media_t media;
    const char *id;
    const char *title;
    const char *content_url;
    const char *content_type;
    vesta_cast_media_type_t media_type;
} vesta_cast_media_spec_t;

static const vesta_cast_media_spec_t s_cast_catalog[] = {
    {
        .media = VESTA_CAST_MEDIA_DEMO_VIDEO,
        .id = "demo-video",
        .title = "Big Buck Bunny (Vesta Demo)",
        .content_url = "https://commondatastorage.googleapis.com/gtv-videos-bucket/sample/BigBuckBunny.mp4",
        .content_type = "video/mp4",
        .media_type = VESTA_CAST_MEDIA_TYPE_VIDEO,
    },
    {
        .media = VESTA_CAST_MEDIA_DEMO_SHORT,
        .id = "demo-short",
        .title = "For Bigger Blazes (Vesta Demo)",
        .content_url = "https://commondatastorage.googleapis.com/gtv-videos-bucket/sample/ForBiggerBlazes.mp4",
        .content_type = "video/mp4",
        .media_type = VESTA_CAST_MEDIA_TYPE_VIDEO,
    },
    {
        .media = VESTA_CAST_MEDIA_DEMO_AUDIO,
        .id = "demo-audio",
        .title = "Som Demo (Vesta)",
        .content_url = "https://www.soundhelix.com/examples/mp3/SoundHelix-Song-1.mp3",
        .content_type = "audio/mpeg",
        .media_type = VESTA_CAST_MEDIA_TYPE_AUDIO,
    },
};

static const vesta_cast_media_spec_t *get_media_spec(vesta_cast_media_t media)
{
    for (size_t i = 0; i < sizeof(s_cast_catalog) / sizeof(s_cast_catalog[0]); i++) {
        if (s_cast_catalog[i].media == media) {
            return &s_cast_catalog[i];
        }
    }
    return &s_cast_catalog[0];
}

const char *vesta_cast_action_to_str(vesta_cast_action_t action)
{
    return (action == VESTA_CAST_ACTION_STOP) ? "stop" : "play";
}

bool vesta_cast_parse_action(const char *str, vesta_cast_action_t *out_action)
{
    if (!str || !out_action) {
        return false;
    }
    if (strcasecmp(str, "play") == 0 || strcasecmp(str, "tocar") == 0) {
        *out_action = VESTA_CAST_ACTION_PLAY;
        return true;
    }
    if (strcasecmp(str, "stop") == 0 || strcasecmp(str, "parar") == 0) {
        *out_action = VESTA_CAST_ACTION_STOP;
        return true;
    }
    return false;
}

const char *vesta_cast_media_to_id(vesta_cast_media_t media)
{
    return get_media_spec(media)->id;
}

const char *vesta_cast_media_to_title(vesta_cast_media_t media)
{
    return get_media_spec(media)->title;
}

const char *vesta_cast_media_to_type_str(vesta_cast_media_t media)
{
    return (get_media_spec(media)->media_type == VESTA_CAST_MEDIA_TYPE_AUDIO) ? "audio" : "video";
}

const char *vesta_cast_media_to_mime(vesta_cast_media_t media)
{
    return get_media_spec(media)->content_type;
}

const char *vesta_cast_stream_type_to_str(vesta_cast_stream_type_t st)
{
    return (st == VESTA_CAST_STREAM_LIVE) ? "live" : "buffered";
}

const char *vesta_cast_media_type_to_str(vesta_cast_media_type_t mt)
{
    return (mt == VESTA_CAST_MEDIA_TYPE_AUDIO) ? "audio" : "video";
}

bool vesta_cast_is_allowed_mime(vesta_cast_media_type_t media_type, const char *mime)
{
    if (!mime || mime[0] == '\0') {
        return false;
    }
    if (media_type == VESTA_CAST_MEDIA_TYPE_AUDIO) {
        return strcasecmp(mime, "audio/mpeg") == 0 ||
               strcasecmp(mime, "audio/mp4") == 0 ||
               strcasecmp(mime, "audio/aac") == 0 ||
               strcasecmp(mime, "audio/ogg") == 0 ||
               strcasecmp(mime, "audio/wav") == 0 ||
               strcasecmp(mime, "audio/flac") == 0 ||
               strcasecmp(mime, "audio/webm") == 0;
    }
    return strcasecmp(mime, "video/mp4") == 0 ||
           strcasecmp(mime, "video/webm") == 0 ||
           strcasecmp(mime, "application/x-mpegURL") == 0 ||
           strcasecmp(mime, "application/vnd.apple.mpegurl") == 0 ||
           strcasecmp(mime, "application/dash+xml") == 0;
}

static bool is_private_or_reserved_ipv4(uint32_t ip_host_order)
{
    uint8_t a = (uint8_t)((ip_host_order >> 24) & 0xFFU);
    uint8_t b = (uint8_t)((ip_host_order >> 16) & 0xFFU);
    uint8_t c = (uint8_t)((ip_host_order >> 8) & 0xFFU);

    if (a == 0) return true;                                  /* 0.0.0.0/8 */
    if (a == 10) return true;                                 /* 10.0.0.0/8 */
    if (a == 100 && (b >= 64 && b <= 127)) return true;       /* 100.64.0.0/10 CGNAT */
    if (a == 127) return true;                                /* 127.0.0.0/8 loopback */
    if (a == 169 && b == 254) return true;                    /* 169.254.0.0/16 link-local */
    if (a == 172 && (b >= 16 && b <= 31)) return true;        /* 172.16.0.0/12 private */
    if (a == 192 && b == 0 && (c == 0 || c == 2)) return true;/* 192.0.0.0/24, 192.0.2.0/24 */
    if (a == 192 && b == 168) return true;                    /* 192.168.0.0/16 private */
    if (a == 198 && (b == 18 || b == 19)) return true;        /* 198.18.0.0/15 benchmark */
    if (a == 198 && b == 51 && c == 100) return true;         /* 198.51.100.0/24 TEST-NET-2 */
    if (a == 203 && b == 0 && c == 113) return true;          /* 203.0.113.0/24 TEST-NET-3 */
    if (a >= 224) return true;                                /* 224.0.0.0/4 multicast + 240/4 reserved */
    return false;
}

static bool has_suffix_ci(const char *s, const char *suffix)
{
    size_t slen = strlen(s);
    size_t suflen = strlen(suffix);
    if (slen < suflen) return false;
    return strcasecmp(s + slen - suflen, suffix) == 0;
}

static bool parse_strict_ipv4(const char *host, uint32_t *out_ip_host)
{
    unsigned int parts[4] = {0};
    int idx = 0;
    const char *p = host;
    while (*p != '\0') {
        if (idx >= 4 || !isdigit((unsigned char)*p)) return false;
        /* Reject leading zero octets (octal evasion) */
        if (*p == '0' && isdigit((unsigned char)p[1])) return false;
        unsigned int val = 0;
        int digits = 0;
        while (isdigit((unsigned char)*p)) {
            val = val * 10U + (unsigned int)(*p - '0');
            if (val > 255U) return false;
            p++;
            digits++;
        }
        if (digits == 0) return false;
        parts[idx++] = val;
        if (*p == '.') {
            p++;
            if (*p == '\0') return false;
        } else if (*p != '\0') {
            return false;
        }
    }
    if (idx != 4) return false;
    *out_ip_host = (parts[0] << 24) | (parts[1] << 16) | (parts[2] << 8) | parts[3];
    return true;
}

static bool extract_url_host(const char *url, char *out_host, size_t out_len, int *out_port)
{
    if (!url || strncasecmp(url, "https://", 8) != 0) return false;
    const char *auth = url + 8;
    const char *auth_end = auth;
    while (*auth_end != '\0' && *auth_end != '/' && *auth_end != '?' && *auth_end != '#') {
        auth_end++;
    }
    size_t auth_len = (size_t)(auth_end - auth);
    if (auth_len == 0 || auth_len >= out_len) return false;

    const char *colon = memchr(auth, ':', auth_len);
    size_t host_len = colon ? (size_t)(colon - auth) : auth_len;
    if (host_len == 0 || host_len >= out_len) return false;

    memcpy(out_host, auth, host_len);
    out_host[host_len] = '\0';

    if (out_port) *out_port = 443;
    if (colon) {
        const char *port_str = colon + 1;
        size_t port_len = (size_t)(auth_end - port_str);
        if (port_len == 0 || port_len > 5) return false;
        int port_val = 0;
        for (size_t i = 0; i < port_len; i++) {
            if (!isdigit((unsigned char)port_str[i])) return false;
            port_val = port_val * 10 + (port_str[i] - '0');
        }
        if (port_val != 443 && port_val != 8443) return false;
        if (out_port) *out_port = port_val;
    }
    return true;
}

vesta_cast_url_err_t vesta_cast_validate_public_https_url(const char *url)
{
    if (!url || url[0] == '\0') {
        return VESTA_CAST_URL_INVALID_FORMAT;
    }
    size_t len = strlen(url);
    if (len >= VESTA_CAST_MAX_URL_LEN) {
        return VESTA_CAST_URL_INVALID_FORMAT;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)url[i];
        if (c <= 0x20 || c >= 0x7F || c == '"' || c == '\'' || c == '<' || c == '>' ||
            c == '\\' || c == '`') {
            return VESTA_CAST_URL_INVALID_FORMAT;
        }
    }
    if (strncasecmp(url, "https://", 8) != 0) {
        return VESTA_CAST_URL_INSECURE_SCHEME;
    }

    const char *auth = url + 8;
    const char *auth_end = auth;
    while (*auth_end != '\0' && *auth_end != '/' && *auth_end != '?' && *auth_end != '#') {
        if (*auth_end == '@') {
            return VESTA_CAST_URL_EMBEDDED_CREDENTIALS;
        }
        auth_end++;
    }
    if (auth == auth_end || *auth == '[') {
        return (*auth == '[') ? VESTA_CAST_URL_PRIVATE_OR_LOCAL_HOST
                              : VESTA_CAST_URL_INVALID_FORMAT;
    }

    char host[128] = {0};
    int port = 443;
    if (!extract_url_host(url, host, sizeof(host), &port)) {
        return VESTA_CAST_URL_INVALID_FORMAT;
    }

    /* Reject single-label hostnames (localhost, router, nas) and local/private TLDs */
    if (strchr(host, '.') == NULL ||
        strcasecmp(host, "localhost") == 0 ||
        has_suffix_ci(host, ".localhost") ||
        has_suffix_ci(host, ".local") ||
        has_suffix_ci(host, ".lan") ||
        has_suffix_ci(host, ".home") ||
        has_suffix_ci(host, ".home.arpa") ||
        has_suffix_ci(host, ".arpa") ||
        has_suffix_ci(host, ".internal") ||
        has_suffix_ci(host, ".localdomain") ||
        has_suffix_ci(host, ".corp")) {
        return VESTA_CAST_URL_PRIVATE_OR_LOCAL_HOST;
    }

    /* Reject numeric-only/hex IP evasion and check IPv4 literals against private ranges */
    bool all_digits_or_dots = true;
    for (const char *p = host; *p != '\0'; p++) {
        if (!isdigit((unsigned char)*p) && *p != '.') {
            all_digits_or_dots = false;
            break;
        }
    }
    if (all_digits_or_dots) {
        uint32_t ip_h = 0;
        if (!parse_strict_ipv4(host, &ip_h)) {
            return VESTA_CAST_URL_PRIVATE_OR_LOCAL_HOST;
        }
        if (is_private_or_reserved_ipv4(ip_h)) {
            return VESTA_CAST_URL_PRIVATE_OR_LOCAL_HOST;
        }
    }

    return VESTA_CAST_URL_OK;
}

static bool verify_url_dns_is_public(const char *url)
{
    char host[128] = {0};
    if (!extract_url_host(url, host, sizeof(host), NULL)) {
        return false;
    }
    struct addrinfo hints = {0};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) {
        return false;
    }
    bool all_public = true;
    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        if (ai->ai_family == AF_INET && ai->ai_addr) {
            const struct sockaddr_in *sin = (const struct sockaddr_in *)ai->ai_addr;
            uint32_t ip_h = ntohl(sin->sin_addr.s_addr);
            if (is_private_or_reserved_ipv4(ip_h)) {
                all_public = false;
                break;
            }
        }
    }
    freeaddrinfo(res);
    return all_public;
}

void vesta_cast_init_default_item(vesta_cast_media_t media, vesta_cast_resolved_item_t *out_item)
{
    if (!out_item) return;
    memset(out_item, 0, sizeof(*out_item));
    const vesta_cast_media_spec_t *spec = get_media_spec(media);
    out_item->has_item_id = false;
    out_item->source_kind = VESTA_CAST_SOURCE_CATALOG;
    out_item->catalog_media = spec->media;
    out_item->media_type = spec->media_type;
    out_item->stream_type = VESTA_CAST_STREAM_BUFFERED;
    strlcpy(out_item->mime_type, spec->content_type, sizeof(out_item->mime_type));
    strlcpy(out_item->title, spec->title, sizeof(out_item->title));
}

void vesta_cast_sanitize_title(const char *raw, const char *fallback, char *out, size_t out_len)
{
    if (!out || out_len == 0) return;
    if (!raw || raw[0] == '\0' || strstr(raw, "://") != NULL) {
        strlcpy(out, fallback ? fallback : "Vesta Media", out_len);
        return;
    }
    size_t di = 0;
    for (size_t si = 0; raw[si] != '\0' && di + 1 < out_len; si++) {
        unsigned char c = (unsigned char)raw[si];
        if (c >= 0x20 && c <= 0x7E && c != '"' && c != '\\' && c != '<' && c != '>') {
            out[di++] = (char)c;
        }
    }
    out[di] = '\0';
    while (di > 0 && isspace((unsigned char)out[di - 1])) {
        out[--di] = '\0';
    }
    if (di == 0) {
        strlcpy(out, fallback ? fallback : "Vesta Media", out_len);
    }
}

bool vesta_cast_parse_media(const char *str, vesta_cast_media_t *out_media)
{
    if (!str || !out_media) {
        return false;
    }
    if (strcasecmp(str, "demo-video") == 0 ||
        strcasecmp(str, "demo") == 0 ||
        strcasecmp(str, "video") == 0 ||
        strcasecmp(str, "bunny") == 0 ||
        strcasecmp(str, "big-buck-bunny") == 0 ||
        strcasecmp(str, "teste") == 0) {
        *out_media = VESTA_CAST_MEDIA_DEMO_VIDEO;
        return true;
    }
    if (strcasecmp(str, "demo-short") == 0 ||
        strcasecmp(str, "short") == 0 ||
        strcasecmp(str, "curto") == 0) {
        *out_media = VESTA_CAST_MEDIA_DEMO_SHORT;
        return true;
    }
    if (strcasecmp(str, "demo-audio") == 0 ||
        strcasecmp(str, "audio") == 0 ||
        strcasecmp(str, "musica") == 0 ||
        strcasecmp(str, "som") == 0) {
        *out_media = VESTA_CAST_MEDIA_DEMO_AUDIO;
        return true;
    }
    return false;
}

/* ---- Bounded TLS Transport over BSD Socket (LAN Chromecast port 8009) ---- */

typedef struct {
    int sock;
    int64_t deadline_us;
} cast_io_ctx_t;

static int64_t rem_ms(int64_t deadline_us)
{
    int64_t d = deadline_us - esp_timer_get_time();
    return (d > 0) ? (d / 1000LL) : 0;
}

static int cast_rng_cb(void *ctx, unsigned char *buf, size_t len)
{
    (void)ctx;
    esp_fill_random(buf, len);
    return 0;
}

static int cast_bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    cast_io_ctx_t *io = (cast_io_ctx_t *)ctx;
    int64_t r = rem_ms(io->deadline_us);
    if (r <= 0) {
        return MBEDTLS_ERR_SSL_TIMEOUT;
    }
    int step = (r < CAST_IO_STEP_TIMEOUT_MS) ? (int)r : CAST_IO_STEP_TIMEOUT_MS;
    fd_set wfds;
    FD_ZERO(&wfds);
    FD_SET(io->sock, &wfds);
    struct timeval tv = { .tv_sec = step / 1000, .tv_usec = (step % 1000) * 1000 };
    int ready = select(io->sock + 1, NULL, &wfds, NULL, &tv);
    if (ready == 0) {
        return (rem_ms(io->deadline_us) > 0) ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_SSL_TIMEOUT;
    }
    if (ready < 0) return -1;
    ssize_t n = send(io->sock, buf, len, 0);
    return (n > 0) ? (int)n : -1;
}

static int cast_bio_recv(void *ctx, unsigned char *buf, size_t len)
{
    cast_io_ctx_t *io = (cast_io_ctx_t *)ctx;
    int64_t r = rem_ms(io->deadline_us);
    if (r <= 0) {
        return MBEDTLS_ERR_SSL_TIMEOUT;
    }
    int step = (r < CAST_IO_STEP_TIMEOUT_MS) ? (int)r : CAST_IO_STEP_TIMEOUT_MS;
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(io->sock, &rfds);
    struct timeval tv = { .tv_sec = step / 1000, .tv_usec = (step % 1000) * 1000 };
    int ready = select(io->sock + 1, &rfds, NULL, NULL, &tv);
    if (ready == 0) {
        return (rem_ms(io->deadline_us) > 0) ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_SSL_TIMEOUT;
    }
    if (ready < 0) return -1;
    ssize_t n = recv(io->sock, buf, len, 0);
    if (n == 0) return MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY;
    return (n > 0) ? (int)n : -1;
}

static int tcp_connect_cast(uint32_t ipv4_net, int64_t deadline_us)
{
    int64_t r = rem_ms(deadline_us);
    if (r <= 50) return -1;
    int timeout_ms = (r < CAST_CONNECT_TIMEOUT_MS) ? (int)r : CAST_CONNECT_TIMEOUT_MS;

    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock < 0) return -1;

    int flags = fcntl(sock, F_GETFL, 0);
    fcntl(sock, F_SETFL, flags | O_NONBLOCK);

    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(CAST_PORT);
    dst.sin_addr.s_addr = ipv4_net;

    int rc = connect(sock, (struct sockaddr *)&dst, sizeof(dst));
    if (rc < 0 && errno != EINPROGRESS) {
        close(sock);
        return -1;
    }
    if (rc != 0) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(sock, &wfds);
        struct timeval tv = { .tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000 };
        if (select(sock + 1, NULL, &wfds, NULL, &tv) <= 0) {
            close(sock);
            return -1;
        }
        int so_err = 0;
        socklen_t len = sizeof(so_err);
        if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_err, &len) != 0 || so_err != 0) {
            close(sock);
            return -1;
        }
    }
    fcntl(sock, F_SETFL, flags);
    return sock;
}

static bool tls_write_exact(mbedtls_ssl_context *ssl, const uint8_t *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        int rc = mbedtls_ssl_write(ssl, buf + sent, len - sent);
        if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
            continue;
        }
        if (rc <= 0) {
            return false;
        }
        sent += (size_t)rc;
    }
    return true;
}

static bool tls_read_exact(mbedtls_ssl_context *ssl, uint8_t *buf, size_t len)
{
    size_t got = 0;
    while (got < len) {
        int rc = mbedtls_ssl_read(ssl, buf + got, len - got);
        if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
            continue;
        }
        if (rc <= 0) {
            return false;
        }
        got += (size_t)rc;
    }
    return true;
}

/* ---- Minimal Protobuf Encoder/Decoder for CastMessage (Cast v2) ---- */

static size_t pb_write_varint(uint8_t *out, size_t cap, uint64_t val)
{
    size_t n = 0;
    do {
        if (n >= cap) return 0;
        uint8_t b = (uint8_t)(val & 0x7FU);
        val >>= 7;
        if (val != 0) b |= 0x80U;
        out[n++] = b;
    } while (val != 0);
    return n;
}

static size_t pb_write_string_field(uint8_t *out, size_t cap, uint32_t field_num, const char *s)
{
    size_t slen = strlen(s);
    uint8_t hdr[16];
    size_t hlen = 0;
    hlen += pb_write_varint(hdr + hlen, sizeof(hdr) - hlen, ((uint64_t)field_num << 3) | 2U);
    hlen += pb_write_varint(hdr + hlen, sizeof(hdr) - hlen, (uint64_t)slen);
    if (hlen + slen > cap) return 0;
    memcpy(out, hdr, hlen);
    memcpy(out + hlen, s, slen);
    return hlen + slen;
}

static bool pb_read_varint(const uint8_t *buf, size_t len, size_t *pos, uint64_t *out_val)
{
    uint64_t val = 0;
    int shift = 0;
    while (*pos < len && shift < 64) {
        uint8_t b = buf[(*pos)++];
        val |= (uint64_t)(b & 0x7FU) << shift;
        if ((b & 0x80U) == 0) {
            *out_val = val;
            return true;
        }
        shift += 7;
    }
    return false;
}

static bool cast_send_json(mbedtls_ssl_context *ssl,
                           const char *dest_id,
                           const char *ns,
                           const char *json_payload)
{
    uint8_t *frame = malloc(4 + CAST_MAX_FRAME_BYTES);
    if (!frame) return false;

    size_t pos = 4;
    size_t cap = CAST_MAX_FRAME_BYTES;

    /* Field 1: protocol_version = 0 (CASTV2_1_0) */
    size_t n = pb_write_varint(frame + pos, cap - (pos - 4), (1U << 3) | 0U);
    pos += n;
    n = pb_write_varint(frame + pos, cap - (pos - 4), 0U);
    pos += n;

    /* Field 2: source_id */
    n = pb_write_string_field(frame + pos, cap - (pos - 4), 2, "sender-0");
    if (n == 0) { free(frame); return false; }
    pos += n;

    /* Field 3: destination_id */
    n = pb_write_string_field(frame + pos, cap - (pos - 4), 3, dest_id);
    if (n == 0) { free(frame); return false; }
    pos += n;

    /* Field 4: namespace */
    n = pb_write_string_field(frame + pos, cap - (pos - 4), 4, ns);
    if (n == 0) { free(frame); return false; }
    pos += n;

    /* Field 5: payload_type = 0 (STRING) */
    n = pb_write_varint(frame + pos, cap - (pos - 4), (5U << 3) | 0U);
    pos += n;
    n = pb_write_varint(frame + pos, cap - (pos - 4), 0U);
    pos += n;

    /* Field 6: payload_utf8 */
    n = pb_write_string_field(frame + pos, cap - (pos - 4), 6, json_payload);
    if (n == 0) { free(frame); return false; }
    pos += n;

    uint32_t body_len = (uint32_t)(pos - 4);
    frame[0] = (uint8_t)((body_len >> 24) & 0xFFU);
    frame[1] = (uint8_t)((body_len >> 16) & 0xFFU);
    frame[2] = (uint8_t)((body_len >> 8) & 0xFFU);
    frame[3] = (uint8_t)(body_len & 0xFFU);

    bool ok = tls_write_exact(ssl, frame, pos);
    free(frame);
    return ok;
}

typedef struct {
    char ns[64];
    char payload[CAST_MAX_FRAME_BYTES];
} cast_rx_msg_t;

static bool cast_recv_msg(mbedtls_ssl_context *ssl, cast_rx_msg_t *out_msg)
{
    memset(out_msg, 0, sizeof(*out_msg));
    uint8_t len_hdr[4];
    if (!tls_read_exact(ssl, len_hdr, 4)) {
        return false;
    }
    uint32_t frame_len = ((uint32_t)len_hdr[0] << 24) |
                         ((uint32_t)len_hdr[1] << 16) |
                         ((uint32_t)len_hdr[2] << 8) |
                         (uint32_t)len_hdr[3];
    if (frame_len == 0) {
        return false;
    }

    if (frame_len > CAST_MAX_FRAME_BYTES) {
        /* Drain oversized message safely */
        uint8_t drain[128];
        uint32_t left = frame_len;
        while (left > 0) {
            size_t chunk = (left > sizeof(drain)) ? sizeof(drain) : left;
            if (!tls_read_exact(ssl, drain, chunk)) return false;
            left -= (uint32_t)chunk;
        }
        return true;
    }

    uint8_t *buf = malloc(frame_len);
    if (!buf) return false;
    if (!tls_read_exact(ssl, buf, frame_len)) {
        free(buf);
        return false;
    }

    size_t pos = 0;
    while (pos < frame_len) {
        uint64_t tag = 0;
        if (!pb_read_varint(buf, frame_len, &pos, &tag)) break;
        uint32_t fnum = (uint32_t)(tag >> 3);
        uint32_t wtype = (uint32_t)(tag & 0x7U);

        if (wtype == 0) {
            uint64_t dummy = 0;
            if (!pb_read_varint(buf, frame_len, &pos, &dummy)) break;
        } else if (wtype == 2) {
            uint64_t slen = 0;
            if (!pb_read_varint(buf, frame_len, &pos, &slen) || pos + slen > frame_len) break;
            if (fnum == 4 && slen < sizeof(out_msg->ns)) {
                memcpy(out_msg->ns, buf + pos, (size_t)slen);
                out_msg->ns[slen] = '\0';
            } else if (fnum == 6 && slen < sizeof(out_msg->payload)) {
                memcpy(out_msg->payload, buf + pos, (size_t)slen);
                out_msg->payload[slen] = '\0';
            }
            pos += (size_t)slen;
        } else {
            break;
        }
    }

    free(buf);
    return true;
}

typedef struct {
    bool has_app;
    bool is_backdrop;
    char app_id[32];
    char session_id[64];
    char transport_id[64];
} receiver_app_info_t;

static bool parse_receiver_status(const char *json, receiver_app_info_t *out_info)
{
    memset(out_info, 0, sizeof(*out_info));
    cJSON *root = cJSON_Parse(json);
    if (!root) return false;

    const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    if (!cJSON_IsString(type) || strcmp(type->valuestring, "RECEIVER_STATUS") != 0) {
        cJSON_Delete(root);
        return false;
    }

    const cJSON *status = cJSON_GetObjectItemCaseSensitive(root, "status");
    const cJSON *apps = cJSON_GetObjectItemCaseSensitive(status, "applications");
    if (cJSON_IsArray(apps) && cJSON_GetArraySize(apps) > 0) {
        const cJSON *app0 = cJSON_GetArrayItem(apps, 0);
        const cJSON *j_aid = cJSON_GetObjectItemCaseSensitive(app0, "appId");
        const cJSON *j_sid = cJSON_GetObjectItemCaseSensitive(app0, "sessionId");
        const cJSON *j_tid = cJSON_GetObjectItemCaseSensitive(app0, "transportId");
        out_info->has_app = true;
        if (cJSON_IsString(j_aid)) {
            strlcpy(out_info->app_id, j_aid->valuestring, sizeof(out_info->app_id));
            if (strcmp(out_info->app_id, CAST_BACKDROP_APP_ID) == 0) {
                out_info->is_backdrop = true;
            }
        }
        if (cJSON_IsString(j_sid)) {
            strlcpy(out_info->session_id, j_sid->valuestring, sizeof(out_info->session_id));
        }
        if (cJSON_IsString(j_tid)) {
            strlcpy(out_info->transport_id, j_tid->valuestring, sizeof(out_info->transport_id));
        }
    }

    cJSON_Delete(root);
    return true;
}

static bool parse_media_player_state(const char *json, char *out_state, size_t out_len)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) return false;

    const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    if (!cJSON_IsString(type) || strcmp(type->valuestring, "MEDIA_STATUS") != 0) {
        cJSON_Delete(root);
        return false;
    }

    bool found = false;
    const cJSON *status = cJSON_GetObjectItemCaseSensitive(root, "status");
    if (cJSON_IsArray(status) && cJSON_GetArraySize(status) > 0) {
        const cJSON *st0 = cJSON_GetArrayItem(status, 0);
        const cJSON *ps = cJSON_GetObjectItemCaseSensitive(st0, "playerState");
        if (cJSON_IsString(ps)) {
            strlcpy(out_state, ps->valuestring, out_len);
            found = true;
        }
    }

    cJSON_Delete(root);
    return found;
}

static void handle_heartbeat_if_ping(mbedtls_ssl_context *ssl, const cast_rx_msg_t *msg)
{
    if (strcmp(msg->ns, NS_HEARTBEAT) == 0 && strstr(msg->payload, "\"PING\"") != NULL) {
        cast_send_json(ssl, "receiver-0", NS_HEARTBEAT, "{\"type\":\"PONG\"}");
    }
}

void vesta_cast_execute(uint32_t target_ipv4_net,
                        vesta_cast_action_t action,
                        const vesta_cast_resolved_item_t *item,
                        int64_t deadline_us,
                        vesta_cast_exec_report_t *out_report)
{
    if (!out_report) return;
    memset(out_report, 0, sizeof(*out_report));
    out_report->result = VESTA_CAST_RES_ERROR;
    strlcpy(out_report->initial_state, "unknown", sizeof(out_report->initial_state));
    strlcpy(out_report->final_state, "unknown", sizeof(out_report->final_state));

    if (target_ipv4_net == 0) {
        out_report->result = VESTA_CAST_RES_UNREACHABLE;
        return;
    }

    /* DNS rebinding guard for owner_library items: verify resolved IP is public before touching Chromecast */
    if (action == VESTA_CAST_ACTION_PLAY && item &&
        item->source_kind == VESTA_CAST_SOURCE_OWNER_LIBRARY) {
        if (vesta_cast_validate_public_https_url(item->media_url) != VESTA_CAST_URL_OK ||
            !verify_url_dns_is_public(item->media_url)) {
            ESP_LOGW(TAG, "Blocked owner_library media item: host failed public DNS/HTTPS safety check");
            out_report->result = VESTA_CAST_RES_PRIVATE_HOST_BLOCKED;
            return;
        }
    }

    int sock = tcp_connect_cast(target_ipv4_net, deadline_us);
    if (sock < 0) {
        ESP_LOGW(TAG, "Chromecast Cast v2 port unreachable");
        out_report->result = (rem_ms(deadline_us) <= 0) ? VESTA_CAST_RES_TIMEOUT
                                                        : VESTA_CAST_RES_UNREACHABLE;
        return;
    }

    mbedtls_ssl_context *ssl = calloc(1, sizeof(mbedtls_ssl_context));
    mbedtls_ssl_config *conf = calloc(1, sizeof(mbedtls_ssl_config));
    cast_rx_msg_t *rx = calloc(1, sizeof(cast_rx_msg_t));
    if (!ssl || !conf || !rx) {
        free(ssl);
        free(conf);
        free(rx);
        close(sock);
        return;
    }

    mbedtls_ssl_init(ssl);
    mbedtls_ssl_config_init(conf);

    cast_io_ctx_t io_ctx = { .sock = sock, .deadline_us = deadline_us };
    int tls_rc = mbedtls_ssl_config_defaults(conf, MBEDTLS_SSL_IS_CLIENT,
                                             MBEDTLS_SSL_TRANSPORT_STREAM,
                                             MBEDTLS_SSL_PRESET_DEFAULT);
    if (tls_rc != 0) {
        goto cleanup;
    }
    /* Local LAN Chromecast uses device-ephemeral self-signed cert on port 8009 */
    mbedtls_ssl_conf_authmode(conf, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_rng(conf, cast_rng_cb, NULL);

    if (mbedtls_ssl_setup(ssl, conf) != 0) {
        goto cleanup;
    }
    mbedtls_ssl_set_bio(ssl, &io_ctx, cast_bio_send, cast_bio_recv, NULL);

    while ((tls_rc = mbedtls_ssl_handshake(ssl)) != 0) {
        if (tls_rc != MBEDTLS_ERR_SSL_WANT_READ && tls_rc != MBEDTLS_ERR_SSL_WANT_WRITE) {
            ESP_LOGW(TAG, "Chromecast local TLS handshake failed (rc=-0x%x)", (unsigned)(-tls_rc));
            out_report->result = (rem_ms(deadline_us) <= 0) ? VESTA_CAST_RES_TIMEOUT
                                                            : VESTA_CAST_RES_ERROR;
            goto cleanup;
        }
    }

    /* 1. Connect virtual channel to receiver-0 */
    if (!cast_send_json(ssl, "receiver-0", NS_CONNECTION, "{\"type\":\"CONNECT\"}")) {
        goto cleanup;
    }

    /* 2. State-first: query RECEIVER_STATUS before acting */
    if (!cast_send_json(ssl, "receiver-0", NS_RECEIVER, "{\"type\":\"GET_STATUS\",\"requestId\":1}")) {
        goto cleanup;
    }

    receiver_app_info_t rinfo = {0};
    bool got_status = false;
    for (int i = 0; i < 8 && rem_ms(deadline_us) > 200; i++) {
        if (!cast_recv_msg(ssl, rx)) break;
        handle_heartbeat_if_ping(ssl, rx);
        if (strcmp(rx->ns, NS_RECEIVER) == 0 && parse_receiver_status(rx->payload, &rinfo)) {
            got_status = true;
            break;
        }
    }

    if (!got_status) {
        out_report->result = (rem_ms(deadline_us) <= 0) ? VESTA_CAST_RES_TIMEOUT
                                                        : VESTA_CAST_RES_UNVERIFIED;
        goto cleanup;
    }

    bool active_session = rinfo.has_app && !rinfo.is_backdrop && rinfo.session_id[0] != '\0';
    strlcpy(out_report->initial_state, active_session ? "playing_app" : "idle",
            sizeof(out_report->initial_state));
    ESP_LOGI(TAG, "Chromecast pre-check: initial_state=%s action=%s",
             out_report->initial_state, vesta_cast_action_to_str(action));

    /* 3A. STOP action */
    if (action == VESTA_CAST_ACTION_STOP) {
        if (!active_session) {
            strlcpy(out_report->final_state, "stopped", sizeof(out_report->final_state));
            out_report->state_confirmed = true;
            out_report->result = VESTA_CAST_RES_CONFIRMED;
            ESP_LOGI(TAG, "Chromecast already idle; stop confirmed");
            goto cleanup;
        }

        char stop_json[160];
        snprintf(stop_json, sizeof(stop_json),
                 "{\"type\":\"STOP\",\"sessionId\":\"%s\",\"requestId\":2}",
                 rinfo.session_id);
        if (!cast_send_json(ssl, "receiver-0", NS_RECEIVER, stop_json)) {
            goto cleanup;
        }

        bool stop_confirmed = false;
        for (int i = 0; i < 10 && rem_ms(deadline_us) > 200; i++) {
            if (!cast_recv_msg(ssl, rx)) break;
            handle_heartbeat_if_ping(ssl, rx);
            if (strcmp(rx->ns, NS_RECEIVER) == 0) {
                receiver_app_info_t after = {0};
                if (parse_receiver_status(rx->payload, &after)) {
                    if (!after.has_app || after.is_backdrop ||
                        strcmp(after.session_id, rinfo.session_id) != 0) {
                        stop_confirmed = true;
                        break;
                    }
                }
            }
        }

        if (stop_confirmed) {
            strlcpy(out_report->final_state, "stopped", sizeof(out_report->final_state));
            out_report->state_confirmed = true;
            out_report->result = VESTA_CAST_RES_CONFIRMED;
            ESP_LOGI(TAG, "Chromecast stop confirmed by receiver status");
        } else {
            strlcpy(out_report->final_state, "unknown", sizeof(out_report->final_state));
            out_report->result = (rem_ms(deadline_us) <= 0) ? VESTA_CAST_RES_TIMEOUT
                                                            : VESTA_CAST_RES_UNVERIFIED;
        }
        goto cleanup;
    }

    /* 3B. PLAY action from fixed flash catalog or validated public HTTPS owner_library item */
    vesta_cast_resolved_item_t fallback_item;
    if (!item) {
        vesta_cast_init_default_item(VESTA_CAST_MEDIA_DEMO_AUDIO, &fallback_item);
        item = &fallback_item;
    }
    const bool is_owner_lib = (item->source_kind == VESTA_CAST_SOURCE_OWNER_LIBRARY);
    const vesta_cast_media_spec_t *spec = get_media_spec(item->catalog_media);
    const char *content_url = is_owner_lib ? item->media_url : spec->content_url;
    const char *content_mime = (is_owner_lib && item->mime_type[0]) ? item->mime_type : spec->content_type;
    const char *log_media_id = is_owner_lib ? "owner_library" : spec->id;
    char transport_id[64] = {0};

    if (active_session && strcmp(rinfo.app_id, CAST_DEFAULT_RECEIVER_ID) == 0 &&
        rinfo.transport_id[0] != '\0') {
        strlcpy(transport_id, rinfo.transport_id, sizeof(transport_id));
    } else {
        static const char LAUNCH_JSON[] =
            "{\"type\":\"LAUNCH\",\"appId\":\"" CAST_DEFAULT_RECEIVER_ID "\",\"requestId\":2}";
        if (!cast_send_json(ssl, "receiver-0", NS_RECEIVER, LAUNCH_JSON)) {
            goto cleanup;
        }

        for (int i = 0; i < 12 && rem_ms(deadline_us) > 300; i++) {
            if (!cast_recv_msg(ssl, rx)) break;
            handle_heartbeat_if_ping(ssl, rx);
            if (strcmp(rx->ns, NS_RECEIVER) == 0) {
                receiver_app_info_t launched = {0};
                if (parse_receiver_status(rx->payload, &launched) &&
                    launched.has_app &&
                    strcmp(launched.app_id, CAST_DEFAULT_RECEIVER_ID) == 0 &&
                    launched.transport_id[0] != '\0') {
                    strlcpy(transport_id, launched.transport_id, sizeof(transport_id));
                    break;
                }
            }
        }
    }

    if (transport_id[0] == '\0') {
        ESP_LOGW(TAG, "Chromecast Default Media Receiver did not report transportId");
        out_report->result = (rem_ms(deadline_us) <= 0) ? VESTA_CAST_RES_TIMEOUT
                                                        : VESTA_CAST_RES_RECEIVER_FAILED;
        goto cleanup;
    }

    /* Connect to Default Media Receiver session and build LOAD via cJSON (zero string interpolation) */
    ESP_LOGI(TAG, "Chromecast Default Media Receiver ready; sending LOAD for media=%s", log_media_id);
    if (!cast_send_json(ssl, transport_id, NS_CONNECTION, "{\"type\":\"CONNECT\"}")) {
        goto cleanup;
    }

    cJSON *load_root = cJSON_CreateObject();
    cJSON *media_obj = load_root ? cJSON_AddObjectToObject(load_root, "media") : NULL;
    cJSON *meta_obj = media_obj ? cJSON_AddObjectToObject(media_obj, "metadata") : NULL;
    if (!load_root || !media_obj || !meta_obj) {
        cJSON_Delete(load_root);
        goto cleanup;
    }
    cJSON_AddStringToObject(load_root, "type", "LOAD");
    cJSON_AddNumberToObject(load_root, "requestId", 3);
    cJSON_AddBoolToObject(load_root, "autoplay", true);
    cJSON_AddStringToObject(media_obj, "contentId", content_url);
    cJSON_AddStringToObject(media_obj, "contentType", content_mime);
    cJSON_AddStringToObject(media_obj, "streamType",
                            (item->stream_type == VESTA_CAST_STREAM_LIVE) ? "LIVE" : "BUFFERED");
    cJSON_AddNumberToObject(meta_obj, "metadataType", 0);
    cJSON_AddStringToObject(meta_obj, "title", item->title[0] ? item->title : spec->title);

    char *load_json = cJSON_PrintUnformatted(load_root);
    cJSON_Delete(load_root);
    if (!load_json) {
        goto cleanup;
    }
    bool load_sent = cast_send_json(ssl, transport_id, NS_MEDIA, load_json);
    mbedtls_platform_zeroize(load_json, strlen(load_json));
    cJSON_free(load_json);
    if (!load_sent) {
        goto cleanup;
    }

    /* 4. Honesty contract: wait for MEDIA_STATUS confirming playerState == PLAYING */
    bool playing_confirmed = false;
    bool load_failed = false;
    char pstate[24] = {0};

    for (int i = 0; i < 16 && rem_ms(deadline_us) > 250; i++) {
        if (!cast_recv_msg(ssl, rx)) break;
        handle_heartbeat_if_ping(ssl, rx);
        if (strcmp(rx->ns, NS_MEDIA) == 0) {
            if (strstr(rx->payload, "\"LOAD_FAILED\"") != NULL ||
                strstr(rx->payload, "\"INVALID_REQUEST\"") != NULL) {
                load_failed = true;
                strlcpy(out_report->final_state, "load_failed", sizeof(out_report->final_state));
                break;
            }
            if (parse_media_player_state(rx->payload, pstate, sizeof(pstate))) {
                if (strcasecmp(pstate, "PLAYING") == 0) {
                    playing_confirmed = true;
                    strlcpy(out_report->final_state, "playing", sizeof(out_report->final_state));
                    break;
                } else if (strcasecmp(pstate, "BUFFERING") == 0) {
                    strlcpy(out_report->final_state, "buffering", sizeof(out_report->final_state));
                } else if (strcasecmp(pstate, "IDLE") == 0) {
                    strlcpy(out_report->final_state, "idle", sizeof(out_report->final_state));
                }
            }
        }
    }

    if (playing_confirmed) {
        out_report->state_confirmed = true;
        out_report->result = VESTA_CAST_RES_CONFIRMED;
        ESP_LOGI(TAG, "Chromecast playback confirmed (media=%s, state=playing)", log_media_id);
    } else if (load_failed) {
        out_report->result = VESTA_CAST_RES_LOAD_FAILED;
        ESP_LOGW(TAG, "Chromecast rejected LOAD (media=%s, state=load_failed)", log_media_id);
    } else if (rem_ms(deadline_us) <= 0) {
        out_report->result = VESTA_CAST_RES_TIMEOUT;
    } else {
        out_report->result = VESTA_CAST_RES_UNVERIFIED;
        ESP_LOGW(TAG, "Chromecast LOAD sent (media=%s), but PLAYING not confirmed (state=%s)",
                 log_media_id, out_report->final_state);
    }

cleanup:
    mbedtls_ssl_close_notify(ssl);
    mbedtls_ssl_free(ssl);
    mbedtls_ssl_config_free(conf);
    free(ssl);
    free(conf);
    free(rx);
    close(sock);
}
