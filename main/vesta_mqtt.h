#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "vesta_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Starts outbound-only MQTT over TLS (mqtts://) client:
 * - QoS 1
 * - Last Will & Testament on vesta/<device_id>/availability
 * - Exponential backoff + jitter reconnect
 * - Individual per-device ACL topic namespace
 */
esp_err_t vesta_mqtt_start(const vesta_config_t *cfg);
void vesta_mqtt_on_wifi_state(bool wifi_connected);
bool vesta_mqtt_is_connected(void);

#ifdef __cplusplus
}
#endif
