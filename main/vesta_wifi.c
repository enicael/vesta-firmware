#include "vesta_wifi.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "mbedtls/platform_util.h"
#include "vesta_led.h"

static const char *TAG = "vesta_wifi";

/* A01: Generous HTTP server stack (8 KB) + heap-allocated vesta_config_t */
#define VESTA_HTTPD_STACK_SIZE          8192
#define VESTA_SETUP_MAX_WIFI_ATTEMPTS   2
#define VESTA_WIFI_SCAN_MAX_RAW         32
#define VESTA_WIFI_SCAN_MAX_RESULTS     20

static vesta_wifi_event_cb_t s_wifi_cb = NULL;
static vesta_prov_apply_cb_t s_prov_apply_cb = NULL;
static bool s_connected = false;
static bool s_setup_active = false;
static bool s_reconfiguring_sta = false;
static uint32_t s_retry_count = 0;
static esp_timer_handle_t s_reconnect_timer = NULL;
static httpd_handle_t s_setup_httpd = NULL;
static SemaphoreHandle_t s_prov_lock = NULL;
static SemaphoreHandle_t s_scan_lock = NULL;

static vesta_prov_state_t s_prov_state = VESTA_PROV_IDLE;
static char s_prov_detail[160] = "Aguardando configuracao.";
/* Non-sensitive fields only, used to prefill form on retry without passwords */
static char s_last_ssid[VESTA_MAX_SSID_LEN] = {0};
static char s_last_uri[VESTA_MAX_URI_LEN] = {0};
static char s_last_user[VESTA_MAX_USER_LEN] = {0};

static uint32_t compute_backoff_ms(uint32_t attempt)
{
    uint32_t shift = (attempt > 5) ? 5 : attempt;
    uint32_t base = 2000U << shift; /* 2s .. 60s */
    if (base > 60000U) {
        base = 60000U;
    }
    uint32_t jitter_span = base / 2U; /* +/- 25% */
    uint32_t jitter = (jitter_span > 0) ? (esp_random() % jitter_span) : 0;
    return (base - (jitter_span / 2U)) + jitter;
}

static const char *prov_state_to_str(vesta_prov_state_t st)
{
    switch (st) {
        case VESTA_PROV_IDLE:             return "idle";
        case VESTA_PROV_TESTING_WIFI:     return "testing_wifi";
        case VESTA_PROV_WIFI_AUTH_FAILED: return "wifi_failed";
        case VESTA_PROV_SYNCING_TIME:     return "syncing_time";
        case VESTA_PROV_TIME_SYNC_FAILED: return "time_failed";
        case VESTA_PROV_TESTING_MQTT:     return "testing_mqtt";
        case VESTA_PROV_MQTT_FAILED:      return "mqtt_failed";
        case VESTA_PROV_MQTT_AUTH_FAILED: return "mqtt_auth_failed";
        case VESTA_PROV_CONFIRMED:        return "confirmed";
        default:                          return "unknown";
    }
}

void vesta_wifi_set_prov_state(vesta_prov_state_t state, const char *detail)
{
    if (s_prov_lock) {
        xSemaphoreTake(s_prov_lock, portMAX_DELAY);
    }
    s_prov_state = state;
    if (detail) {
        strlcpy(s_prov_detail, detail, sizeof(s_prov_detail));
    }
    if (s_prov_lock) {
        xSemaphoreGive(s_prov_lock);
    }
    ESP_LOGI(TAG, "Provisioning state -> %s", prov_state_to_str(state));
}

static void reconnect_timer_cb(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "Attempting Wi-Fi STA reconnect (attempt=%lu)",
             (unsigned long)s_retry_count);
    esp_wifi_connect();
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        if (!s_setup_active) {
            esp_wifi_connect();
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)event_data;
        uint8_t reason = disc ? disc->reason : 0;
        bool was_connected = s_connected;
        s_connected = false;
        vesta_led_set_base_state(VESTA_LED_OFFLINE_OR_SETUP);
        if (was_connected && s_wifi_cb) {
            s_wifi_cb(false);
        }

        if (s_setup_active) {
            if (s_reconfiguring_sta) {
                s_reconfiguring_sta = false;
                return;
            }
            /* A02: In quick setup, fail fast on auth/AP errors and keep SoftAP alive */
            s_retry_count++;
            if (s_retry_count < VESTA_SETUP_MAX_WIFI_ATTEMPTS) {
                ESP_LOGW(TAG, "Setup Wi-Fi attempt %lu failed (reason=%u); retrying once",
                         (unsigned long)s_retry_count, (unsigned)reason);
                esp_timer_stop(s_reconnect_timer);
                esp_timer_start_once(s_reconnect_timer, 1500ULL * 1000ULL);
            } else {
                ESP_LOGW(TAG, "Setup Wi-Fi failed (reason=%u); SoftAP remains active for correction",
                         (unsigned)reason);
                vesta_led_pulse_state(VESTA_LED_ERROR, 2500);
                if (reason == WIFI_REASON_NO_AP_FOUND) {
                    vesta_wifi_set_prov_state(
                        VESTA_PROV_WIFI_AUTH_FAILED,
                        "Rede Wi-Fi 2,4 GHz nao encontrada. Confira o nome da rede e tente novamente.");
                } else {
                    vesta_wifi_set_prov_state(
                        VESTA_PROV_WIFI_AUTH_FAILED,
                        "Falha de autenticacao no Wi-Fi (senha incorreta ou recusada). Corrija e tente novamente.");
                }
            }
            return;
        }

        uint32_t delay_ms = compute_backoff_ms(s_retry_count++);
        ESP_LOGW(TAG, "Wi-Fi disconnected (reason=%u); scheduling reconnect in %lu ms",
                 (unsigned)reason, (unsigned long)delay_ms);
        esp_timer_stop(s_reconnect_timer);
        esp_timer_start_once(s_reconnect_timer, (uint64_t)delay_ms * 1000ULL);
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        s_connected = true;
        s_retry_count = 0;
        esp_timer_stop(s_reconnect_timer);
        ESP_LOGI(TAG, "Wi-Fi STA connected, IP: " IPSTR, IP2STR(&event->ip_info.ip));
        if (s_setup_active) {
            vesta_wifi_set_prov_state(
                VESTA_PROV_SYNCING_TIME,
                "Wi-Fi conectado! Sincronizando relogio e validando conexao segura com o broker...");
        }
        if (s_wifi_cb) {
            s_wifi_cb(true);
        }
    }
}

