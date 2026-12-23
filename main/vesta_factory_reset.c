#include "vesta_factory_reset.h"

#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_system.h"
#include "sdkconfig.h"
#include "vesta_config.h"
#include "vesta_led.h"

static const char *TAG = "vesta_reset";

static void factory_reset_task(void *arg)
{
    (void)arg;
    const uint32_t poll_ms = 50;
    const uint32_t warn_ms = 1000;
    const uint32_t hold_ms = (uint32_t)CONFIG_VESTA_FACTORY_RESET_HOLD_MS;
    uint32_t held_ms = 0;
    bool warning_active = false;

    while (true) {
        int level = gpio_get_level((gpio_num_t)CONFIG_VESTA_FACTORY_RESET_GPIO);
        if (level == 0) {
            held_ms += poll_ms;
            if (held_ms >= warn_ms && !warning_active) {
                warning_active = true;
                ESP_LOGW(TAG, "Factory reset button held; keep holding to erase credentials");
            }
            if (warning_active) {
                vesta_led_pulse_state(VESTA_LED_RESET_WARNING, 250);
            }
            if (held_ms >= hold_ms) {
                ESP_LOGW(TAG, "Deliberate physical factory reset triggered (%lu ms)",
                         (unsigned long)held_ms);
                vesta_led_set_base_state(VESTA_LED_ERROR);
                vesta_config_erase_all();
                vTaskDelay(pdMS_TO_TICKS(1000));
                esp_restart();
            }
        } else {
            if (warning_active) {
                ESP_LOGI(TAG, "Factory reset cancelled (button released early)");
                warning_active = false;
            }
            held_ms = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(poll_ms));
    }
}

esp_err_t vesta_factory_reset_init(void)
{
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << CONFIG_VESTA_FACTORY_RESET_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&io_conf);
    if (err != ESP_OK) {
        return err;
    }

    BaseType_t ok = xTaskCreate(factory_reset_task, "vesta_reset", 3072, NULL, 5, NULL);
    if (ok != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Physical factory reset armed on GPIO %d (hold %d ms)",
             CONFIG_VESTA_FACTORY_RESET_GPIO, CONFIG_VESTA_FACTORY_RESET_HOLD_MS);
    return ESP_OK;
}
