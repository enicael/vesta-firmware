#pragma once

#include <stdbool.h>
#include "esp_err.h"
#include "vesta_config.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*vesta_wifi_event_cb_t)(bool connected);

/**
 * Starts Wi-Fi in STA mode (if provisioned) or temporary SoftAP quick-setup
 * mode (if not provisioned). SoftAP is never active in STA mode and is torn
 * down immediately after provisioning completes.
 */
esp_err_t vesta_wifi_start(const vesta_config_t *cfg, vesta_wifi_event_cb_t cb);
bool vesta_wifi_is_connected(void);

#ifdef __cplusplus
}
#endif
