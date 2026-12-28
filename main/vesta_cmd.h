#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Closed set of response states per Vesta v0.1 specification.
 */
typedef enum {
    VESTA_CMD_STATUS_RECEIVED = 0,
    VESTA_CMD_STATUS_PROCESSING,
    VESTA_CMD_STATUS_SUCCESS,
    VESTA_CMD_STATUS_UNVERIFIED,
    VESTA_CMD_STATUS_FAILED,
    VESTA_CMD_STATUS_TIMEOUT,
    VESTA_CMD_STATUS_REJECTED,
    VESTA_CMD_STATUS_DUPLICATE,
} vesta_cmd_status_t;

/**
 * Closed allowlist of v0.1 commands (physical-only factory reset is NEVER a remote command).
 */
typedef enum {
    VESTA_CMD_UNKNOWN = 0,
    VESTA_CMD_SYSTEM_STATUS,
    VESTA_CMD_DEVICE_DISCOVER,
    VESTA_CMD_DEVICE_PRESENCE,
    VESTA_CMD_DEVICE_WAKE,
    VESTA_CMD_DEVICE_POWER_ON,
    VESTA_CMD_DEVICE_POWER_OFF,
    VESTA_CMD_DEVICE_APP_OPEN,
    VESTA_CMD_DEVICE_MEDIA,
    VESTA_CMD_FIRMWARE_UPDATE,
} vesta_cmd_type_t;

typedef struct {
    int version;
    char command_id[65];
    char vesta_id[33];
    char command_name[33];
    vesta_cmd_type_t command_type;
    char target[65];
    uint32_t timeout_ms;
    int64_t expires_at;
} vesta_cmd_envelope_t;

typedef esp_err_t (*vesta_cmd_publish_fn_t)(const char *json_payload);

const char *vesta_cmd_status_to_str(vesta_cmd_status_t status);

/**
 * Initializes the asynchronous command worker queue and task so MQTT_EVENT_DATA
 * never executes command parsing/persistence/operations inline.
 */
esp_err_t vesta_cmd_init(void);

/**
 * Enqueues an incoming MQTT command payload bound to the authenticated channel
 * identity (channel_vesta_id) for asynchronous validation and execution.
 */
void vesta_cmd_handle_message(const char *channel_vesta_id,
                              const char *topic,
                              int topic_len,
                              const char *data,
                              int data_len,
                              int total_data_len,
                              int current_offset,
                              bool retain,
                              vesta_cmd_publish_fn_t publish_fn);

#ifdef __cplusplus
}
#endif
