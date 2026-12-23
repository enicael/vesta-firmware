#include "vesta_config.h"

#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_mac.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "mbedtls/sha256.h"
#include "sdkconfig.h"

static const char *TAG = "vesta_cfg";
static const char *NVS_NAMESPACE = "vesta_cfg";

static esp_err_t nvs_read_str_opt(nvs_handle_t h, const char *key, char *buf, size_t buf_len)
{
    size_t required = buf_len;
    esp_err_t err = nvs_get_str(h, key, buf, &required);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        buf[0] = '\0';
        return ESP_OK;
    }
    return err;
}

esp_err_t vesta_config_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Default NVS partition truncated/outdated; reinitializing");
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        return err;
    }

    /* Also initialize dedicated storage NVS partition for persistent dedup/registry */
    err = nvs_flash_init_partition("storage");
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Storage NVS partition truncated/outdated; reinitializing");
        ESP_ERROR_CHECK(nvs_flash_erase_partition("storage"));
        err = nvs_flash_init_partition("storage");
    }
    return err;
}

void vesta_config_get_default_device_id(char *out_buf, size_t out_len)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(out_buf, out_len, "vesta-%02x%02x%02x", mac[3], mac[4], mac[5]);
}

void vesta_config_get_softap_credentials(char *out_ssid, size_t ssid_len,
                                         char *out_pass, size_t pass_len)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(out_ssid, ssid_len, "Vesta-Setup-%02X%02X", mac[4], mac[5]);

    if (strlen(CONFIG_VESTA_SOFTAP_PASSWORD) >= 8) {
        strlcpy(out_pass, CONFIG_VESTA_SOFTAP_PASSWORD, pass_len);
        return;
    }

    /*
     * Individual per-device SoftAP password derived from hardware MAC.
     * Never logged to UART. In production, provisioned at factory and printed
     * on the unit's physical setup card/QR.
     */
    const char *domain = "vesta-softap-v0";
    uint8_t hash[32] = {0};
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, (const unsigned char *)domain, strlen(domain));
    mbedtls_sha256_update(&ctx, mac, sizeof(mac));
    mbedtls_sha256_finish(&ctx, hash);
    mbedtls_sha256_free(&ctx);

    static const char alphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    size_t target = (pass_len > 13) ? 12 : (pass_len - 1);
    for (size_t i = 0; i < target; i++) {
        out_pass[i] = alphabet[hash[i] % (sizeof(alphabet) - 1)];
    }
    out_pass[target] = '\0';
}

bool vesta_config_is_valid_mqtts_uri(const char *uri)
{
    if (!uri) {
        return false;
    }
    return strncmp(uri, "mqtts://", 8) == 0 && strlen(uri) > 10;
}

esp_err_t vesta_config_load(vesta_config_t *out_cfg)
{
    if (!out_cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out_cfg, 0, sizeof(*out_cfg));
    vesta_config_get_default_device_id(out_cfg->device_id, sizeof(out_cfg->device_id));

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        out_cfg->provisioned = false;
        ESP_LOGI(TAG, "No provisioning config in NVS (device_id=%s)", out_cfg->device_id);
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    char stored_id[VESTA_MAX_DEVICE_ID_LEN] = {0};
    if (nvs_read_str_opt(h, "device_id", stored_id, sizeof(stored_id)) == ESP_OK && stored_id[0] != '\0') {
        strlcpy(out_cfg->device_id, stored_id, sizeof(out_cfg->device_id));
    }

    nvs_read_str_opt(h, "wifi_ssid", out_cfg->wifi_ssid, sizeof(out_cfg->wifi_ssid));
    nvs_read_str_opt(h, "wifi_pass", out_cfg->wifi_pass, sizeof(out_cfg->wifi_pass));
    nvs_read_str_opt(h, "mqtt_uri", out_cfg->mqtt_uri, sizeof(out_cfg->mqtt_uri));
    nvs_read_str_opt(h, "mqtt_user", out_cfg->mqtt_user, sizeof(out_cfg->mqtt_user));
    nvs_read_str_opt(h, "mqtt_pass", out_cfg->mqtt_pass, sizeof(out_cfg->mqtt_pass));
    nvs_read_str_opt(h, "mqtt_ca", out_cfg->mqtt_ca_pem, sizeof(out_cfg->mqtt_ca_pem));
    nvs_close(h);

    out_cfg->provisioned = (out_cfg->wifi_ssid[0] != '\0') &&
                           vesta_config_is_valid_mqtts_uri(out_cfg->mqtt_uri);

    /* Security rule: never log passwords, tokens, or secrets */
    ESP_LOGI(TAG, "Config loaded: provisioned=%s device_id=%s ssid_set=%s mqtts_uri_set=%s custom_ca=%s",
             out_cfg->provisioned ? "yes" : "no",
             out_cfg->device_id,
             out_cfg->wifi_ssid[0] ? "yes" : "no",
             out_cfg->mqtt_uri[0] ? "yes" : "no",
             out_cfg->mqtt_ca_pem[0] ? "yes" : "no");

    return ESP_OK;
}

esp_err_t vesta_config_save(const vesta_config_t *cfg)
{
    if (!cfg || cfg->wifi_ssid[0] == '\0' || !vesta_config_is_valid_mqtts_uri(cfg->mqtt_uri)) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_set_str(h, "device_id", cfg->device_id);
    if (err == ESP_OK) err = nvs_set_str(h, "wifi_ssid", cfg->wifi_ssid);
    if (err == ESP_OK) err = nvs_set_str(h, "wifi_pass", cfg->wifi_pass);
    if (err == ESP_OK) err = nvs_set_str(h, "mqtt_uri", cfg->mqtt_uri);
    if (err == ESP_OK) err = nvs_set_str(h, "mqtt_user", cfg->mqtt_user);
    if (err == ESP_OK) err = nvs_set_str(h, "mqtt_pass", cfg->mqtt_pass);
    if (err == ESP_OK) err = nvs_set_str(h, "mqtt_ca", cfg->mqtt_ca_pem);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Provisioning config saved to NVS (device_id=%s)", cfg->device_id);
    }
    return err;
}

esp_err_t vesta_config_erase_all(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_erase_all(h);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        nvs_close(h);
    } else if (err == ESP_ERR_NVS_NOT_FOUND) {
        err = ESP_OK;
    }

    /* Also wipe persistent dedup/registry storage on factory reset */
    esp_err_t storage_err = nvs_flash_erase_partition("storage");
    if (storage_err == ESP_OK) {
        storage_err = nvs_flash_init_partition("storage");
    }

    ESP_LOGW(TAG, "Factory reset wiped local credentials and bindings");
    return (err != ESP_OK) ? err : storage_err;
}
