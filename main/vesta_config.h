#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VESTA_MAX_SSID_LEN       33
#define VESTA_MAX_WIFI_PASS_LEN  65
#define VESTA_MAX_URI_LEN        192
#define VESTA_MAX_USER_LEN       65
#define VESTA_MAX_PASS_LEN       129
#define VESTA_MAX_DEVICE_ID_LEN  33
#define VESTA_MAX_CA_PEM_LEN     4096

typedef struct {
    bool provisioned; /* Config fields exist in NVS */
    bool confirmed;   /* A02: Wi-Fi + TLS/MQTT binding confirmed at least once */
    char device_id[VESTA_MAX_DEVICE_ID_LEN];
    char wifi_ssid[VESTA_MAX_SSID_LEN];
    char wifi_pass[VESTA_MAX_WIFI_PASS_LEN];
    char mqtt_uri[VESTA_MAX_URI_LEN];
    char mqtt_user[VESTA_MAX_USER_LEN];
    char mqtt_pass[VESTA_MAX_PASS_LEN];
    char mqtt_ca_pem[VESTA_MAX_CA_PEM_LEN];
} vesta_config_t;

esp_err_t vesta_config_init(void);
esp_err_t vesta_config_load(vesta_config_t *out_cfg);
esp_err_t vesta_config_save(const vesta_config_t *cfg, bool confirmed);
esp_err_t vesta_config_mark_confirmed(void);
esp_err_t vesta_config_erase_all(void);

void vesta_config_get_default_device_id(char *out_buf, size_t out_len);
bool vesta_config_is_valid_device_id(const char *device_id);
void vesta_config_get_softap_credentials(char *out_ssid, size_t ssid_len,
                                         char *out_pass, size_t pass_len);
bool vesta_config_is_valid_mqtts_uri(const char *uri);
void vesta_config_format_safe_broker_log(const char *uri, char *out, size_t out_len);

#ifdef __cplusplus
}
#endif
