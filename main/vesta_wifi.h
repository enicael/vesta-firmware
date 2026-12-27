#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "vesta_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    VESTA_PROV_IDLE = 0,
    VESTA_PROV_TESTING_WIFI,
    VESTA_PROV_WIFI_AUTH_FAILED,
    VESTA_PROV_SYNCING_TIME,
    VESTA_PROV_TIME_SYNC_FAILED,
    VESTA_PROV_TESTING_MQTT,
    VESTA_PROV_MQTT_FAILED,
    VESTA_PROV_MQTT_AUTH_FAILED,
    VESTA_PROV_CONFIRMED,
} vesta_prov_state_t;

typedef void (*vesta_wifi_event_cb_t)(bool connected);
typedef esp_err_t (*vesta_prov_apply_cb_t)(const vesta_config_t *pending_cfg);

/**
 * Starts Wi-Fi in STA-only mode (if cfg->confirmed == true) or temporary
 * SoftAP+STA quick-setup mode (if unprovisioned or pending validation).
 *
 * A02: SoftAP remains active during provisioning validation so wrong Wi-Fi
 * passwords or broker credentials can be corrected without physical reset.
 * Call vesta_wifi_confirm_and_close_softap() only after MQTT/TLS confirms.
 */
esp_err_t vesta_wifi_start(const vesta_config_t *cfg,
                           vesta_wifi_event_cb_t wifi_cb,
                           vesta_prov_apply_cb_t prov_apply_cb);

void vesta_wifi_set_prov_state(vesta_prov_state_t state, const char *detail);
void vesta_wifi_confirm_and_close_softap(void);
bool vesta_wifi_is_connected(void);
bool vesta_wifi_is_setup_active(void);

typedef struct {
    bool connected;
    bool softap_active;
    char mode[16];
    char ip[16];
    int rssi_dbm;
    uint8_t channel;
} vesta_wifi_status_t;

esp_err_t vesta_wifi_get_status(vesta_wifi_status_t *out);

#ifdef __cplusplus
}
#endif
