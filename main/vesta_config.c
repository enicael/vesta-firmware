#include "vesta_config.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_wifi.h"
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

    /* Dedicated storage NVS partition for persistent dedup/registry */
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

bool vesta_config_is_valid_device_id(const char *device_id)
{
    if (!device_id || strlen(device_id) != 12) {
        return false;
    }
    if (strncmp(device_id, "vesta-", 6) != 0) {
        return false;
    }
    for (size_t i = 6; i < 12; i++) {
        char c = device_id[i];
        bool is_lower_hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!is_lower_hex) {
            return false;
        }
    }
    return true;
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
    if (strncmp(uri, "mqtts://", 8) != 0) {
        return false;
    }
    const char *authority = uri + 8;
    if (authority[0] == '\0' || authority[0] == '/' || authority[0] == ':') {
        return false;
    }
    /* A03: Reject embedded credentials (@), query strings (?), fragments (#), or whitespace */
    for (const char *p = authority; *p != '\0'; p++) {
        if (*p == '@' || *p == '?' || *p == '#' || isspace((unsigned char)*p)) {
            return false;
        }
    }
    return true;
}

void vesta_config_format_safe_broker_log(const char *uri, char *out, size_t out_len)
{
    if (!out || out_len == 0) {
        return;
    }
    if (!uri || uri[0] == '\0') {
        strlcpy(out, "<none>", out_len);
        return;
    }
    const char *start = strstr(uri, "://");
    start = start ? (start + 3) : uri;

    /* Strip any userinfo before '@' as defense-in-depth */
    const char *at = strchr(start, '@');
    const char *slash = strchr(start, '/');
    if (at && (!slash || at < slash)) {
        start = at + 1;
    }

    size_t i = 0;
    while (start[i] != '\0' && start[i] != '/' && start[i] != '?' && start[i] != '#' &&
           i + 1 < out_len) {
        out[i] = start[i];
        i++;
    }
    out[i] = '\0';
    if (out[0] == '\0') {
        strlcpy(out, "<redacted>", out_len);
    }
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
        out_cfg->confirmed = false;
        ESP_LOGI(TAG, "No provisioning config in NVS (device_id=%s)", out_cfg->device_id);
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    char stored_id[VESTA_MAX_DEVICE_ID_LEN] = {0};
    if (nvs_read_str_opt(h, "device_id", stored_id, sizeof(stored_id)) == ESP_OK &&
        stored_id[0] != '\0') {
        if (vesta_config_is_valid_device_id(stored_id)) {
            strlcpy(out_cfg->device_id, stored_id, sizeof(out_cfg->device_id));
        } else {
            ESP_LOGW(TAG, "Stored device_id outside expected pattern vesta-<6 lower hex>; regenerated from hardware: %s",
                     out_cfg->device_id);
        }
    }

    nvs_read_str_opt(h, "wifi_ssid", out_cfg->wifi_ssid, sizeof(out_cfg->wifi_ssid));
    nvs_read_str_opt(h, "wifi_pass", out_cfg->wifi_pass, sizeof(out_cfg->wifi_pass));
    nvs_read_str_opt(h, "mqtt_uri", out_cfg->mqtt_uri, sizeof(out_cfg->mqtt_uri));
    nvs_read_str_opt(h, "mqtt_user", out_cfg->mqtt_user, sizeof(out_cfg->mqtt_user));
    nvs_read_str_opt(h, "mqtt_pass", out_cfg->mqtt_pass, sizeof(out_cfg->mqtt_pass));
    nvs_read_str_opt(h, "mqtt_ca", out_cfg->mqtt_ca_pem, sizeof(out_cfg->mqtt_ca_pem));

    uint8_t confirmed_flag = 0;
    if (nvs_get_u8(h, "confirmed", &confirmed_flag) != ESP_OK) {
        confirmed_flag = 0;
    }
    nvs_close(h);

    out_cfg->provisioned = (out_cfg->wifi_ssid[0] != '\0') &&
                           vesta_config_is_valid_mqtts_uri(out_cfg->mqtt_uri);
    out_cfg->confirmed = out_cfg->provisioned && (confirmed_flag == 1);

    /* Security rule (A03): never log passwords, tokens, or full broker URIs */
    ESP_LOGI(TAG, "Config loaded: provisioned=%s confirmed=%s device_id=%s custom_ca=%s",
             out_cfg->provisioned ? "yes" : "no",
             out_cfg->confirmed ? "yes" : "no",
             out_cfg->device_id,
             out_cfg->mqtt_ca_pem[0] ? "yes" : "no");

    return ESP_OK;
}

