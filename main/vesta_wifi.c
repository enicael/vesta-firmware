#include "vesta_wifi.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "vesta_led.h"

static const char *TAG = "vesta_wifi";

static vesta_wifi_event_cb_t s_cb = NULL;
static bool s_connected = false;
static uint32_t s_retry_count = 0;
static esp_timer_handle_t s_reconnect_timer = NULL;
static httpd_handle_t s_setup_httpd = NULL;

static uint32_t compute_backoff_ms(uint32_t attempt)
{
    uint32_t shift = (attempt > 5) ? 5 : attempt;
    uint32_t base = 2000U << shift; /* 2s, 4s, 8s, 16s, 32s, 64s */
    if (base > 60000U) {
        base = 60000U;
    }
    uint32_t jitter_span = base / 2U; /* +/- 25% */
    uint32_t jitter = (jitter_span > 0) ? (esp_random() % jitter_span) : 0;
    return (base - (jitter_span / 2U)) + jitter;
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
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        bool was_connected = s_connected;
        s_connected = false;
        vesta_led_set_base_state(VESTA_LED_OFFLINE_OR_SETUP);
        if (was_connected && s_cb) {
            s_cb(false);
        }
        uint32_t delay_ms = compute_backoff_ms(s_retry_count++);
        ESP_LOGW(TAG, "Wi-Fi disconnected; scheduling reconnect in %lu ms",
                 (unsigned long)delay_ms);
        esp_timer_stop(s_reconnect_timer);
        esp_timer_start_once(s_reconnect_timer, (uint64_t)delay_ms * 1000ULL);
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        s_connected = true;
        s_retry_count = 0;
        esp_timer_stop(s_reconnect_timer);
        ESP_LOGI(TAG, "Wi-Fi STA connected, IP: " IPSTR, IP2STR(&event->ip_info.ip));
        if (s_cb) {
            s_cb(true);
        }
    }
}

/* ---- Temporary SoftAP Quick Setup HTTP Portal ---- */

static const char SETUP_HTML[] =
    "<!DOCTYPE html><html lang='pt-BR'><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>Vesta - Configuracao Inicial</title>"
    "<style>body{font-family:system-ui,sans-serif;max-width:420px;margin:24px auto;padding:0 16px;background:#0f172a;color:#e2e8f0}"
    "h1{font-size:1.3rem}label{display:block;margin-top:12px;font-size:.9rem}"
    "input,textarea{width:100%;box-sizing:border-box;padding:10px;margin-top:4px;border-radius:8px;border:1px solid #334155;background:#1e293b;color:#f8fafc}"
    "button{margin-top:18px;width:100%;padding:12px;border:0;border-radius:8px;background:#2563eb;color:#fff;font-weight:600;cursor:pointer}"
    ".hint{font-size:.8rem;color:#94a3b8;margin-top:6px}</style></head><body>"
    "<h1>Configurar Vesta</h1>"
    "<p class='hint'>Conecte a Vesta ao Wi-Fi 2,4 GHz da casa e ao broker MQTT/TLS.</p>"
    "<form method='POST' action='/save'>"
    "<label>Rede Wi-Fi (2,4 GHz)<input name='ssid' required maxlength='32'></label>"
    "<label>Senha Wi-Fi<input name='wpass' type='password' maxlength='64'></label>"
    "<label>Broker MQTT/TLS (mqtts://...)<input name='uri' required placeholder='mqtts://broker.exemplo:8883' maxlength='190'></label>"
    "<label>Identificador da Vesta<input name='devid' maxlength='32' placeholder='opcional (usa padrao da unidade)'></label>"
    "<label>Usuario MQTT<input name='muser' maxlength='64'></label>"
    "<label>Senha / Token MQTT<input name='mpass' type='password' maxlength='128'></label>"
    "<button type='submit'>Salvar e conectar</button>"
    "</form></body></html>";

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

static esp_err_t setup_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, SETUP_HTML, HTTPD_RESP_USE_STRLEN);
}

static void deferred_teardown_and_reboot_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1500));
    if (s_setup_httpd) {
        httpd_stop(s_setup_httpd);
        s_setup_httpd = NULL;
    }
    esp_wifi_stop();
    ESP_LOGI(TAG, "Temporary SoftAP closed after provisioning; rebooting into STA mode");
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
}

