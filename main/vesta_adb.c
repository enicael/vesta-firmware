#include "vesta_adb.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "nvs.h"
#include "mbedtls/base64.h"
#include "mbedtls/bignum.h"
#include "mbedtls/md.h"
#include "mbedtls/pk.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/rsa.h"

static const char *TAG = "vesta_adb";

#define ADB_PORT                 5555
#define ADB_VERSION              0x01000000U
#define ADB_MAXDATA              4096U

#define ADB_CMD_CNXN             0x4e584e43U /* "CNXN" */
#define ADB_CMD_AUTH             0x48545541U /* "AUTH" */
#define ADB_CMD_OPEN             0x4e45504fU /* "OPEN" */
#define ADB_CMD_OKAY             0x59414b4fU /* "OKAY" */
#define ADB_CMD_CLSE             0x45534c43U /* "CLSE" */
#define ADB_CMD_WRTE             0x45545257U /* "WRTE" */

#define ADB_AUTH_TOKEN           1U
#define ADB_AUTH_SIGNATURE       2U
#define ADB_AUTH_RSAPUBLICKEY    3U

#define ADB_RSA_KEY_BITS         2048
#define ADB_RSA_EXPONENT         65537
#define ADB_RSA_NUM_WORDS        64 /* 2048 / 32 */
#define ADB_NVS_PART             "storage"
#define ADB_NVS_NS               "vesta_adb"
#define ADB_NVS_KEY_DER          "rsa2048_der"

#define ADB_CONNECT_TIMEOUT_MS   1500
#define ADB_IO_STEP_TIMEOUT_MS   3500
#define ADB_MAX_RX_PAYLOAD       4096
#define ADB_DUMPSYS_MAX_BYTES    24576

typedef struct __attribute__((packed)) {
    uint32_t command;
    uint32_t arg0;
    uint32_t arg1;
    uint32_t data_length;
    uint32_t data_crc32;
    uint32_t magic;
} adb_header_t;

typedef struct __attribute__((packed)) {
    uint32_t len;
    uint32_t n0inv;
    uint32_t n[ADB_RSA_NUM_WORDS];
    uint32_t rr[ADB_RSA_NUM_WORDS];
    uint32_t exponent;
} adb_rsa_pubkey_t;

static SemaphoreHandle_t s_key_lock = NULL;
static bool s_key_ready = false;
static mbedtls_pk_context s_pk_ctx;
static char s_adb_pubkey_b64[768];

const char *vesta_firetv_action_to_str(vesta_firetv_action_t action)
{
    switch (action) {
        case VESTA_FIRETV_ACTION_WAKE:   return "wake";
        case VESTA_FIRETV_ACTION_UP:     return "up";
        case VESTA_FIRETV_ACTION_DOWN:   return "down";
        case VESTA_FIRETV_ACTION_LEFT:   return "left";
        case VESTA_FIRETV_ACTION_RIGHT:  return "right";
        case VESTA_FIRETV_ACTION_SELECT: return "select";
        case VESTA_FIRETV_ACTION_BACK:   return "back";
        case VESTA_FIRETV_ACTION_HOME:   return "home";
        default:                         return "unknown";
    }
}

bool vesta_firetv_parse_action(const char *str, vesta_firetv_action_t *out_action)
{
    if (!str || !out_action) {
        return false;
    }
    if (strcasecmp(str, "wake") == 0) {
        *out_action = VESTA_FIRETV_ACTION_WAKE;
        return true;
    }
    if (strcasecmp(str, "up") == 0) {
        *out_action = VESTA_FIRETV_ACTION_UP;
        return true;
    }
    if (strcasecmp(str, "down") == 0) {
        *out_action = VESTA_FIRETV_ACTION_DOWN;
        return true;
    }
    if (strcasecmp(str, "left") == 0) {
        *out_action = VESTA_FIRETV_ACTION_LEFT;
        return true;
    }
    if (strcasecmp(str, "right") == 0) {
        *out_action = VESTA_FIRETV_ACTION_RIGHT;
        return true;
    }
    if (strcasecmp(str, "select") == 0 || strcasecmp(str, "ok") == 0 ||
        strcasecmp(str, "confirm") == 0) {
        *out_action = VESTA_FIRETV_ACTION_SELECT;
        return true;
    }
    if (strcasecmp(str, "back") == 0) {
        *out_action = VESTA_FIRETV_ACTION_BACK;
        return true;
    }
    if (strcasecmp(str, "home") == 0) {
        *out_action = VESTA_FIRETV_ACTION_HOME;
        return true;
    }
    return false;
}

