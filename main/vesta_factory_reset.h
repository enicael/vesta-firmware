#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Starts physical-only factory reset monitor on CONFIG_VESTA_FACTORY_RESET_GPIO.
 * Deliberate gesture: hold button continuously for CONFIG_VESTA_FACTORY_RESET_HOLD_MS.
 * There is intentionally no remote factory reset command.
 */
esp_err_t vesta_factory_reset_init(void);

#ifdef __cplusplus
}
#endif