/* ---- Temporary SoftAP Quick Setup HTTP Portal (A01 + A02) ---- */

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *src, size_t src_len, char *dst, size_t dst_size)
{
    size_t di = 0;
    for (size_t si = 0; si < src_len && di + 1 < dst_size; si++) {
        if (src[si] == '+') {
            dst[di++] = ' ';
        } else if (src[si] == '%' && si + 2 < src_len) {
            int hi = hex_val(src[si + 1]);
            int lo = hex_val(src[si + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[di++] = (char)((hi << 4) | lo);
                si += 2;
            } else {
                dst[di++] = src[si];
            }
        } else {
            dst[di++] = src[si];
        }
    }
    dst[di] = '\0';
}

static bool extract_form_field(const char *body, const char *key, char *out, size_t out_size)
{
    size_t key_len = strlen(key);
    const char *p = body;
    while (p && *p) {
        const char *amp = strchr(p, '&');
        size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
        if (seg_len > key_len && strncmp(p, key, key_len) == 0 && p[key_len] == '=') {
            url_decode(p + key_len + 1, seg_len - key_len - 1, out, out_size);
            return true;
        }
        p = amp ? (amp + 1) : NULL;
    }
    out[0] = '\0';
    return false;
}

static void html_escape(const char *src, char *dst, size_t dst_size)
{
    size_t di = 0;
    for (size_t si = 0; src && src[si] != '\0' && di + 6 < dst_size; si++) {
        switch (src[si]) {
            case '&':  memcpy(dst + di, "&amp;", 5);  di += 5; break;
            case '<':  memcpy(dst + di, "&lt;", 4);   di += 4; break;
            case '>':  memcpy(dst + di, "&gt;", 4);   di += 4; break;
            case '"':  memcpy(dst + di, "&quot;", 6); di += 6; break;
            case '\'': memcpy(dst + di, "&#39;", 5);  di += 5; break;
            default:   dst[di++] = src[si]; break;
        }
    }
    dst[di] = '\0';
}

static void json_escape(const char *src, char *dst, size_t dst_size)
{
    size_t di = 0;
    for (size_t si = 0; src && src[si] != '\0' && di + 6 < dst_size; si++) {
        unsigned char c = (unsigned char)src[si];
        switch (c) {
            case '"':  dst[di++] = '\\'; dst[di++] = '"';  break;
            case '\\': dst[di++] = '\\'; dst[di++] = '\\'; break;
            case '\b': dst[di++] = '\\'; dst[di++] = 'b';  break;
            case '\f': dst[di++] = '\\'; dst[di++] = 'f';  break;
            case '\n': dst[di++] = '\\'; dst[di++] = 'n';  break;
            case '\r': dst[di++] = '\\'; dst[di++] = 'r';  break;
            case '\t': dst[di++] = '\\'; dst[di++] = 't';  break;
            default:
                if (c < 0x20) {
                    int n = snprintf(dst + di, dst_size - di, "\\u%04x", (unsigned)c);
                    if (n > 0 && di + (size_t)n < dst_size) {
                        di += (size_t)n;
                    }
                } else {
                    dst[di++] = (char)c;
                }
                break;
        }
    }
    dst[di] = '\0';
}

static const char *authmode_to_str(wifi_auth_mode_t mode, bool *wpa3_only, bool *is_open)
{
    if (wpa3_only) *wpa3_only = false;
    if (is_open) *is_open = false;

    switch (mode) {
        case WIFI_AUTH_OPEN:
            if (is_open) *is_open = true;
            return "Aberta";
        case WIFI_AUTH_WEP:
            return "WEP";
        case WIFI_AUTH_WPA_PSK:
            return "WPA";
        case WIFI_AUTH_WPA2_PSK:
            return "WPA2";
        case WIFI_AUTH_WPA_WPA2_PSK:
            return "WPA/WPA2";
        case WIFI_AUTH_ENTERPRISE:
            return "Enterprise";
        case WIFI_AUTH_WPA3_PSK:
            if (wpa3_only) *wpa3_only = true;
            return "WPA3";
        case WIFI_AUTH_WPA2_WPA3_PSK:
            return "WPA2/WPA3";
        case WIFI_AUTH_WAPI_PSK:
            return "WAPI";
        case WIFI_AUTH_OWE:
            return "OWE";
        case WIFI_AUTH_WPA3_ENT_192:
            if (wpa3_only) *wpa3_only = true;
            return "WPA3-Enterprise";
        case WIFI_AUTH_WPA3_EXT_PSK:
            if (wpa3_only) *wpa3_only = true;
            return "WPA3-EXT";
        case WIFI_AUTH_WPA3_EXT_PSK_MIXED_MODE:
            return "WPA2/WPA3-EXT";
        default:
            return "Desconhecida";
    }
}

typedef struct {
    char ssid[33];
    int8_t rssi;
    uint8_t channel;
    wifi_auth_mode_t authmode;
} vesta_scan_entry_t;

static int compare_scan_rssi_desc(const void *a, const void *b)
{
    const vesta_scan_entry_t *ea = (const vesta_scan_entry_t *)a;
    const vesta_scan_entry_t *eb = (const vesta_scan_entry_t *)b;
    if (eb->rssi != ea->rssi) {
        return (int)eb->rssi - (int)ea->rssi;
    }
    return strcmp(ea->ssid, eb->ssid);
}

static esp_err_t setup_scan_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    xSemaphoreTake(s_prov_lock, portMAX_DELAY);
    vesta_prov_state_t st = s_prov_state;
    xSemaphoreGive(s_prov_lock);

    if (st == VESTA_PROV_TESTING_WIFI) {
        return httpd_resp_send(req,
            "{\"ok\":false,\"busy\":true,\"error\":\"Teste de conexao Wi-Fi em andamento. Aguarde concluir para escanear.\",\"networks\":[]}",
            HTTPD_RESP_USE_STRLEN);
    }

    if (xSemaphoreTake(s_scan_lock, pdMS_TO_TICKS(5000)) != pdTRUE) {
        return httpd_resp_send(req,
            "{\"ok\":false,\"busy\":true,\"error\":\"Escaneamento ja em andamento.\",\"networks\":[]}",
            HTTPD_RESP_USE_STRLEN);
    }

    wifi_scan_config_t scan_cfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active.min = 0,
        .scan_time.active.max = 100,
    };

    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        xSemaphoreGive(s_scan_lock);
        ESP_LOGW(TAG, "Wi-Fi scan failed to start: %s", esp_err_to_name(err));
        return httpd_resp_send(req,
            "{\"ok\":false,\"busy\":false,\"error\":\"Nao foi possivel escanear agora. Tente atualizar ou digite o SSID manualmente.\",\"networks\":[]}",
            HTTPD_RESP_USE_STRLEN);
    }

    uint16_t raw_total = 0;
    esp_wifi_scan_get_ap_num(&raw_total);
    uint16_t fetch_count = (raw_total > VESTA_WIFI_SCAN_MAX_RAW) ? VESTA_WIFI_SCAN_MAX_RAW : raw_total;

    wifi_ap_record_t *records = NULL;
    vesta_scan_entry_t *unique = NULL;
    size_t unique_count = 0;

    if (fetch_count > 0) {
        records = calloc(fetch_count, sizeof(wifi_ap_record_t));
        unique = calloc(VESTA_WIFI_SCAN_MAX_RESULTS, sizeof(vesta_scan_entry_t));
        if (!records || !unique) {
            if (records) free(records);
            if (unique) free(unique);
            esp_wifi_clear_ap_list();
            xSemaphoreGive(s_scan_lock);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
            return ESP_FAIL;
        }

        if (esp_wifi_scan_get_ap_records(&fetch_count, records) == ESP_OK) {
            for (uint16_t i = 0; i < fetch_count; i++) {
                char ssid_buf[33] = {0};
                memcpy(ssid_buf, records[i].ssid, 32);
                ssid_buf[32] = '\0';
                if (ssid_buf[0] == '\0') {
                    continue;
                }

                /* Deduplicate by SSID, keeping the strongest RSSI */
                bool found = false;
                for (size_t j = 0; j < unique_count; j++) {
                    if (strcmp(unique[j].ssid, ssid_buf) == 0) {
                        found = true;
                        if (records[i].rssi > unique[j].rssi) {
                            unique[j].rssi = records[i].rssi;
                            unique[j].channel = records[i].primary;
                            unique[j].authmode = records[i].authmode;
                        }
                        break;
                    }
                }
                if (!found && unique_count < VESTA_WIFI_SCAN_MAX_RESULTS) {
                    strlcpy(unique[unique_count].ssid, ssid_buf, sizeof(unique[unique_count].ssid));
                    unique[unique_count].rssi = records[i].rssi;
                    unique[unique_count].channel = records[i].primary;
                    unique[unique_count].authmode = records[i].authmode;
                    unique_count++;
                }
            }
        }
        free(records);
    }
    xSemaphoreGive(s_scan_lock);

    if (unique_count > 1) {
        qsort(unique, unique_count, sizeof(vesta_scan_entry_t), compare_scan_rssi_desc);
    }

    ESP_LOGI(TAG, "Portal Wi-Fi 2.4 GHz scan completed: %u unique network(s) found",
             (unsigned)unique_count);

    const size_t resp_size = 4096;
    char *resp = calloc(1, resp_size);
    if (!resp) {
        if (unique) free(unique);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
        return ESP_FAIL;
    }

    size_t pos = 0;
    pos += (size_t)snprintf(resp + pos, resp_size - pos, "{\"ok\":true,\"networks\":[");

    for (size_t i = 0; i < unique_count && pos + 160 < resp_size; i++) {
        char esc_ssid[128] = {0};
        json_escape(unique[i].ssid, esc_ssid, sizeof(esc_ssid));
        bool wpa3_only = false;
        bool is_open = false;
        const char *auth_str = authmode_to_str(unique[i].authmode, &wpa3_only, &is_open);

        int n = snprintf(resp + pos, resp_size - pos,
                         "%s{\"ssid\":\"%s\",\"rssi\":%d,\"channel\":%u,\"auth\":\"%s\",\"wpa3_only\":%s,\"open\":%s}",
                         (i > 0) ? "," : "",
                         esc_ssid,
                         (int)unique[i].rssi,
                         (unsigned)unique[i].channel,
                         auth_str,
                         wpa3_only ? "true" : "false",
                         is_open ? "true" : "false");
        if (n <= 0 || pos + (size_t)n >= resp_size - 4) {
            break;
        }
        pos += (size_t)n;
    }

    snprintf(resp + pos, resp_size - pos, "]}");

    if (unique) free(unique);
    esp_err_t send_err = httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    free(resp);
    return send_err;
}