static int esp_rng_cb(void *ctx, unsigned char *buf, size_t len)
{
    (void)ctx;
    esp_fill_random(buf, len);
    return 0;
}

static uint32_t compute_n0inv(uint32_t n0)
{
    /* Modular inverse of odd n0 mod 2^32 via Newton-Raphson, then negated */
    uint32_t inv = 1;
    for (int i = 0; i < 5; i++) {
        inv *= (2U - n0 * inv);
    }
    return (uint32_t)(0U - inv);
}

static esp_err_t build_adb_pubkey_string(mbedtls_rsa_context *rsa)
{
    mbedtls_mpi N, E, r2, rr;
    mbedtls_mpi_init(&N);
    mbedtls_mpi_init(&E);
    mbedtls_mpi_init(&r2);
    mbedtls_mpi_init(&rr);

    esp_err_t ret = ESP_FAIL;
    adb_rsa_pubkey_t *pub = calloc(1, sizeof(adb_rsa_pubkey_t));
    if (!pub) {
        ret = ESP_ERR_NO_MEM;
        goto cleanup;
    }

    if (mbedtls_rsa_export(rsa, &N, NULL, NULL, NULL, &E) != 0) {
        goto cleanup;
    }

    pub->len = ADB_RSA_NUM_WORDS;
    pub->exponent = ADB_RSA_EXPONENT;

    if (mbedtls_mpi_write_binary_le(&N, (unsigned char *)pub->n, sizeof(pub->n)) != 0) {
        goto cleanup;
    }
    pub->n0inv = compute_n0inv(pub->n[0]);

    /* Compute rr = (2^2048)^2 mod N = 2^4096 mod N */
    if (mbedtls_mpi_lset(&r2, 1) != 0 ||
        mbedtls_mpi_shift_l(&r2, ADB_RSA_KEY_BITS * 2) != 0 ||
        mbedtls_mpi_mod_mpi(&rr, &r2, &N) != 0 ||
        mbedtls_mpi_write_binary_le(&rr, (unsigned char *)pub->rr, sizeof(pub->rr)) != 0) {
        goto cleanup;
    }

    size_t olen = 0;
    if (mbedtls_base64_encode((unsigned char *)s_adb_pubkey_b64,
                              sizeof(s_adb_pubkey_b64) - 24,
                              &olen,
                              (const unsigned char *)pub,
                              sizeof(*pub)) != 0) {
        goto cleanup;
    }
    snprintf(s_adb_pubkey_b64 + olen, sizeof(s_adb_pubkey_b64) - olen, " vesta@esp32");
    ret = ESP_OK;

cleanup:
    free(pub);
    mbedtls_mpi_free(&N);
    mbedtls_mpi_free(&E);
    mbedtls_mpi_free(&r2);
    mbedtls_mpi_free(&rr);
    return ret;
}

