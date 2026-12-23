#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Minimum sane Unix epoch (2025-01-01T00:00:00Z).
 * TLS connections are withheld until wall-clock time is >= this threshold
 * so mbedTLS certificate notBefore/notAfter validation is genuinely enforced.
 */
#define VESTA_TIME_MIN_VALID_EPOCH 1735689600LL

/**
 * Starts SNTP synchronization (idempotent). Safe to call when STA obtains IP.
 */
esp_err_t vesta_time_start_sync(void);

/**
 * Blocks up to timeout_ms waiting for a valid wall-clock time via SNTP.
 * Returns true if wall-clock time is synchronized and valid.
 */
bool vesta_time_wait_synced(uint32_t timeout_ms);

/**
 * Returns true if current wall-clock time is synchronized (>= 2025-01-01 UTC).
 */
bool vesta_time_is_synced(void);

#ifdef __cplusplus
}
#endif
