#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Closed set of Chromecast local media actions.
 */
typedef enum {
    VESTA_CAST_ACTION_PLAY = 0,
    VESTA_CAST_ACTION_STOP,
} vesta_cast_action_t;

/**
 * Fixed flash (.rodata) catalog of allowed Chromecast demo media items.
 * Zero arbitrary URLs, zero free text, zero string interpolation.
 */
typedef enum {
    VESTA_CAST_MEDIA_DEMO_VIDEO = 0,
    VESTA_CAST_MEDIA_DEMO_SHORT,
    VESTA_CAST_MEDIA_DEMO_AUDIO,
} vesta_cast_media_t;

typedef enum {
    VESTA_CAST_RES_CONFIRMED = 0,
    VESTA_CAST_RES_UNREACHABLE,
    VESTA_CAST_RES_UNVERIFIED,
    VESTA_CAST_RES_TIMEOUT,
    VESTA_CAST_RES_ERROR,
} vesta_cast_result_t;

typedef struct {
    vesta_cast_result_t result;
    bool state_confirmed;
    char initial_state[24]; /* "idle", "playing_app", "unknown" */
    char final_state[24];   /* "playing", "stopped", "buffering", "idle", "unknown" */
} vesta_cast_exec_report_t;

const char *vesta_cast_action_to_str(vesta_cast_action_t action);
bool vesta_cast_parse_action(const char *str, vesta_cast_action_t *out_action);

const char *vesta_cast_media_to_id(vesta_cast_media_t media);
const char *vesta_cast_media_to_title(vesta_cast_media_t media);
bool vesta_cast_parse_media(const char *str, vesta_cast_media_t *out_media);

/**
 * Executes a closed Cast v2 action (play fixed flash media or stop) on a local
 * Chromecast (TLS TCP 8009), checking receiver state first and confirming final
 * playback/stop state directly from the Chromecast.
 *
 * Privacy: target_ipv4_net stays strictly in local RAM and is never logged.
 */
void vesta_cast_execute(uint32_t target_ipv4_net,
                        vesta_cast_action_t action,
                        vesta_cast_media_t media,
                        int64_t deadline_us,
                        vesta_cast_exec_report_t *out_report);

#ifdef __cplusplus
}
#endif
