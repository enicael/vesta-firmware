#include "vesta_mqtt.h"

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "mqtt_client.h"
#include "vesta_cmd.h"
#include "vesta_led.h"
#include "vesta_time.h"

static const char *TAG = "vesta_mqtt";

static esp_mqtt_client_handle_t s_client = NULL;
static esp_timer_handle_t s_reconnect_timer = NULL;
static SemaphoreHandle_t s_client_lock = NULL;
static vesta_mqtt_state_cb_t s_state_cb = NULL;
static bool s_started = false;
static bool s_net_ready = false;
static volatile bool s_mqtt_connected = false;
static volatile bool s_cmd_subscribed = false;
static int s_cmd_sub_msg_id = -1;
static uint32_t s_retry_count = 0;

static char s_device_id[VESTA_MAX_DEVICE_ID_LEN];
static char s_broker_host[96];
static char s_topic_cmd[96];
static char s_topic_resp[96];
static char s_topic_avail[96];
static char s_lwt_payload[96];
static char s_ca_pem[VESTA_MAX_CA_PEM_LEN];

static uint32_t compute_mqtt_backoff_ms(uint32_t attempt)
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

static void mqtt_reconnect_timer_cb(void *arg)
{
    (void)arg;
    if (!s_client || !s_net_ready || s_mqtt_connected) {
        return;
    }
    if (!vesta_time_is_synced()) {
        ESP_LOGW(TAG, "Deferring MQTT/TLS reconnect: SNTP wall-clock time not synchronized");
        return;
    }
    ESP_LOGI(TAG, "Attempting MQTT/TLS reconnect (attempt=%lu)",
             (unsigned long)s_retry_count);
    esp_mqtt_client_reconnect(s_client);
}

esp_err_t vesta_mqtt_publish_resp(const char *json_payload)
{
    if (!json_payload) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_client_lock) {
        xSemaphoreTake(s_client_lock, portMAX_DELAY);
    }
    if (!s_client || !s_mqtt_connected) {
        if (s_client_lock) {
            xSemaphoreGive(s_client_lock);
        }
        return ESP_ERR_INVALID_STATE;
    }
    int msg_id = esp_mqtt_client_publish(s_client, s_topic_resp, json_payload, 0, 1, 0);
    if (s_client_lock) {
        xSemaphoreGive(s_client_lock);
    }
    return (msg_id >= 0) ? ESP_OK : ESP_FAIL;
}