esp_err_t vesta_config_save(const vesta_config_t *cfg, bool confirmed)
{
    if (!cfg || !vesta_config_is_valid_device_id(cfg->device_id) ||
        cfg->wifi_ssid[0] == '\0' || !vesta_config_is_valid_mqtts_uri(cfg->mqtt_uri)) {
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
    if (err == ESP_OK) err = nvs_set_u8(h, "confirmed", confirmed ? 1 : 0);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Provisioning config saved to NVS (device_id=%s, confirmed=%s)",
                 cfg->device_id, confirmed ? "yes" : "no");
    }
    return err;
}

esp_err_t vesta_config_mark_confirmed(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(h, "confirmed", 1);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Provisioning binding marked CONFIRMED in NVS");
    }
    return err;
}

esp_err_t vesta_config_erase_all(void)
{
    /*
     * A04: Erase ALL persistence sources for credentials:
     * 1. Clear Wi-Fi driver's persisted config (nvs.net80211) via esp_wifi_restore()
     * 2. Stop Wi-Fi so driver cannot rewrite NVS during erase
     * 3. Erase entire default 'nvs' partition (vesta_cfg + nvs.net80211 + any driver keys)
     * 4. Erase entire 'storage' partition (dedup/registry)
     * 5. Verify both vesta_cfg and nvs.net80211 are absent before returning ESP_OK
     */
    esp_err_t wifi_err = esp_wifi_restore();
    if (wifi_err != ESP_OK && wifi_err != ESP_ERR_WIFI_NOT_INIT) {
        ESP_LOGE(TAG, "esp_wifi_restore failed: %s", esp_err_to_name(wifi_err));
        return wifi_err;
    }

    esp_err_t stop_err = esp_wifi_stop();
    if (stop_err != ESP_OK && stop_err != ESP_ERR_WIFI_NOT_INIT &&
        stop_err != ESP_ERR_WIFI_NOT_STARTED) {
        ESP_LOGE(TAG, "esp_wifi_stop failed during reset: %s", esp_err_to_name(stop_err));
        return stop_err;
    }

    esp_err_t err = nvs_flash_deinit();
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_INITIALIZED) {
        ESP_LOGE(TAG, "nvs_flash_deinit failed: %s", esp_err_to_name(err));
        return err;
    }

    err = nvs_flash_erase();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_erase (default nvs) failed: %s", esp_err_to_name(err));
        return err;
    }

    err = nvs_flash_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init after erase failed: %s", esp_err_to_name(err));
        return err;
    }

    err = nvs_flash_deinit_partition("storage");
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_INITIALIZED) {
        ESP_LOGE(TAG, "nvs_flash_deinit_partition(storage) failed: %s", esp_err_to_name(err));
        return err;
    }

    err = nvs_flash_erase_partition("storage");
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_erase_partition(storage) failed: %s", esp_err_to_name(err));
        return err;
    }

    err = nvs_flash_init_partition("storage");
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init_partition(storage) failed: %s", esp_err_to_name(err));
        return err;
    }

    /* Explicit post-erase verification */
    nvs_handle_t verify_h;
    esp_err_t check_cfg = nvs_open(NVS_NAMESPACE, NVS_READONLY, &verify_h);
    if (check_cfg == ESP_OK) {
        nvs_close(verify_h);
        ESP_LOGE(TAG, "Verification failed: vesta_cfg namespace still exists after erase");
        return ESP_FAIL;
    }
    if (check_cfg != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(TAG, "Verification error checking vesta_cfg: %s", esp_err_to_name(check_cfg));
        return check_cfg;
    }

    esp_err_t check_wifi = nvs_open("nvs.net80211", NVS_READONLY, &verify_h);
    if (check_wifi == ESP_OK) {
        nvs_close(verify_h);
        ESP_LOGE(TAG, "Verification failed: nvs.net80211 namespace still exists after erase");
        return ESP_FAIL;
    }
    if (check_wifi != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(TAG, "Verification error checking nvs.net80211: %s", esp_err_to_name(check_wifi));
        return check_wifi;
    }

    esp_err_t check_dedup = nvs_open_from_partition("storage", "vesta_dedup",
                                                    NVS_READONLY, &verify_h);
    if (check_dedup == ESP_OK) {
        nvs_close(verify_h);
        ESP_LOGE(TAG, "Verification failed: storage/vesta_dedup still exists after erase");
        return ESP_FAIL;
    }
    if (check_dedup != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(TAG, "Verification error checking storage/vesta_dedup: %s",
                 esp_err_to_name(check_dedup));
        return check_dedup;
    }

    ESP_LOGW(TAG, "Factory reset verified: default NVS (incl. Wi-Fi driver) and storage erased");
    return ESP_OK;
}