static esp_err_t setup_post_handler(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 2048) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid form length");
        return ESP_FAIL;
    }

    char *body = calloc(1, (size_t)req->content_len + 1);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Out of memory");
        return ESP_FAIL;
    }

    int received = 0;
    while (received < req->content_len) {
        int r = httpd_req_recv(req, body + received, req->content_len - received);
        if (r <= 0) {
            free(body);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Receive error");
            return ESP_FAIL;
        }
        received += r;
    }

    vesta_config_t new_cfg;
    memset(&new_cfg, 0, sizeof(new_cfg));
    vesta_config_get_default_device_id(new_cfg.device_id, sizeof(new_cfg.device_id));

    char form_devid[VESTA_MAX_DEVICE_ID_LEN] = {0};
    extract_form_field(body, "ssid", new_cfg.wifi_ssid, sizeof(new_cfg.wifi_ssid));
    extract_form_field(body, "wpass", new_cfg.wifi_pass, sizeof(new_cfg.wifi_pass));
    extract_form_field(body, "uri", new_cfg.mqtt_uri, sizeof(new_cfg.mqtt_uri));
    extract_form_field(body, "devid", form_devid, sizeof(form_devid));
    extract_form_field(body, "muser", new_cfg.mqtt_user, sizeof(new_cfg.mqtt_user));
    extract_form_field(body, "mpass", new_cfg.mqtt_pass, sizeof(new_cfg.mqtt_pass));

    /* Wipe temporary buffer containing credentials */
    memset(body, 0, (size_t)req->content_len);
    free(body);

    if (form_devid[0] != '\0') {
        strlcpy(new_cfg.device_id, form_devid, sizeof(new_cfg.device_id));
    }

    if (new_cfg.wifi_ssid[0] == '\0' || !vesta_config_is_valid_mqtts_uri(new_cfg.mqtt_uri)) {
        memset(&new_cfg, 0, sizeof(new_cfg));
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                            "Informe SSID valido e broker iniciando com mqtts://");
        return ESP_FAIL;
    }

    esp_err_t err = vesta_config_save(&new_cfg);
    memset(&new_cfg, 0, sizeof(new_cfg));
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Erro ao salvar configuracao");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req,
                    "<!DOCTYPE html><meta charset='utf-8'><h2>Configuracao salva</h2>"
                    "<p>A rede temporaria sera encerrada e a Vesta vai se conectar.</p>",
                    HTTPD_RESP_USE_STRLEN);

    xTaskCreate(deferred_teardown_and_reboot_task, "vesta_ap_stop", 3072, NULL, 5, NULL);
    return ESP_OK;
}

static esp_err_t start_softap_quick_setup(void)
{
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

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

    /* Wipe plaintext AP password from stack after copying to wifi_config_t */
    memset(ap_pass, 0, sizeof(ap_pass));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
    memset(&ap_config, 0, sizeof(ap_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    httpd_config_t httpd_cfg = HTTPD_DEFAULT_CONFIG();
    httpd_cfg.lru_purge_enable = true;
    esp_err_t err = httpd_start(&s_setup_httpd, &httpd_cfg);
    if (err == ESP_OK) {
        const httpd_uri_t get_root = {
            .uri = "/",
            .method = HTTP_GET,
            .handler = setup_get_handler,
        };
        const httpd_uri_t post_save = {
            .uri = "/save",
            .method = HTTP_POST,
            .handler = setup_post_handler,
        };
        httpd_register_uri_handler(s_setup_httpd, &get_root);
        httpd_register_uri_handler(s_setup_httpd, &post_save);
    }

    vesta_led_set_base_state(VESTA_LED_OFFLINE_OR_SETUP);
    /* Security rule: never log SoftAP password */
    ESP_LOGI(TAG, "Temporary SoftAP active: SSID=%s (portal http://192.168.4.1/)", ap_ssid);
    return err;
}

esp_err_t vesta_wifi_start(const vesta_config_t *cfg, vesta_wifi_event_cb_t cb)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    s_cb = cb;

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    if (!cfg->provisioned) {
        return start_softap_quick_setup();
    }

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
    sta_cfg.sta.threshold.authmode = (cfg->wifi_pass[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg));
    memset(&sta_cfg, 0, sizeof(sta_cfg));
    ESP_ERROR_CHECK(esp_wifi_start());

    vesta_led_set_base_state(VESTA_LED_OFFLINE_OR_SETUP);
    ESP_LOGI(TAG, "Wi-Fi STA started (2.4 GHz)");
    return ESP_OK;
}

bool vesta_wifi_is_connected(void)
{
    return s_connected;
}