void vesta_mqtt_get_broker_host(char *out, size_t out_len)
{
    if (!out || out_len == 0) {
        return;
    }
    strlcpy(out, s_broker_host[0] ? s_broker_host : "<none>", out_len);
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
        case MQTT_EVENT_CONNECTED:
            s_mqtt_connected = true;
            s_cmd_subscribed = false;
            s_retry_count = 0;
            if (s_reconnect_timer) {
                esp_timer_stop(s_reconnect_timer);
            }
            s_cmd_sub_msg_id = esp_mqtt_client_subscribe(s_client, s_topic_cmd, 1);
            if (s_cmd_sub_msg_id < 0) {
                ESP_LOGE(TAG, "MQTT/TLS connected, but failed to send SUBSCRIBE for %s",
                         s_topic_cmd);
                vesta_led_set_base_state(VESTA_LED_OFFLINE_OR_SETUP);
                vesta_led_pulse_state(VESTA_LED_ERROR, 2000);
                if (s_state_cb) {
                    s_state_cb(VESTA_MQTT_STATE_AUTH_ERROR);
                }
            } else {
                ESP_LOGI(TAG, "MQTT/TLS connected; awaiting SUBACK for %s (QoS 1, msg_id=%d)",
                         s_topic_cmd, s_cmd_sub_msg_id);
            }
            break;

        case MQTT_EVENT_SUBSCRIBED:
            if (s_cmd_sub_msg_id >= 0 && event->msg_id == s_cmd_sub_msg_id) {
                bool has_rc = (event->data != NULL && event->data_len >= 1);
                uint8_t granted_qos = has_rc ? (uint8_t)event->data[0] : 0x80;
                bool sub_err = (event->error_handle &&
                                event->error_handle->error_type == MQTT_ERROR_TYPE_SUBSCRIBE_FAILED);
                if (has_rc && !sub_err && granted_qos <= 2) {
                    s_cmd_subscribed = true;
                    ESP_LOGI(TAG, "SUBACK accepted for %s (msg_id=%d, granted_qos=%u)",
                             s_topic_cmd, event->msg_id, (unsigned)granted_qos);
                    esp_mqtt_client_publish(s_client, s_topic_avail,
                                            "{\"online\":true}", 0, 1, 1);
                    vesta_led_set_base_state(VESTA_LED_CONNECTED);
                    if (s_state_cb) {
                        s_state_cb(VESTA_MQTT_STATE_CONNECTED);
                    }
                } else {
                    s_cmd_subscribed = false;
                    ESP_LOGE(TAG, "SUBACK refused for %s (msg_id=%d, rc=0x%02x) - MQTT/ACL authorization error",
                             s_topic_cmd, event->msg_id, (unsigned)granted_qos);
                    vesta_led_set_base_state(VESTA_LED_OFFLINE_OR_SETUP);
                    vesta_led_pulse_state(VESTA_LED_ERROR, 2500);
                    if (s_state_cb) {
                        s_state_cb(VESTA_MQTT_STATE_AUTH_ERROR);
                    }
                }
            }
            break;

        case MQTT_EVENT_DISCONNECTED:
            s_mqtt_connected = false;
            s_cmd_subscribed = false;
            s_cmd_sub_msg_id = -1;
            vesta_led_set_base_state(VESTA_LED_OFFLINE_OR_SETUP);
            if (s_state_cb) {
                s_state_cb(VESTA_MQTT_STATE_DISCONNECTED);
            }
            if (s_net_ready && s_reconnect_timer) {
                uint32_t delay_ms = compute_mqtt_backoff_ms(s_retry_count++);
                ESP_LOGW(TAG, "MQTT/TLS disconnected; scheduling reconnect in %lu ms",
                         (unsigned long)delay_ms);
                esp_timer_stop(s_reconnect_timer);
                esp_timer_start_once(s_reconnect_timer, (uint64_t)delay_ms * 1000ULL);
            }
            break;

        case MQTT_EVENT_DATA:
            vesta_cmd_handle_message(s_device_id,
                                     event->topic,
                                     event->topic_len,
                                     event->data,
                                     event->data_len,
                                     event->total_data_len,
                                     event->current_data_offset,
                                     event->retain != 0,
                                     vesta_mqtt_publish_resp);
            break;

        case MQTT_EVENT_ERROR:
            ESP_LOGE(TAG, "MQTT/TLS transport error (type=%d, tls_err=0x%x, conn_ret=%d)",
                     event->error_handle ? event->error_handle->error_type : -1,
                     event->error_handle ? event->error_handle->esp_tls_last_esp_err : 0,
                     event->error_handle ? event->error_handle->connect_return_code : -1);
            vesta_led_pulse_state(VESTA_LED_ERROR, 1500);
            if (s_state_cb) {
                s_state_cb(VESTA_MQTT_STATE_ERROR);
            }
            break;

        default:
            break;
    }
}

void vesta_mqtt_stop(void)
{
    if (s_reconnect_timer) {
        esp_timer_stop(s_reconnect_timer);
    }
    if (s_client_lock) {
        xSemaphoreTake(s_client_lock, portMAX_DELAY);
    }
    if (s_client) {
        if (s_started) {
            esp_mqtt_client_stop(s_client);
        }
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
    }
    s_started = false;
    s_mqtt_connected = false;
    s_cmd_subscribed = false;
    s_cmd_sub_msg_id = -1;
    s_retry_count = 0;
    if (s_client_lock) {
        xSemaphoreGive(s_client_lock);
    }
}