static esp_err_t setup_get_handler(httpd_req_t *req)
{
    static const char HTML_HEAD[] =
        "<!DOCTYPE html><html lang='pt-BR'><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Vesta - Configuracao Inicial</title>"
        "<style>"
        "body{font-family:system-ui,-apple-system,sans-serif;max-width:460px;margin:20px auto;padding:0 16px 32px;background:#0f172a;color:#e2e8f0}"
        "h1{font-size:1.3rem;margin:0 0 12px}"
        "label{display:block;margin-top:12px;font-size:.9rem}"
        "input{width:100%;box-sizing:border-box;padding:10px;margin-top:4px;border-radius:8px;border:1px solid #334155;background:#1e293b;color:#f8fafc;font-size:.95rem}"
        "button.primary{margin-top:18px;width:100%;padding:12px;border:0;border-radius:8px;background:#2563eb;color:#fff;font-weight:600;font-size:.95rem;cursor:pointer}"
        ".box{padding:10px 12px;border-radius:8px;font-size:.85rem;margin-bottom:14px}"
        ".hint{font-size:.8rem;color:#94a3b8;margin:6px 0 12px}"
        ".card{background:#1e293b;border:1px solid #334155;border-radius:10px;padding:12px;margin:12px 0}"
        ".row{display:flex;justify-content:space-between;align-items:center;gap:8px}"
        ".sec-title{font-size:.92rem;font-weight:600;margin:0}"
        ".btn-sm{padding:6px 10px;border-radius:6px;border:1px solid #475569;background:#0f172a;color:#e2e8f0;font-size:.8rem;cursor:pointer}"
        ".btn-link{background:none;border:0;color:#60a5fa;padding:6px 0 0;font-size:.82rem;cursor:pointer;text-decoration:underline;text-align:left}"
        ".net-list{display:flex;flex-direction:column;gap:8px;margin-top:10px;max-height:260px;overflow-y:auto}"
        ".net-item{width:100%;text-align:left;padding:10px;border-radius:8px;border:1px solid #334155;background:#0f172a;color:#f8fafc;cursor:pointer;display:flex;justify-content:space-between;align-items:center;gap:10px}"
        ".net-item:hover,.net-item:focus{border-color:#3b82f6;outline:none}"
        ".net-item.sel{border-color:#22c55e;background:#052e16}"
        ".net-ssid{font-weight:600;font-size:.92rem;word-break:break-word}"
        ".net-meta{font-size:.75rem;color:#94a3b8;margin-top:3px;display:flex;flex-wrap:wrap;gap:6px;align-items:center}"
        ".badge{display:inline-block;padding:1px 6px;border-radius:4px;font-size:.72rem;background:#334155;color:#e2e8f0}"
        ".badge.warn{background:#92400e;color:#fef3c7;font-weight:600}"
        ".badge.open{background:#1e3a8a;color:#dbeafe}"
        ".sig{text-align:right;white-space:nowrap;font-size:.78rem;color:#cbd5e1}"
        ".sig-lbl{display:block;font-weight:600}"
        ".sel-box{display:none;margin-top:12px;padding:10px 12px;border-radius:8px;background:#052e16;border:1px solid #22c55e;font-size:.86rem}"
        ".warn-note{margin-top:6px;padding:8px;border-radius:6px;background:#78350f;color:#fef3c7;font-size:.78rem}"
        ".hidden{display:none}"
        "</style></head><body>"
        "<h1>Configurar Vesta</h1>";

    const size_t mid_size = 3072;
    char *mid = calloc(1, mid_size);
    if (!mid) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
        return ESP_FAIL;
    }

    char esc_ssid[96] = {0}, esc_uri[256] = {0}, esc_devid[64] = {0}, esc_user[96] = {0};
    char esc_detail[220] = {0};
    char hw_devid[VESTA_MAX_DEVICE_ID_LEN] = {0};
    vesta_config_get_default_device_id(hw_devid, sizeof(hw_devid));
    vesta_prov_state_t st;

    xSemaphoreTake(s_prov_lock, portMAX_DELAY);
    st = s_prov_state;
    html_escape(s_last_ssid, esc_ssid, sizeof(esc_ssid));
    html_escape(s_last_uri, esc_uri, sizeof(esc_uri));
    html_escape(hw_devid, esc_devid, sizeof(esc_devid));
    html_escape(s_last_user, esc_user, sizeof(esc_user));
    html_escape(s_prov_detail, esc_detail, sizeof(esc_detail));
    xSemaphoreGive(s_prov_lock);

    const char *banner_style = (st == VESTA_PROV_WIFI_AUTH_FAILED ||
                                st == VESTA_PROV_TIME_SYNC_FAILED ||
                                st == VESTA_PROV_MQTT_FAILED ||
                                st == VESTA_PROV_MQTT_AUTH_FAILED)
                                   ? "background:#7f1d1d;border:1px solid #ef4444"
                                   : "background:#1e293b;border:1px solid #334155";

    snprintf(mid, mid_size,
        "<div class='box' style='%s'><strong>Estado:</strong> %s</div>"
        "<p class='hint'>A rede de configuracao so sera encerrada apos confirmar Wi-Fi e broker MQTT/TLS.</p>"
        "<div class='card'>"
        "<div class='row'><p class='sec-title'>Redes Wi-Fi (2,4 GHz)</p>"
        "<button type='button' id='btn-scan' class='btn-sm'>Atualizar</button></div>"
        "<div id='scan-msg' class='hint'>Escaneando redes 2,4 GHz...</div>"
        "<div id='net-list' class='net-list'></div>"
        "<button type='button' id='btn-manual' class='btn-link'>Rede oculta ou digitar nome manualmente</button>"
        "</div>"
        "<form method='POST' action='/save'>"
        "<div id='sel-box' class='sel-box'>"
        "<div class='row'><div><strong>Rede selecionada:</strong> <span id='sel-name'></span></div>"
        "<button type='button' id='btn-change' class='btn-sm'>Digitar manual</button></div>"
        "<div id='sel-meta' class='net-meta'></div>"
        "<div id='sel-warn' class='warn-note hidden'>Atencao: esta rede anuncia WPA3 puro, o que pode barrar a placa dependendo do roteador. Se falhar, configure WPA2/WPA3 misto no roteador.</div>"
        "</div>"
        "<label id='ssid-wrap'>Rede Wi-Fi (2,4 GHz ou rede oculta)"
        "<input id='ssid' name='ssid' required maxlength='32' placeholder='Toque em uma rede acima ou digite o SSID' value='%s'></label>"
        "<label>Senha Wi-Fi<input id='wpass' name='wpass' type='password' maxlength='64' placeholder='Digite a senha da rede'></label>"
        "<label>Broker MQTT/TLS (mqtts://host:porta)<input name='uri' required placeholder='mqtts://broker.exemplo:8883' maxlength='190' value='%s'></label>"
        "<label>Identificador da Vesta (fixo do hardware)<input type='text' value='%s' readonly aria-readonly='true' style='opacity:.8;cursor:not-allowed'></label>"
        "<label>Usuario MQTT<input name='muser' maxlength='64' value='%s'></label>"
        "<label>Senha / Token MQTT<input name='mpass' type='password' maxlength='128'></label>"
        "<button class='primary' type='submit'>Testar e vincular</button>"
        "</form>",
        banner_style, esc_detail, esc_ssid, esc_uri, esc_devid, esc_user);

    static const char HTML_SCRIPT[] =
        "<script>"
        "const listEl=document.getElementById('net-list');"
        "const msgEl=document.getElementById('scan-msg');"
        "const scanBtn=document.getElementById('btn-scan');"
        "const manualBtn=document.getElementById('btn-manual');"
        "const changeBtn=document.getElementById('btn-change');"
        "const selBox=document.getElementById('sel-box');"
        "const selName=document.getElementById('sel-name');"
        "const selMeta=document.getElementById('sel-meta');"
        "const selWarn=document.getElementById('sel-warn');"
        "const ssidWrap=document.getElementById('ssid-wrap');"
        "const ssidIn=document.getElementById('ssid');"
        "const passIn=document.getElementById('wpass');"
        "function sigInfo(r){if(r>=-55)return'Excelente';if(r>=-67)return'Bom';if(r>=-77)return'Regular';return'Fraco';}"
        "function showManual(focus){"
        "selBox.style.display='none';ssidWrap.classList.remove('hidden');"
        "document.querySelectorAll('.net-item.sel').forEach(b=>b.classList.remove('sel'));"
        "passIn.placeholder='Digite a senha da rede';"
        "if(focus){ssidIn.focus();ssidIn.scrollIntoView({behavior:'smooth',block:'center'});}"
        "}"
        "function selectNet(n,btn){"
        "ssidIn.value=n.ssid;"
        "document.querySelectorAll('.net-item.sel').forEach(b=>b.classList.remove('sel'));"
        "if(btn)btn.classList.add('sel');"
        "selName.textContent=n.ssid;"
        "selMeta.textContent=n.auth+' | '+sigInfo(n.rssi)+' ('+n.rssi+' dBm) | Canal '+n.channel;"
        "selWarn.classList.toggle('hidden',!n.wpa3_only);"
        "selBox.style.display='block';"
        "ssidWrap.classList.add('hidden');"
        "passIn.placeholder=n.open?'Rede aberta (deixe em branco)':'Digite a senha de '+n.ssid;"
        "passIn.focus();passIn.scrollIntoView({behavior:'smooth',block:'center'});"
        "}"
        "async function scanNetworks(){"
        "scanBtn.disabled=true;scanBtn.textContent='Escaneando...';"
        "msgEl.textContent='Escaneando redes Wi-Fi 2,4 GHz...';"
        "try{"
        "const r=await fetch('/scan');const j=await r.json();"
        "listEl.innerHTML='';"
        "if(!j.ok){msgEl.textContent=j.error||'Falha ao escanear. Digite o SSID manualmente.';return;}"
        "if(!j.networks||j.networks.length===0){msgEl.textContent='Nenhuma rede 2,4 GHz encontrada. Tente atualizar ou digite manualmente.';return;}"
        "msgEl.textContent=j.networks.length+' rede(s) 2,4 GHz encontrada(s). Toque em uma para preencher automaticamente:';"
        "j.networks.forEach(n=>{"
        "const b=document.createElement('button');b.type='button';b.className='net-item';"
        "if(ssidIn.value&&ssidIn.value===n.ssid)b.classList.add('sel');"
        "const left=document.createElement('div');"
        "const title=document.createElement('div');title.className='net-ssid';title.textContent=n.ssid;"
        "const meta=document.createElement('div');meta.className='net-meta';"
        "const badge=document.createElement('span');badge.className='badge'+(n.wpa3_only?' warn':(n.open?' open':''));"
        "badge.textContent=n.wpa3_only?(n.auth+' puro'):n.auth;"
        "const ch=document.createElement('span');ch.textContent='Ch '+n.channel;"
        "meta.appendChild(badge);meta.appendChild(ch);"
        "left.appendChild(title);left.appendChild(meta);"
        "const right=document.createElement('div');right.className='sig';"
        "const sl=document.createElement('span');sl.className='sig-lbl';sl.textContent=sigInfo(n.rssi);"
        "const db=document.createElement('span');db.textContent=n.rssi+' dBm';"
        "right.appendChild(sl);right.appendChild(db);"
        "b.appendChild(left);b.appendChild(right);"
        "b.addEventListener('click',()=>selectNet(n,b));"
        "listEl.appendChild(b);"
        "});"
        "}catch(e){msgEl.textContent='Erro ao buscar redes. Voce pode digitar o SSID manualmente abaixo.';}"
        "finally{scanBtn.disabled=false;scanBtn.textContent='Atualizar';}"
        "}"
        "scanBtn.addEventListener('click',scanNetworks);"
        "manualBtn.addEventListener('click',()=>showManual(true));"
        "changeBtn.addEventListener('click',()=>showManual(true));"
        "scanNetworks();"
        "</script></body></html>";

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send_chunk(req, HTML_HEAD, HTTPD_RESP_USE_STRLEN);
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, mid, HTTPD_RESP_USE_STRLEN);
    }
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, HTML_SCRIPT, HTTPD_RESP_USE_STRLEN);
    }
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, NULL, 0);
    }
    free(mid);
    return err;
}