esp_err_t vesta_adb_ensure_key(void)
{
    if (!s_key_lock) {
        s_key_lock = xSemaphoreCreateMutex();
        if (!s_key_lock) {
            return ESP_ERR_NO_MEM;
        }
    }

    xSemaphoreTake(s_key_lock, portMAX_DELAY);
    if (s_key_ready) {
        xSemaphoreGive(s_key_lock);
        return ESP_OK;
    }

    mbedtls_pk_init(&s_pk_ctx);

    /* 1. Try loading persisted RSA-2048 DER key from NVS 'storage' partition */
    nvs_handle_t h;
    esp_err_t nvs_err = nvs_open_from_partition(ADB_NVS_PART, ADB_NVS_NS, NVS_READONLY, &h);
    if (nvs_err == ESP_OK) {
        size_t req_len = 0;
        if (nvs_get_blob(h, ADB_NVS_KEY_DER, NULL, &req_len) == ESP_OK &&
            req_len > 64 && req_len <= 2048) {
            uint8_t *der = malloc(req_len);
            if (der) {
                if (nvs_get_blob(h, ADB_NVS_KEY_DER, der, &req_len) == ESP_OK &&
                    mbedtls_pk_parse_key(&s_pk_ctx, der, req_len, NULL, 0,
                                         esp_rng_cb, NULL) == 0) {
                    if (build_adb_pubkey_string(mbedtls_pk_rsa(s_pk_ctx)) == ESP_OK) {
                        s_key_ready = true;
                        ESP_LOGI(TAG, "Loaded persisted ADB RSA-2048 key from storage");
                    }
                }
                mbedtls_platform_zeroize(der, req_len);
                free(der);
            }
        }
        nvs_close(h);
    }

    if (s_key_ready) {
        xSemaphoreGive(s_key_lock);
        return ESP_OK;
    }

    /* 2. Generate new RSA-2048 keypair once and persist to 'storage' */
    ESP_LOGI(TAG, "Generating new ADB RSA-2048 keypair (first boot / post-reset)...");
    mbedtls_pk_free(&s_pk_ctx);
    mbedtls_pk_init(&s_pk_ctx);

    if (mbedtls_pk_setup(&s_pk_ctx, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) != 0 ||
        mbedtls_rsa_gen_key(mbedtls_pk_rsa(s_pk_ctx), esp_rng_cb, NULL,
                            ADB_RSA_KEY_BITS, ADB_RSA_EXPONENT) != 0) {
        ESP_LOGE(TAG, "Failed to generate ADB RSA-2048 keypair");
        mbedtls_pk_free(&s_pk_ctx);
        xSemaphoreGive(s_key_lock);
        return ESP_FAIL;
    }

    if (build_adb_pubkey_string(mbedtls_pk_rsa(s_pk_ctx)) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to encode ADB RSA public key");
        mbedtls_pk_free(&s_pk_ctx);
        xSemaphoreGive(s_key_lock);
        return ESP_FAIL;
    }

    uint8_t *der_buf = calloc(1, 2048);
    if (der_buf) {
        int der_len = mbedtls_pk_write_key_der(&s_pk_ctx, der_buf, 2048);
        if (der_len > 0) {
            const uint8_t *der_start = der_buf + (2048 - der_len);
            if (nvs_open_from_partition(ADB_NVS_PART, ADB_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
                if (nvs_set_blob(h, ADB_NVS_KEY_DER, der_start, (size_t)der_len) == ESP_OK) {
                    nvs_commit(h);
                    ESP_LOGI(TAG, "Persisted ADB RSA-2048 keypair to storage partition");
                }
                nvs_close(h);
            }
        }
        mbedtls_platform_zeroize(der_buf, 2048);
        free(der_buf);
    }

    s_key_ready = true;
    xSemaphoreGive(s_key_lock);
    return ESP_OK;
}

static uint32_t adb_checksum(const uint8_t *data, uint32_t len)
{
    uint32_t sum = 0;
    for (uint32_t i = 0; i < len; i++) {
        sum += data[i];
    }
    return sum;
}

static int64_t rem_ms(int64_t deadline_us)
{
    int64_t diff = deadline_us - esp_timer_get_time();
    return (diff > 0) ? (diff / 1000LL) : 0;
}

static int tcp_connect_bounded(uint32_t ipv4_net, uint16_t port, int64_t deadline_us)
{
    int64_t r = rem_ms(deadline_us);
    if (r <= 50) {
        return -1;
    }
    int timeout_ms = (r < ADB_CONNECT_TIMEOUT_MS) ? (int)r : ADB_CONNECT_TIMEOUT_MS;

    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock < 0) {
        return -1;
    }

    int flags = fcntl(sock, F_GETFL, 0);
    fcntl(sock, F_SETFL, flags | O_NONBLOCK);

    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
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
        struct timeval tv = {
            .tv_sec = timeout_ms / 1000,
            .tv_usec = (timeout_ms % 1000) * 1000,
        };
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

    /* Switch back to blocking mode; all reads/writes are gated by select() */
    fcntl(sock, F_SETFL, flags);
    return sock;
}

