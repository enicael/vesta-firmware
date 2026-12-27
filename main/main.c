#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "mbedtls/platform_util.h"
#include "vesta_cmd.h"
#include "vesta_config.h"
#include "vesta_dedup.h"
#include "vesta_discovery.h"
#include "vesta_factory_reset.h"
#include "vesta_led.h"
#include "vesta_mqtt.h"
#include "vesta_time.h"
#include "vesta_version.h"
#include "vesta_wifi.h"

static const char *TAG = "vesta_main";

static bool s_binding_confirmed = false;
static TaskHandle_t s_net_gate_task = NULL;

static void on_mqtt_state_change(vesta_mqtt_state_t state)
{
    if (state == VESTA_MQTT_STATE_CONNECTED) {
        if (!s_binding_confirmed) {
            esp_err_t err = vesta_config_mark_confirmed();
            if (err == ESP_OK) {
                s_binding_confirmed = true;
                vesta_wifi_confirm_and_close_softap();
            } else {
                ESP_LOGE(TAG, "Failed to persist confirmed binding flag: %s",
                         esp_err_to_name(err));
            }
        }
    } else if (state == VESTA_MQTT_STATE_AUTH_ERROR && vesta_wifi_is_setup_active()) {
        vesta_wifi_set_prov_state(
            VESTA_PROV_MQTT_AUTH_FAILED,
            "Erro de autorizacao MQTT/ACL: assinatura do topico de comandos recusada pelo broker. Confira usuario, senha e ACL.");
    } else if (state == VESTA_MQTT_STATE_ERROR && vesta_wifi_is_setup_active()) {
        vesta_wifi_set_prov_state(
            VESTA_PROV_MQTT_FAILED,
            "Falha ao autenticar/conectar no broker MQTT/TLS. Confira endereco, usuario, senha e TLS.");
    }
}

static esp_err_t on_provisioning_apply(const vesta_config_t *pending_cfg)
{
    return vesta_mqtt_configure(pending_cfg, on_mqtt_state_change);
}

/*
 * A05: Gate MQTT/TLS connection behind SNTP wall-clock synchronization so
 * mbedTLS certificate temporal validation (notBefore/notAfter) is active.
 */
static void network_time_gate_task(void *arg)
{
    (void)arg;
    vesta_time_start_sync();

    while (vesta_wifi_is_connected()) {
        if (vesta_time_wait_synced(15000)) {
            if (vesta_wifi_is_setup_active()) {
                vesta_wifi_set_prov_state(
                    VESTA_PROV_TESTING_MQTT,
                    "Relogio sincronizado. Conectando ao broker MQTT/TLS...");
            }
            vesta_mqtt_on_network_ready(true);
            break;
        }

        ESP_LOGE(TAG, "SNTP time sync timed out; withholding MQTT/TLS to preserve TLS temporal check");
        vesta_led_pulse_state(VESTA_LED_ERROR, 2000);
        if (vesta_wifi_is_setup_active()) {
            vesta_wifi_set_prov_state(
                VESTA_PROV_TIME_SYNC_FAILED,
                "Nao foi possivel sincronizar horario (NTP) para validar certificado TLS. Verifique acesso a internet.");
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10000));
        vesta_time_start_sync();
    }

    s_net_gate_task = NULL;
    vTaskDelete(NULL);
}

static void on_wifi_state_change(bool connected)
{
    if (connected) {
        if (!s_net_gate_task) {
            xTaskCreate(network_time_gate_task, "vesta_time_gate", 4096, NULL, 5, &s_net_gate_task);
        }
    } else {
        vesta_mqtt_on_network_ready(false);
    }
}

static void confirm_ota_if_healthy(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t ota_state;
    if (running && esp_ota_get_state_partition(running, &ota_state) == ESP_OK) {
        if (ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
            ESP_LOGI(TAG, "Pending OTA image passed boot health checks; confirming");
            esp_ota_mark_app_valid_cancel_rollback();
        }
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "=== Projeto Vesta Firmware %s (%s) ===",
             VESTA_FIRMWARE_VERSION, VESTA_HARDWARE_TARGET);

    /* 1. Single onboard RGB LED */
    ESP_ERROR_CHECK(vesta_led_init());
    vesta_led_set_base_state(VESTA_LED_OFFLINE_OR_SETUP);

    /* 2. NVS, persistent storage partition (deduplication store), discovery & command worker */
    ESP_ERROR_CHECK(vesta_config_init());
    ESP_ERROR_CHECK(vesta_dedup_init());
    ESP_ERROR_CHECK(vesta_discovery_init());
    ESP_ERROR_CHECK(vesta_cmd_init());

    /* 3. Physical-only factory reset (BOOT button long-press) */
    ESP_ERROR_CHECK(vesta_factory_reset_init());

    /* 4. Load provisioning config on heap (A01: keep stacks lean) */
    vesta_config_t *cfg = calloc(1, sizeof(vesta_config_t));
    ESP_ERROR_CHECK(cfg ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(vesta_config_load(cfg));
    s_binding_confirmed = cfg->confirmed;

    /* 5. Prepare outbound MQTT/TLS client if confirmed */
    if (cfg->confirmed) {
        ESP_ERROR_CHECK(vesta_mqtt_configure(cfg, on_mqtt_state_change));
    }

    /* 6. Start Wi-Fi STA (if confirmed) or APSTA quick setup (if unprovisioned/pending) */
    ESP_ERROR_CHECK(vesta_wifi_start(cfg, on_wifi_state_change, on_provisioning_apply));

    /* Zeroize and free config buffer from heap */
    mbedtls_platform_zeroize(cfg, sizeof(*cfg));
    free(cfg);

    /* 7. Confirm pending OTA image only after core subsystems initialized cleanly */
    confirm_ota_if_healthy();
}