static esp_err_t setup_status_handler(httpd_req_t *req)
{
    char resp[320] = {0};
    xSemaphoreTake(s_prov_lock, portMAX_DELAY);
    snprintf(resp, sizeof(resp),
             "{\"state\":\"%s\",\"detail\":\"%s\",\"wifi_connected\":%s}",
             prov_state_to_str(s_prov_state),
             s_prov_detail,
             s_connected ? "true" : "false");
    xSemaphoreGive(s_prov_lock);

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    return httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t setup_post_handler(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 2048) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Tamanho de formulario invalido");
        return ESP_FAIL;
    }

    /* A01: Allocate large buffers on heap, never on httpd task stack */
    char *body = calloc(1, (size_t)req->content_len + 1);
    vesta_config_t *new_cfg = calloc(1, sizeof(vesta_config_t));
    if (!body || !new_cfg) {
        if (body) free(body);
        if (new_cfg) free(new_cfg);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Sem memoria");
        return ESP_FAIL;
    }

    int received = 0;
    while (received < req->content_len) {
        int r = httpd_req_recv(req, body + received, req->content_len - received);
        if (r <= 0) {
            mbedtls_platform_zeroize(body, (size_t)req->content_len);
            free(body);
            free(new_cfg);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Erro de recepcao");
            return ESP_FAIL;
        }
        received += r;
    }

    vesta_config_get_default_device_id(new_cfg->device_id, sizeof(new_cfg->device_id));

    char form_devid[VESTA_MAX_DEVICE_ID_LEN] = {0};
    extract_form_field(body, "ssid", new_cfg->wifi_ssid, sizeof(new_cfg->wifi_ssid));
    extract_form_field(body, "wpass", new_cfg->wifi_pass, sizeof(new_cfg->wifi_pass));
    extract_form_field(body, "uri", new_cfg->mqtt_uri, sizeof(new_cfg->mqtt_uri));
    extract_form_field(body, "devid", form_devid, sizeof(form_devid));
    extract_form_field(body, "muser", new_cfg->mqtt_user, sizeof(new_cfg->mqtt_user));
    extract_form_field(body, "mpass", new_cfg->mqtt_pass, sizeof(new_cfg->mqtt_pass));

    /* Zeroize request buffer containing credentials immediately */
    mbedtls_platform_zeroize(body, (size_t)req->content_len);
    free(body);

    if (form_devid[0] != '\0' && strcmp(form_devid, new_cfg->device_id) != 0) {
        ESP_LOGW(TAG, "Rejecting attempt to override locked hardware device_id via portal form");
        mbedtls_platform_zeroize(new_cfg, sizeof(*new_cfg));
        free(new_cfg);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "Identificador da Vesta e derivado do hardware e nao pode ser alterado");
        return ESP_FAIL;
    }

    /* A01: Log measured stack high-water mark during real provisioning */
    UBaseType_t hwm_bytes = uxTaskGetStackHighWaterMark(NULL);
    ESP_LOGI(TAG, "Provisioning POST /save httpd stack high-water mark: %u bytes free (of %u)",
             (unsigned)hwm_bytes, (unsigned)VESTA_HTTPD_STACK_SIZE);

    if (new_cfg->wifi_ssid[0] == '\0' || !vesta_config_is_valid_mqtts_uri(new_cfg->mqtt_uri)) {
        mbedtls_platform_zeroize(new_cfg, sizeof(*new_cfg));
        free(new_cfg);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "Informe SSID valido e broker mqtts://host:porta sem credenciais na URI");
        return ESP_FAIL;
    }

    /* Save non-sensitive fields for retry prefill */
    xSemaphoreTake(s_prov_lock, portMAX_DELAY);
    strlcpy(s_last_ssid, new_cfg->wifi_ssid, sizeof(s_last_ssid));
    strlcpy(s_last_uri, new_cfg->mqtt_uri, sizeof(s_last_uri));
    strlcpy(s_last_user, new_cfg->mqtt_user, sizeof(s_last_user));
    xSemaphoreGive(s_prov_lock);

    /* A02: Save as PENDING (confirmed = false); SoftAP stays active until broker confirms */
    esp_err_t err = vesta_config_save(new_cfg, false);
    if (err != ESP_OK) {
        mbedtls_platform_zeroize(new_cfg, sizeof(*new_cfg));
        free(new_cfg);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Erro ao salvar configuracao");
        return ESP_FAIL;
    }

    /* Prepare MQTT client with pending credentials */
    if (s_prov_apply_cb) {
        err = s_prov_apply_cb(new_cfg);
        if (err != ESP_OK) {
            mbedtls_platform_zeroize(new_cfg, sizeof(*new_cfg));
            free(new_cfg);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Erro ao preparar cliente MQTT/TLS");
            return ESP_FAIL;
        }
    }

    /* Apply STA credentials while keeping AP alive (WIFI_MODE_APSTA) */
    wifi_config_t sta_cfg = {0};
    strlcpy((char *)sta_cfg.sta.ssid, new_cfg->wifi_ssid, sizeof(sta_cfg.sta.ssid));
    strlcpy((char *)sta_cfg.sta.password, new_cfg->wifi_pass, sizeof(sta_cfg.sta.password));
    sta_cfg.sta.threshold.authmode =
        (new_cfg->wifi_pass[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    mbedtls_platform_zeroize(new_cfg, sizeof(*new_cfg));
    free(new_cfg);

    s_retry_count = 0;
    bool was_conn = s_connected;
    s_connected = false;
    esp_timer_stop(s_reconnect_timer);
    if (was_conn) {
        s_reconfiguring_sta = true;
        esp_wifi_disconnect();
    }
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
    mbedtls_platform_zeroize(&sta_cfg, sizeof(sta_cfg));

    vesta_wifi_set_prov_state(
        VESTA_PROV_TESTING_WIFI,
        "Testando conexao na rede Wi-Fi da casa... Aguarde.");
    esp_wifi_connect();

    static const char WAIT_HTML[] =
        "<!DOCTYPE html><html lang='pt-BR'><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Vesta - Validando vinculo</title>"
        "<style>body{font-family:system-ui,sans-serif;max-width:440px;margin:24px auto;padding:0 16px;background:#0f172a;color:#e2e8f0}"
        ".box{padding:14px;border-radius:8px;background:#1e293b;border:1px solid #334155;margin:16px 0}"
        "a.btn{display:inline-block;padding:10px 16px;border-radius:8px;background:#2563eb;color:#fff;text-decoration:none;font-weight:600}</style></head><body>"
        "<h2>Validando configuracao...</h2>"
        "<div id='st' class='box'>Testando conexao Wi-Fi e broker MQTT/TLS...</div>"
        "<p><a class='btn' href='/'>Voltar / Corrigir configuracao</a></p>"
        "<script>async function poll(){try{const r=await fetch('/status');const j=await r.json();"
        "document.getElementById('st').textContent=j.detail+' ['+j.state+']';"
        "if(j.state==='confirmed')return;}catch(e){}setTimeout(poll,1500);}poll();</script>"
        "</body></html>";

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, WAIT_HTML, HTTPD_RESP_USE_STRLEN);
}