static bool sock_write_all(int sock, const void *buf, size_t len, int64_t deadline_us)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        int64_t r = rem_ms(deadline_us);
        if (r <= 0) {
            return false;
        }
        int step = (r < ADB_IO_STEP_TIMEOUT_MS) ? (int)r : ADB_IO_STEP_TIMEOUT_MS;
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(sock, &wfds);
        struct timeval tv = { .tv_sec = step / 1000, .tv_usec = (step % 1000) * 1000 };
        if (select(sock + 1, NULL, &wfds, NULL, &tv) <= 0) {
            return false;
        }
        ssize_t n = send(sock, p + sent, len - sent, 0);
        if (n <= 0) {
            return false;
        }
        sent += (size_t)n;
    }
    return true;
}

static bool sock_read_exact(int sock, void *buf, size_t len, int64_t deadline_us)
{
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        int64_t r = rem_ms(deadline_us);
        if (r <= 0) {
            return false;
        }
        int step = (r < ADB_IO_STEP_TIMEOUT_MS) ? (int)r : ADB_IO_STEP_TIMEOUT_MS;
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        struct timeval tv = { .tv_sec = step / 1000, .tv_usec = (step % 1000) * 1000 };
        if (select(sock + 1, &rfds, NULL, NULL, &tv) <= 0) {
            return false;
        }
        ssize_t n = recv(sock, p + got, len - got, 0);
        if (n <= 0) {
            return false;
        }
        got += (size_t)n;
    }
    return true;
}

static bool adb_send_packet(int sock, uint32_t cmd, uint32_t arg0, uint32_t arg1,
                            const void *data, uint32_t data_len, int64_t deadline_us)
{
    adb_header_t hdr = {
        .command = cmd,
        .arg0 = arg0,
        .arg1 = arg1,
        .data_length = data_len,
        .data_crc32 = (data && data_len > 0) ? adb_checksum((const uint8_t *)data, data_len) : 0,
        .magic = cmd ^ 0xffffffffU,
    };
    if (!sock_write_all(sock, &hdr, sizeof(hdr), deadline_us)) {
        return false;
    }
    if (data && data_len > 0) {
        if (!sock_write_all(sock, data, data_len, deadline_us)) {
            return false;
        }
    }
    return true;
}

static bool adb_recv_packet(int sock, adb_header_t *hdr, uint8_t *buf, size_t buf_cap,
                            int64_t deadline_us)
{
    if (!sock_read_exact(sock, hdr, sizeof(*hdr), deadline_us)) {
        return false;
    }
    if ((hdr->command ^ 0xffffffffU) != hdr->magic) {
        return false;
    }
    if (hdr->data_length == 0) {
        return true;
    }
    if (hdr->data_length <= buf_cap) {
        return sock_read_exact(sock, buf, hdr->data_length, deadline_us);
    }
    /* Oversized payload: drain safely in chunks */
    uint32_t left = hdr->data_length;
    uint8_t drain[128];
    while (left > 0) {
        size_t chunk = (left > sizeof(drain)) ? sizeof(drain) : left;
        if (!sock_read_exact(sock, drain, chunk, deadline_us)) {
            return false;
        }
        left -= (uint32_t)chunk;
    }
    return true;
}