esp_err_t vesta_mqtt_configure(const vesta_config_t *cfg, vesta_mqtt_state_cb_t cb)
{
    if (!cfg || !vesta_config_is_valid_mqtts_uri(cfg->mqtt_uri)) {
        ESP_LOGW(TAG, "MQTT/TLS not configured: invalid or missing mqtts:// URI");
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_client_lock) {
        s_client_lock = xSemaphoreCreateMutex();
        if (!s_client_lock) {
            return ESP_ERR_NO_MEM;
        }
    }

    vesta_mqtt_stop();
    s_state_cb = cb;

    strlcpy(s_device_id, cfg->device_id, sizeof(s_device_id));
    vesta_config_format_safe_broker_log(cfg->mqtt_uri, s_broker_host, sizeof(s_broker_host));
    snprintf(s_topic_cmd, sizeof(s_topic_cmd), "vesta/%s/cmd", cfg->device_id);
    snprintf(s_topic_resp, sizeof(s_topic_resp), "vesta/%s/resp", cfg->device_id);
    snprintf(s_topic_avail, sizeof(s_topic_avail), "vesta/%s/availability", cfg->device_id);
    snprintf(s_lwt_payload, sizeof(s_lwt_payload),
             "{\"online\":false,\"reason\":\"lwt\"}");
    strlcpy(s_ca_pem, cfg->mqtt_ca_pem, sizeof(s_ca_pem));

    if (!s_reconnect_timer) {
        const esp_timer_create_args_t timer_args = {
            .callback = mqtt_reconnect_timer_cb,
            .name = "mqtt_reconn",
        };
        ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_reconnect_timer));
    }

    esp_mqtt_client_config_t mqtt_cfg = {
        .broker = {
            .address = {
                .uri = cfg->mqtt_uri,
            },
            .verification = {
                .certificate = (s_ca_pem[0] != '\0') ? s_ca_pem : NULL,
                .crt_bundle_attach = (s_ca_pem[0] != '\0') ? NULL : esp_crt_bundle_attach,
            },
        },
        .credentials = {
            .client_id = cfg->device_id,
            .username = (cfg->mqtt_user[0] != '\0') ? cfg->mqtt_user : NULL,
            .authentication = {
                .password = (cfg->mqtt_pass[0] != '\0') ? cfg->mqtt_pass : NULL,
            },
        },
        .session = {
            .keepalive = 30,
            .disable_clean_session = false,
            .last_will = {
                .topic = s_topic_avail,
                .msg = s_lwt_payload,
                .msg_len = (int)strlen(s_lwt_payload),
                .qos = 1,
                .retain = 1,
            },
        },
        .network = {
            .disable_auto_reconnect = true,
            .timeout_ms = 10000,
        },
        .task = {
            .stack_size = 8192,
        },
    };

    s_client = esp_mqtt_client_init(&mqtt_cfg);
    if (!s_client) {
        return ESP_ERR_NO_MEM;
    }

    ESP_ERROR_CHECK(esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID,
                                                   mqtt_event_handler, NULL));

    /* A03: Never log full broker URI (strip any userinfo/path/query) */
    ESP_LOGI(TAG, "MQTT/TLS client configured (device_id=%s, broker_host=%s, custom_ca=%s)",
             s_device_id, s_broker_host, s_ca_pem[0] ? "yes" : "no");
    return ESP_OK;
}

void vesta_mqtt_on_network_ready(bool ready)
{
    s_net_ready = ready;
    if (!s_client) {
        return;
    }

    if (ready) {
        /* A05: Enforce valid SNTP wall-clock time before opening TLS session */
        if (!vesta_time_is_synced()) {
            ESP_LOGE(TAG, "Refusing MQTT/TLS connection: wall-clock time not synchronized");
            if (s_state_cb) {
                s_state_cb(VESTA_MQTT_STATE_ERROR);
            }
            return;
        }
        s_retry_count = 0;
        if (!s_started) {
            s_started = true;
            esp_mqtt_client_start(s_client);
        } else if (!s_mqtt_connected) {
            esp_mqtt_client_reconnect(s_client);
        }
    } else {
        s_mqtt_connected = false;
        s_cmd_subscribed = false;
        s_cmd_sub_msg_id = -1;
        if (s_reconnect_timer) {
            esp_timer_stop(s_reconnect_timer);
        }
    }
}

bool vesta_mqtt_is_connected(void)
{
    return s_mqtt_connected && s_cmd_subscribed;
}
