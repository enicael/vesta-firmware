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
    VESTA_CAST_STREAM_BUFFERED = 0,
    VESTA_CAST_STREAM_LIVE,
} vesta_cast_stream_type_t;

typedef enum {
    VESTA_CAST_MEDIA_TYPE_AUDIO = 0,
    VESTA_CAST_MEDIA_TYPE_VIDEO,
} vesta_cast_media_type_t;

/**
 * Typed media item resolved by the gateway from the owner's library.
 * Always bound to a fixed flash catalog entry (no free URLs or arbitrary addresses).
 */
typedef struct {
    bool has_item_id;
    char item_id[65];
    char title[65];
    vesta_cast_media_t catalog_media;
    vesta_cast_media_type_t media_type;
    vesta_cast_stream_type_t stream_type;
} vesta_cast_resolved_item_t;

typedef enum {
    VESTA_CAST_RES_CONFIRMED = 0,
    VESTA_CAST_RES_UNREACHABLE,
    VESTA_CAST_RES_RECEIVER_FAILED,
    VESTA_CAST_RES_LOAD_FAILED,
    VESTA_CAST_RES_UNVERIFIED,
    VESTA_CAST_RES_TIMEOUT,
    VESTA_CAST_RES_ERROR,
} vesta_cast_result_t;

typedef struct {
    vesta_cast_result_t result;
    bool state_confirmed;
    char initial_state[24]; /* "idle", "playing_app", "unknown" */
    char final_state[24];   /* "playing", "stopped", "buffering", "idle", "load_failed", "unknown" */
} vesta_cast_exec_report_t;

const char *vesta_cast_action_to_str(vesta_cast_action_t action);
bool vesta_cast_parse_action(const char *str, vesta_cast_action_t *out_action);

const char *vesta_cast_media_to_id(vesta_cast_media_t media);
const char *vesta_cast_media_to_title(vesta_cast_media_t media);
const char *vesta_cast_media_to_type_str(vesta_cast_media_t media);
const char *vesta_cast_media_to_mime(vesta_cast_media_t media);
const char *vesta_cast_stream_type_to_str(vesta_cast_stream_type_t st);
bool vesta_cast_parse_media(const char *str, vesta_cast_media_t *out_media);
void vesta_cast_init_default_item(vesta_cast_media_t media, vesta_cast_resolved_item_t *out_item);
void vesta_cast_sanitize_title(const char *raw, const char *fallback, char *out, size_t out_len);

/**
 * Executes a closed Cast v2 action (play fixed/typed media item or stop) on a local
 * Chromecast (TLS TCP 8009), checking receiver state first and confirming final
 * playback/stop state directly from the Chromecast.
 *
 * Privacy: target_ipv4_net and media URL stay strictly internal and are never logged.
 */
void vesta_cast_execute(uint32_t target_ipv4_net,
                        vesta_cast_action_t action,
                        const vesta_cast_resolved_item_t *item,
                        int64_t deadline_us,
                        vesta_cast_exec_report_t *out_report);

#ifdef __cplusplus
}
#endif
