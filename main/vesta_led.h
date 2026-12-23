#pragma once

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Contract LED states (single onboard RGB LED under ring diffuser):
 * - azul: conectada e pronta
 * - verde: comando executado
 * - vermelho: erro
 * - roxo: processando
 * - piscando lento: configuracao inicial ou sem rede
 */
typedef enum {
    VESTA_LED_OFFLINE_OR_SETUP = 0, /* Slow blink (provisioning or disconnected) */
    VESTA_LED_CONNECTED,            /* Solid blue */
    VESTA_LED_PROCESSING,           /* Solid purple */
    VESTA_LED_SUCCESS,              /* Solid green */
    VESTA_LED_ERROR,                /* Solid red */
    VESTA_LED_RESET_WARNING,        /* Fast red blink during physical reset hold */
} vesta_led_state_t;

esp_err_t vesta_led_init(void);
void vesta_led_set_base_state(vesta_led_state_t state);
void vesta_led_pulse_state(vesta_led_state_t state, uint32_t duration_ms);
void vesta_led_run_selftest(void);

#ifdef __cplusplus
}
#endif