static vesta_adb_result_t adb_handshake(int sock, int64_t deadline_us)
{
    static const char BANNER[] = "host::vesta";
    if (!adb_send_packet(sock, ADB_CMD_CNXN, ADB_VERSION, ADB_MAXDATA,
                         BANNER, (uint32_t)(strlen(BANNER) + 1), deadline_us)) {
        return VESTA_ADB_RES_ERROR;
    }

    uint8_t *rx = calloc(1, ADB_MAX_RX_PAYLOAD + 1);
    if (!rx) {
        return VESTA_ADB_RES_ERROR;
    }

    bool sent_sig = false;
    bool sent_pubkey = false;
    vesta_adb_result_t res = VESTA_ADB_RES_ERROR;

    for (int iter = 0; iter < 6; iter++) {
        adb_header_t hdr = {0};
        if (!adb_recv_packet(sock, &hdr, rx, ADB_MAX_RX_PAYLOAD, deadline_us)) {
            res = sent_pubkey ? VESTA_ADB_RES_AUTH_REQUIRED
                              : (rem_ms(deadline_us) <= 0 ? VESTA_ADB_RES_TIMEOUT : VESTA_ADB_RES_ERROR);
            break;
        }

        if (hdr.command == ADB_CMD_CNXN) {
            res = VESTA_ADB_RES_CONFIRMED;
            break;
        }

        if (hdr.command == ADB_CMD_AUTH && hdr.arg0 == ADB_AUTH_TOKEN) {
            if (!sent_sig && hdr.data_length == 20) {
                uint8_t sig[256] = {0};
                xSemaphoreTake(s_key_lock, portMAX_DELAY);
                int sign_rc = mbedtls_rsa_pkcs1_sign(mbedtls_pk_rsa(s_pk_ctx),
                                                     esp_rng_cb, NULL,
                                                     MBEDTLS_MD_SHA1,
                                                     20, rx, sig);
                xSemaphoreGive(s_key_lock);

                if (sign_rc != 0) {
                    ESP_LOGE(TAG, "ADB RSA signature failed (rc=-0x%x)", (unsigned)(-sign_rc));
                    res = VESTA_ADB_RES_ERROR;
                    break;
                }
                sent_sig = true;
                if (!adb_send_packet(sock, ADB_CMD_AUTH, ADB_AUTH_SIGNATURE, 0,
                                     sig, sizeof(sig), deadline_us)) {
                    res = VESTA_ADB_RES_ERROR;
                    break;
                }
            } else if (!sent_pubkey) {
                sent_pubkey = true;
                ESP_LOGW(TAG, "ADB signature not yet authorized on TV; sending public key for owner approval");
                if (!adb_send_packet(sock, ADB_CMD_AUTH, ADB_AUTH_RSAPUBLICKEY, 0,
                                     s_adb_pubkey_b64, (uint32_t)(strlen(s_adb_pubkey_b64) + 1),
                                     deadline_us)) {
                    res = VESTA_ADB_RES_ERROR;
                    break;
                }
                /* Wait briefly in case user approves promptly, else return AUTH_REQUIRED */
                int64_t wait_end = esp_timer_get_time() + 1800LL * 1000LL;
                if (wait_end > deadline_us) {
                    wait_end = deadline_us;
                }
                adb_header_t ahdr = {0};
                if (adb_recv_packet(sock, &ahdr, rx, ADB_MAX_RX_PAYLOAD, wait_end) &&
                    ahdr.command == ADB_CMD_CNXN) {
                    res = VESTA_ADB_RES_CONFIRMED;
                } else {
                    res = VESTA_ADB_RES_AUTH_REQUIRED;
                }
                break;
            } else {
                res = VESTA_ADB_RES_AUTH_REQUIRED;
                break;
            }
        }
    }

    free(rx);
    return res;
}

