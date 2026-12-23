#include "vesta_time.h"

#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"

static const char *TAG = "vesta_time";
static bool s_sntp_initialized = false;

static void time_sync_cb(struct timeval *tv)
{
    (void)tv;
    time_t now = 0;
    struct tm tm_utc = {0};
    time(&now);
    gmtime_r(&now, &tm_utc);
    char iso[32] = {0};
    strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
    ESP_LOGI(TAG, "SNTP clock synchronized: %s", iso);
}

bool vesta_time_is_synced(void)
{
    time_t now = 0;
    time(&now);
    return ((int64_t)now >= VESTA_TIME_MIN_VALID_EPOCH);
}

esp_err_t vesta_time_start_sync(void)
{
    if (s_sntp_initialized) {
        if (!vesta_time_is_synced()) {
            esp_sntp_restart();
        }
        return ESP_OK;
    }

    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(
        3,
        ESP_SNTP_SERVER_LIST("a.st1.ntp.br", "pool.ntp.org", "time.cloudflare.com")
    );
    config.sync_cb = time_sync_cb;
    config.start = true;

    esp_err_t err = esp_netif_sntp_init(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize SNTP: %s", esp_err_to_name(err));
        return err;
    }

    s_sntp_initialized = true;
    ESP_LOGI(TAG, "SNTP sync started (a.st1.ntp.br, pool.ntp.org, time.cloudflare.com)");
    return ESP_OK;
}

bool vesta_time_wait_synced(uint32_t timeout_ms)
{
    if (vesta_time_is_synced()) {
        return true;
    }

    const uint32_t step_ms = 250;
    uint32_t waited = 0;
    while (waited < timeout_ms) {
        if (vesta_time_is_synced()) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(step_ms));
        waited += step_ms;
    }

    return vesta_time_is_synced();
}
