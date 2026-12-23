#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VESTA_DEDUP_CAPACITY    64
#define VESTA_DEDUP_ID_MAX_LEN  65

typedef enum {
    VESTA_DEDUP_ENTRY_EMPTY = 0,
    VESTA_DEDUP_ENTRY_IN_FLIGHT = 1, /* Persisted before execution; crash leaves ambiguous state */
    VESTA_DEDUP_ENTRY_COMPLETED = 2, /* Persisted after execution with verified final status */
} vesta_dedup_entry_state_t;

typedef struct {
    char command_id[VESTA_DEDUP_ID_MAX_LEN];
    int64_t expires_at;
    int64_t recorded_at;
    uint8_t state;        /* vesta_dedup_entry_state_t */
    uint8_t final_status; /* vesta_cmd_status_t */
    uint8_t reserved[6];
} vesta_dedup_record_t;

/**
 * Loads persistent deduplication table from the dedicated 'storage' NVS partition.
 * Must be called after vesta_config_init().
 */
esp_err_t vesta_dedup_init(void);

/**
 * Looks up command_id in the persistent deduplication store.
 * Returns true if found and copies the record into out_rec (if non-NULL).
 */
bool vesta_dedup_lookup(const char *command_id, vesta_dedup_record_t *out_rec);

/**
 * Persists a write-ahead IN_FLIGHT record to the 'storage' partition BEFORE
 * executing a command. If the device reboots mid-execution, subsequent
 * deliveries see IN_FLIGHT and report an honest ambiguous duplicate without
 * blindly re-executing or promising exactly-once semantics.
 */
esp_err_t vesta_dedup_begin(const char *command_id, int64_t expires_at,
                            int64_t now, uint8_t initial_status);

/**
 * Updates an existing IN_FLIGHT record to COMPLETED with its final status
 * and commits synchronously to the 'storage' partition.
 */
esp_err_t vesta_dedup_complete(const char *command_id, uint8_t final_status, int64_t now);

/**
 * Returns current persisted entry count and table capacity for system.status.
 */
void vesta_dedup_get_stats(uint16_t *out_count, uint16_t *out_capacity);

#ifdef __cplusplus
}
#endif