/* Executes a fixed allowlisted shell command (passed from .rodata) over an authenticated ADB socket */
static bool adb_run_fixed_shell(int sock, uint32_t local_id, const char *fixed_shell_dest,
                                int64_t deadline_us,
                                bool inspect_power_state,
                                char *out_power_state, size_t out_power_len,
                                bool *out_awake)
{
    if (!adb_send_packet(sock, ADB_CMD_OPEN, local_id, 0,
                         fixed_shell_dest, (uint32_t)(strlen(fixed_shell_dest) + 1),
                         deadline_us)) {
        return false;
    }

    uint8_t *rx = calloc(1, ADB_MAX_RX_PAYLOAD + 64);
    if (!rx) {
        return false;
    }

    uint32_t remote_id = 0;
    bool opened = false;
    bool closed_clean = false;
    bool found_wakefulness = false;
    size_t total_read = 0;
    char overlap[33] = {0};

    for (int iter = 0; iter < 64; iter++) {
        adb_header_t hdr = {0};
        if (!adb_recv_packet(sock, &hdr, rx + 32, ADB_MAX_RX_PAYLOAD, deadline_us)) {
            break;
        }

        if (hdr.command == ADB_CMD_OKAY && hdr.arg1 == local_id) {
            remote_id = hdr.arg0;
            opened = true;
        } else if (hdr.command == ADB_CMD_WRTE && hdr.arg1 == local_id) {
            remote_id = hdr.arg0;
            uint32_t n = (hdr.data_length <= ADB_MAX_RX_PAYLOAD) ? hdr.data_length : ADB_MAX_RX_PAYLOAD;
            rx[32 + n] = '\0';
            total_read += n;

            adb_send_packet(sock, ADB_CMD_OKAY, local_id, remote_id, NULL, 0, deadline_us);

            if (inspect_power_state && !found_wakefulness) {
                size_t ov_len = strlen(overlap);
                if (ov_len > 0) {
                    memcpy(rx + 32 - ov_len, overlap, ov_len);
                }
                const char *text = (const char *)(rx + 32 - ov_len);

                if (strstr(text, "mWakefulness=Awake") != NULL ||
                    strstr(text, "Display Power: state=ON") != NULL) {
                    if (out_awake) *out_awake = true;
                    if (out_power_state) strlcpy(out_power_state, "awake", out_power_len);
                    found_wakefulness = true;
                } else if (strstr(text, "mWakefulness=Dozing") != NULL) {
                    if (out_awake) *out_awake = false;
                    if (out_power_state) strlcpy(out_power_state, "dozing", out_power_len);
                    found_wakefulness = true;
                } else if (strstr(text, "mWakefulness=Asleep") != NULL ||
                           strstr(text, "Display Power: state=OFF") != NULL) {
                    if (out_awake) *out_awake = false;
                    if (out_power_state) strlcpy(out_power_state, "asleep", out_power_len);
                    found_wakefulness = true;
                }

                /* Preserve last 32 bytes for boundary-safe substring search across WRTE chunks */
                size_t total_chunk = ov_len + n;
                size_t keep = (total_chunk > 32) ? 32 : total_chunk;
                memcpy(overlap, text + total_chunk - keep, keep);
                overlap[keep] = '\0';

                if (found_wakefulness || total_read >= ADB_DUMPSYS_MAX_BYTES) {
                    adb_send_packet(sock, ADB_CMD_CLSE, local_id, remote_id, NULL, 0, deadline_us);
                    closed_clean = true;
                    break;
                }
            }
        } else if (hdr.command == ADB_CMD_CLSE && hdr.arg1 == local_id) {
            remote_id = hdr.arg0;
            adb_send_packet(sock, ADB_CMD_CLSE, local_id, remote_id, NULL, 0, deadline_us);
            closed_clean = true;
            break;
        }
    }

    free(rx);
    return inspect_power_state ? found_wakefulness : (opened && closed_clean);
}

