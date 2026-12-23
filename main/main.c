#include <stdbool.h>
#include <string.h>
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "vesta_config.h"
#include "vesta_factory_reset.h"
#include "vesta_led.h"
#include "vesta_mqtt.h"
#include "vesta_version.h"
#include "vesta_wifi.h"

static const char *TAG = "vesta_main";

static void on_wifi_state_change(bool connected)
{
    vesta_mqtt_on_wifi_state(connected);
}

static void confirm_ota_if_healthy(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state;
    if (running && esp_ota_get_state_partition(running, &ota_state) == ESP_OK) {
        if (ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
            ESP_LOGI(TAG, "Pending OTA image passed Stage 1 boot health checks; confirming");
            esp_ota_mark_app_valid_cancel_rollback();
        }
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "=== Projeto Vesta Firmware %s (%s) ===",
             VESTA_FIRMWARE_VERSION, VESTA_HARDWARE_TARGET);

    /* 1. Single onboard RGB LED (first subsystem so user always has visual feedback) */
    ESP_ERROR_CHECK(vesta_led_init());
    vesta_led_set_base_state(VESTA_LED_OFFLINE_OR_SETUP);

    /* 2. NVS & persistent storage partition */
    ESP_ERROR_CHECK(vesta_config_init());

    /* 3. Physical-only factory reset (BOOT button long-press) */
    ESP_ERROR_CHECK(vesta_factory_reset_init());

    /* 4. Load provisioning config (never logs credentials) */
    vesta_config_t cfg;
    ESP_ERROR_CHECK(vesta_config_load(&cfg));

    /* 5. Prepare outbound MQTT/TLS client if provisioned */
    if (cfg.provisioned) {
        ESP_ERROR_CHECK(vesta_mqtt_start(&cfg));
    }

    /* 6. Start Wi-Fi STA (or temporary SoftAP quick setup if not provisioned) */
    ESP_ERROR_CHECK(vesta_wifi_start(&cfg, on_wifi_state_change));

    /* Clear sensitive fields from main stack after subsystems copied them */
    memset(&cfg, 0, sizeof(cfg));

    /* 7. Confirm pending OTA image only after core subsystems initialized cleanly */
    confirm_ota_if_healthy();
}
