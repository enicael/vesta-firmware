#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    VESTA_XBOX_RES_CONFIRMED = 0,
    VESTA_XBOX_RES_NEEDS_LEARN,
    VESTA_XBOX_RES_UNVERIFIED,
    VESTA_XBOX_RES_TIMEOUT,
    VESTA_XBOX_RES_ERROR,
} vesta_xbox_result_t;

typedef struct {
    vesta_xbox_result_t result;
    bool state_confirmed;
    bool woke_before_exec;
    bool live_id_known;
    char initial_state[24]; /* "awake", "asleep_or_off" */
    char final_state[24];   /* "awake", "unconfirmed", "unknown" */
} vesta_xbox_wake_report_t;

/**
 * Inspects a raw Xbox Discovery Response (UDP 5050, header 0xdd 0x01) and,
 * if a valid 16-char uppercase hex Live ID is present, persists it in the
 * NVS 'storage' partition (namespace 'vesta_xbox') for future local wake.
 * Never logs the Live ID, IP, or MAC.
 */
void vesta_xbox_learn_from_discovery_packet(const uint8_t *pkt, size_t len);

/**
 * State-first local wake for Xbox Series S over LAN UDP 5050 (no Microsoft
 * account credentials, no app impersonation):
 * 1. Probes UDP 5050 to check if Xbox is already awake.
 * 2. If asleep/off and local Live ID is known, sends SmartGlass Power-On (0xdd 0x02).
 * 3. Re-probes UDP 5050 and returns CONFIRMED ONLY if Xbox replies 0xdd 0x01.
 */
void vesta_xbox_wake_local(uint32_t cached_ipv4_net,
                           int64_t deadline_us,
                           vesta_xbox_wake_report_t *out_report);

#ifdef __cplusplus
}
#endif
