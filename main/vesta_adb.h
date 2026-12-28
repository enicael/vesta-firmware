#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Closed set of allowed Fire TV Stick local actions (no free shell, no arbitrary commands).
 */
typedef enum {
    VESTA_FIRETV_ACTION_WAKE = 0,
    VESTA_FIRETV_ACTION_UP,
    VESTA_FIRETV_ACTION_DOWN,
    VESTA_FIRETV_ACTION_LEFT,
    VESTA_FIRETV_ACTION_RIGHT,
    VESTA_FIRETV_ACTION_SELECT,
    VESTA_FIRETV_ACTION_BACK,
    VESTA_FIRETV_ACTION_HOME,
} vesta_firetv_action_t;

typedef enum {
    VESTA_FIRETV_APP_PRIME_VIDEO = 0,
    VESTA_FIRETV_APP_PARAMOUNT,
} vesta_firetv_app_t;

typedef enum {
    VESTA_ADB_RES_CONFIRMED = 0,
    VESTA_ADB_RES_AUTH_REQUIRED,
    VESTA_ADB_RES_UNREACHABLE,
    VESTA_ADB_RES_UNVERIFIED,
    VESTA_ADB_RES_TIMEOUT,
    VESTA_ADB_RES_ERROR,
} vesta_adb_result_t;

typedef struct {
    vesta_adb_result_t result;
    bool adb_authorized;
    bool state_confirmed;
    bool woke_before_exec;
    char initial_state[24]; /* power state observed before executing */
    char power_state[24];   /* "awake", "asleep", "dozing", "unknown" */
    char confirmed_app[32];
} vesta_adb_exec_report_t;

const char *vesta_firetv_action_to_str(vesta_firetv_action_t action);
bool vesta_firetv_parse_action(const char *str, vesta_firetv_action_t *out_action);

const char *vesta_firetv_app_to_id(vesta_firetv_app_t app);
const char *vesta_firetv_app_to_display_name(vesta_firetv_app_t app);
bool vesta_firetv_parse_app(const char *str, vesta_firetv_app_t *out_app);

/**
 * Loads or generates (once, persisted in NVS 'storage' partition) the device's
 * RSA-2048 ADB keypair. Private key is never logged.
 */
esp_err_t vesta_adb_ensure_key(void);

/**
 * Executes a single closed Fire TV Stick action over local ADB (TCP 5555)
 * and verifies real device power state before returning CONFIRMED.
 *
 * Privacy: target_ipv4_net stays strictly in local RAM and is never logged.
 */
void vesta_adb_execute_firetv_action(uint32_t target_ipv4_net,
                                     vesta_firetv_action_t action,
                                     int64_t deadline_us,
                                     vesta_adb_exec_report_t *out_report);

/**
 * Launches a fixed allowlisted app from flash (.rodata) on Fire TV Stick over
 * local ADB (TCP 5555) and verifies foreground app state before returning CONFIRMED.
 */
void vesta_adb_open_firetv_app(uint32_t target_ipv4_net,
                               vesta_firetv_app_t app,
                               int64_t deadline_us,
                               vesta_adb_exec_report_t *out_report);

#ifdef __cplusplus
}
#endif