void vesta_adb_execute_firetv_action(uint32_t target_ipv4_net,
                                     vesta_firetv_action_t action,
                                     int64_t deadline_us,
                                     vesta_adb_exec_report_t *out_report)
{
    if (!out_report) {
        return;
    }
    memset(out_report, 0, sizeof(*out_report));
    out_report->result = VESTA_ADB_RES_ERROR;
    strlcpy(out_report->power_state, "unknown", sizeof(out_report->power_state));

    if (target_ipv4_net == 0) {
        out_report->result = VESTA_ADB_RES_UNREACHABLE;
        return;
    }

    if (vesta_adb_ensure_key() != ESP_OK) {
        out_report->result = VESTA_ADB_RES_ERROR;
        return;
    }

    int sock = tcp_connect_bounded(target_ipv4_net, ADB_PORT, deadline_us);
    if (sock < 0) {
        ESP_LOGW(TAG, "Fire TV Stick ADB port unreachable (is ADB debugging enabled on TV?)");
        out_report->result = (rem_ms(deadline_us) <= 0) ? VESTA_ADB_RES_TIMEOUT
                                                        : VESTA_ADB_RES_UNREACHABLE;
        return;
    }

    vesta_adb_result_t hs = adb_handshake(sock, deadline_us);
    if (hs != VESTA_ADB_RES_CONFIRMED) {
        close(sock);
        out_report->result = hs;
        out_report->adb_authorized = false;
        return;
    }

    out_report->adb_authorized = true;

    /* Strict closed table of fixed ADB shell commands — zero user string interpolation */
    bool cmd_ok = false;
    uint32_t stream_id = 1;

    switch (action) {
        case VESTA_FIRETV_ACTION_WAKE: {
            /* KEYCODE_WAKEUP (224) wakes Fire OS; KEYCODE_HOME (3) triggers HDMI-CEC One Touch Play on TV */
            bool wake_ok = adb_run_fixed_shell(sock, stream_id++, "shell:input keyevent 224",
                                               deadline_us, false, NULL, 0, NULL);
            bool home_ok = false;
            if (rem_ms(deadline_us) > 500) {
                home_ok = adb_run_fixed_shell(sock, stream_id++, "shell:input keyevent 3",
                                              deadline_us, false, NULL, 0, NULL);
            }
            cmd_ok = wake_ok || home_ok;
            if (cmd_ok && rem_ms(deadline_us) > 600) {
                vTaskDelay(pdMS_TO_TICKS(450));
            }
            break;
        }

        case VESTA_FIRETV_ACTION_UP:
            cmd_ok = adb_run_fixed_shell(sock, stream_id++, "shell:input keyevent 19",
                                         deadline_us, false, NULL, 0, NULL);
            break;

        case VESTA_FIRETV_ACTION_DOWN:
            cmd_ok = adb_run_fixed_shell(sock, stream_id++, "shell:input keyevent 20",
                                         deadline_us, false, NULL, 0, NULL);
            break;

        case VESTA_FIRETV_ACTION_LEFT:
            cmd_ok = adb_run_fixed_shell(sock, stream_id++, "shell:input keyevent 21",
                                         deadline_us, false, NULL, 0, NULL);
            break;

        case VESTA_FIRETV_ACTION_RIGHT:
            cmd_ok = adb_run_fixed_shell(sock, stream_id++, "shell:input keyevent 22",
                                         deadline_us, false, NULL, 0, NULL);
            break;

        case VESTA_FIRETV_ACTION_SELECT:
            cmd_ok = adb_run_fixed_shell(sock, stream_id++, "shell:input keyevent 23",
                                         deadline_us, false, NULL, 0, NULL);
            break;

        case VESTA_FIRETV_ACTION_BACK:
            cmd_ok = adb_run_fixed_shell(sock, stream_id++, "shell:input keyevent 4",
                                         deadline_us, false, NULL, 0, NULL);
            break;

        case VESTA_FIRETV_ACTION_HOME:
            cmd_ok = adb_run_fixed_shell(sock, stream_id++, "shell:input keyevent 3",
                                         deadline_us, false, NULL, 0, NULL);
            break;

        default:
            close(sock);
            out_report->result = VESTA_ADB_RES_ERROR;
            return;
    }

    if (!cmd_ok) {
        ESP_LOGW(TAG, "Fire TV Stick action '%s' stream did not close cleanly (rem_ms=%lld)",
                 vesta_firetv_action_to_str(action), (long long)rem_ms(deadline_us));
        close(sock);
        out_report->result = (rem_ms(deadline_us) <= 0) ? VESTA_ADB_RES_TIMEOUT
                                                        : VESTA_ADB_RES_UNVERIFIED;
        return;
    }

    /* Honesty contract: verify real power/wake state directly from Fire TV Stick */
    bool awake = false;
    bool state_read = adb_run_fixed_shell(sock, stream_id++, "shell:dumpsys power",
                                          deadline_us, true,
                                          out_report->power_state,
                                          sizeof(out_report->power_state),
                                          &awake);
    close(sock);

    if (state_read && awake) {
        out_report->state_confirmed = true;
        out_report->result = VESTA_ADB_RES_CONFIRMED;
        ESP_LOGI(TAG, "Fire TV Stick action '%s' confirmed (power_state=%s)",
                 vesta_firetv_action_to_str(action), out_report->power_state);
    } else if (rem_ms(deadline_us) <= 0) {
        out_report->state_confirmed = false;
        out_report->result = VESTA_ADB_RES_TIMEOUT;
    } else {
        out_report->state_confirmed = false;
        out_report->result = VESTA_ADB_RES_UNVERIFIED;
        ESP_LOGW(TAG, "Fire TV Stick action '%s' sent, but state unverified (power_state=%s)",
                 vesta_firetv_action_to_str(action), out_report->power_state);
    }
}
