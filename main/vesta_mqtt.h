#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "vesta_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    VESTA_MQTT_STATE_DISCONNECTED = 0,
    VESTA_MQTT_STATE_CONNECTED,
    VESTA_MQTT_STATE_ERROR,
    VESTA_MQTT_STATE_AUTH_ERROR,
} vesta_mqtt_state_t;

typedef void (*vesta_mqtt_state_cb_t)(vesta_mqtt_state_t state);

/**
 * Configures (or reconfigures) the outbound-only MQTT over TLS (mqtts://) client:
 * - QoS 1
 * - Last Will & Testament on vesta/<device_id>/availability
 * - Exponential backoff + jitter reconnect
 * - Individual per-device ACL topic namespace
 * - Never logs full broker URI or credentials (A03)
 * - Refuses to connect unless SNTP wall-clock time is synchronized (A05)
 */
esp_err_t vesta_mqtt_configure(const vesta_config_t *cfg, vesta_mqtt_state_cb_t cb);
void vesta_mqtt_stop(void);
void vesta_mqtt_on_network_ready(bool ready);
bool vesta_mqtt_is_connected(void);
esp_err_t vesta_mqtt_publish_resp(const char *json_payload);
void vesta_mqtt_get_broker_host(char *out, size_t out_len);

#ifdef __cplusplus
}
#endif