static void deferred_close_softap_task(void *arg)
{
    (void)arg;
    /* Allow client browser to read 'confirmed' from /status before closing AP */
    vTaskDelay(pdMS_TO_TICKS(2500));

    if (s_setup_httpd) {
        httpd_stop(s_setup_httpd);
        s_setup_httpd = NULL;
    }

    s_setup_active = false;
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Binding confirmed: temporary SoftAP closed, running in STA-only mode");
    } else {
        ESP_LOGE(TAG, "Failed to switch to STA-only mode: %s", esp_err_to_name(err));
    }
    vTaskDelete(NULL);
}

void vesta_wifi_confirm_and_close_softap(void)
{
    if (!s_setup_active) {
        return;
    }
    vesta_wifi_set_prov_state(
        VESTA_PROV_CONFIRMED,
        "Vinculo confirmado! A rede temporaria sera encerrada e o LED ficara azul fixo.");
    xTaskCreate(deferred_close_softap_task, "vesta_ap_close", 3072, NULL, 5, NULL);
}

static esp_err_t start_softap_quick_setup(const vesta_config_t *cfg)
{
    s_setup_active = true;

    esp_netif_create_default_wifi_ap();
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    const esp_timer_create_args_t timer_args = {
        .callback = reconnect_timer_cb,
        .name = "wifi_reconn",
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_reconnect_timer));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

    char ap_ssid[33] = {0};
    char ap_pass[65] = {0};
    vesta_config_get_softap_credentials(ap_ssid, sizeof(ap_ssid), ap_pass, sizeof(ap_pass));

    wifi_config_t ap_config = {0};
    strlcpy((char *)ap_config.ap.ssid, ap_ssid, sizeof(ap_config.ap.ssid));
    ap_config.ap.ssid_len = (uint8_t)strlen(ap_ssid);
    strlcpy((char *)ap_config.ap.password, ap_pass, sizeof(ap_config.ap.password));
    ap_config.ap.channel = 1;
    ap_config.ap.max_connection = 2;
    ap_config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    mbedtls_platform_zeroize(ap_pass, sizeof(ap_pass));

    /* A02: APSTA mode keeps SoftAP alive while testing STA credentials */
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
    mbedtls_platform_zeroize(&ap_config, sizeof(ap_config));

    if (cfg && cfg->provisioned) {
        strlcpy(s_last_ssid, cfg->wifi_ssid, sizeof(s_last_ssid));
        strlcpy(s_last_uri, cfg->mqtt_uri, sizeof(s_last_uri));
        strlcpy(s_last_user, cfg->mqtt_user, sizeof(s_last_user));
        vesta_wifi_set_prov_state(
            VESTA_PROV_IDLE,
            "Configuracao anterior nao confirmada. Confira os dados e tente vincular novamente.");
    }

    ESP_ERROR_CHECK(esp_wifi_start());

    httpd_config_t httpd_cfg = HTTPD_DEFAULT_CONFIG();
    httpd_cfg.stack_size = VESTA_HTTPD_STACK_SIZE; /* A01: 8 KB stack */
    httpd_cfg.lru_purge_enable = true;

    esp_err_t err = httpd_start(&s_setup_httpd, &httpd_cfg);
    if (err == ESP_OK) {
        const httpd_uri_t get_root = {
            .uri = "/",
            .method = HTTP_GET,
            .handler = setup_get_handler,
        };
        const httpd_uri_t get_scan = {
            .uri = "/scan",
            .method = HTTP_GET,
            .handler = setup_scan_handler,
        };
        const httpd_uri_t get_status = {
            .uri = "/status",
            .method = HTTP_GET,
            .handler = setup_status_handler,
        };
        const httpd_uri_t post_save = {
            .uri = "/save",
            .method = HTTP_POST,
            .handler = setup_post_handler,
        };
        httpd_register_uri_handler(s_setup_httpd, &get_root);
        httpd_register_uri_handler(s_setup_httpd, &get_scan);
        httpd_register_uri_handler(s_setup_httpd, &get_status);
        httpd_register_uri_handler(s_setup_httpd, &post_save);
    }

    vesta_led_set_base_state(VESTA_LED_OFFLINE_OR_SETUP);
    /* Security rule: never log SoftAP password */
    ESP_LOGI(TAG, "Temporary SoftAP active (APSTA): SSID=%s (portal http://192.168.4.1/, httpd_stack=%u)",
             ap_ssid, (unsigned)VESTA_HTTPD_STACK_SIZE);
    return err;
}

esp_err_t vesta_wifi_start(const vesta_config_t *cfg,
                           vesta_wifi_event_cb_t wifi_cb,
                           vesta_prov_apply_cb_t prov_apply_cb)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    s_wifi_cb = wifi_cb;
    s_prov_apply_cb = prov_apply_cb;
    s_prov_lock = xSemaphoreCreateMutex();
    s_scan_lock = xSemaphoreCreateMutex();
    if (!s_prov_lock || !s_scan_lock) {
        return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* A02: Only skip SoftAP if binding was previously confirmed */
    if (!cfg->confirmed) {
        return start_softap_quick_setup(cfg);
    }

    s_setup_active = false;
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_cfg));

    const esp_timer_create_args_t timer_args = {
        .callback = reconnect_timer_cb,
        .name = "wifi_reconn",
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_reconnect_timer));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL));

    wifi_config_t sta_cfg = {0};
    strlcpy((char *)sta_cfg.sta.ssid, cfg->wifi_ssid, sizeof(sta_cfg.sta.ssid));
    strlcpy((char *)sta_cfg.sta.password, cfg->wifi_pass, sizeof(sta_cfg.sta.password));
    sta_cfg.sta.threshold.authmode =
        (cfg->wifi_pass[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
    mbedtls_platform_zeroize(&sta_cfg, sizeof(sta_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    vesta_led_set_base_state(VESTA_LED_OFFLINE_OR_SETUP);
    ESP_LOGI(TAG, "Wi-Fi STA-only mode started (confirmed binding, 2.4 GHz)");
    return ESP_OK;
}

bool vesta_wifi_is_connected(void)
{
    return s_connected;
}

bool vesta_wifi_is_setup_active(void)
{
    return s_setup_active;
}

esp_err_t vesta_wifi_get_status(vesta_wifi_status_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->connected = s_connected;
    out->softap_active = s_setup_active;

    wifi_mode_t mode = WIFI_MODE_NULL;
    if (esp_wifi_get_mode(&mode) == ESP_OK) {
        switch (mode) {
            case WIFI_MODE_STA:   strlcpy(out->mode, "sta", sizeof(out->mode)); break;
            case WIFI_MODE_AP:    strlcpy(out->mode, "ap", sizeof(out->mode)); break;
            case WIFI_MODE_APSTA: strlcpy(out->mode, "apsta", sizeof(out->mode)); break;
            default:              strlcpy(out->mode, "none", sizeof(out->mode)); break;
        }
    } else {
        strlcpy(out->mode, "unknown", sizeof(out->mode));
    }

    if (!s_connected) {
        return ESP_OK;
    }

    esp_netif_t *sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!sta_netif) {
        return ESP_FAIL;
    }
    esp_netif_ip_info_t ip_info = {0};
    esp_err_t err = esp_netif_get_ip_info(sta_netif, &ip_info);
    if (err != ESP_OK) {
        return err;
    }
    snprintf(out->ip, sizeof(out->ip), IPSTR, IP2STR(&ip_info.ip));

    wifi_ap_record_t ap_info = {0};
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        out->rssi_dbm = ap_info.rssi;
        out->channel = ap_info.primary;
    }
    return ESP_OK;
}
