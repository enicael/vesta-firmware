#include "vesta_dedup.h"

#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "nvs.h"

static const char *TAG = "vesta_dedup";

#define VESTA_DEDUP_PARTITION  "storage"
#define VESTA_DEDUP_NAMESPACE  "vesta_dedup"
#define VESTA_DEDUP_BLOB_KEY   "table_v1"
#define VESTA_DEDUP_MAGIC      0x56444544U /* "VDED" */
#define VESTA_DEDUP_VERSION    1U

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t count;
    uint32_t next_slot;
    uint32_t reserved;
    vesta_dedup_record_t entries[VESTA_DEDUP_CAPACITY];
} vesta_dedup_table_t;

static vesta_dedup_table_t *s_table = NULL;
static SemaphoreHandle_t s_lock = NULL;

static void reset_table_locked(void)
{
    memset(s_table, 0, sizeof(*s_table));
    s_table->magic = VESTA_DEDUP_MAGIC;
    s_table->version = VESTA_DEDUP_VERSION;
}

static esp_err_t persist_table_locked(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open_from_partition(VESTA_DEDUP_PARTITION,
                                            VESTA_DEDUP_NAMESPACE,
                                            NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open %s/%s: %s",
                 VESTA_DEDUP_PARTITION, VESTA_DEDUP_NAMESPACE, esp_err_to_name(err));
        return err;
    }

    err = nvs_set_blob(h, VESTA_DEDUP_BLOB_KEY, s_table, sizeof(*s_table));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to commit dedup table to %s: %s",
                 VESTA_DEDUP_PARTITION, esp_err_to_name(err));
    }
    return err;
}

static int find_slot_locked(const char *command_id)
{
    if (!command_id || command_id[0] == '\0') {
        return -1;
    }
    for (int i = 0; i < VESTA_DEDUP_CAPACITY; i++) {
        if (s_table->entries[i].state != VESTA_DEDUP_ENTRY_EMPTY &&
            strcmp(s_table->entries[i].command_id, command_id) == 0) {
            return i;
        }
    }
    return -1;
}

esp_err_t vesta_dedup_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        if (!s_lock) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (!s_table) {
        s_table = calloc(1, sizeof(vesta_dedup_table_t));
        if (!s_table) {
            return ESP_ERR_NO_MEM;
        }
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    reset_table_locked();

    nvs_handle_t h;
    esp_err_t err = nvs_open_from_partition(VESTA_DEDUP_PARTITION,
                                            VESTA_DEDUP_NAMESPACE,
                                            NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "Dedup store initialized empty (partition=%s, capacity=%u)",
                 VESTA_DEDUP_PARTITION, (unsigned)VESTA_DEDUP_CAPACITY);
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Error opening %s/%s: %s",
                 VESTA_DEDUP_PARTITION, VESTA_DEDUP_NAMESPACE, esp_err_to_name(err));
        xSemaphoreGive(s_lock);
        return err;
    }

    size_t blob_size = sizeof(*s_table);
    err = nvs_get_blob(h, VESTA_DEDUP_BLOB_KEY, s_table, &blob_size);
    nvs_close(h);

    if (err != ESP_OK || blob_size != sizeof(*s_table) ||
        s_table->magic != VESTA_DEDUP_MAGIC ||
        s_table->version != VESTA_DEDUP_VERSION) {
        ESP_LOGW(TAG, "Dedup blob missing/incompatible (err=%s); resetting table",
                 esp_err_to_name(err));
        reset_table_locked();
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }

    uint16_t active = 0;
    uint16_t in_flight = 0;
    for (int i = 0; i < VESTA_DEDUP_CAPACITY; i++) {
        if (s_table->entries[i].state == VESTA_DEDUP_ENTRY_COMPLETED) {
            active++;
        } else if (s_table->entries[i].state == VESTA_DEDUP_ENTRY_IN_FLIGHT) {
            active++;
            in_flight++;
        }
    }
    s_table->count = active;
    if (s_table->next_slot >= VESTA_DEDUP_CAPACITY) {
        s_table->next_slot = 0;
    }

    ESP_LOGI(TAG, "Dedup store restored from %s: %u/%u entries (%u interrupted in-flight)",
             VESTA_DEDUP_PARTITION, (unsigned)active, (unsigned)VESTA_DEDUP_CAPACITY,
             (unsigned)in_flight);
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

bool vesta_dedup_lookup(const char *command_id, vesta_dedup_record_t *out_rec)
{
    if (!s_table || !s_lock || !command_id || command_id[0] == '\0') {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int idx = find_slot_locked(command_id);
    bool found = (idx >= 0);
    if (found && out_rec) {
        *out_rec = s_table->entries[idx];
    }
    xSemaphoreGive(s_lock);
    return found;
}

esp_err_t vesta_dedup_begin(const char *command_id, int64_t expires_at,
                            int64_t now, uint8_t initial_status)
{
    if (!s_table || !s_lock || !command_id || command_id[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);

    int existing = find_slot_locked(command_id);
    if (existing >= 0) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }

    /* Choose an empty slot first; otherwise evict oldest ring slot */
    uint32_t slot = s_table->next_slot % VESTA_DEDUP_CAPACITY;
    for (uint32_t i = 0; i < VESTA_DEDUP_CAPACITY; i++) {
        uint32_t candidate = (s_table->next_slot + i) % VESTA_DEDUP_CAPACITY;
        if (s_table->entries[candidate].state == VESTA_DEDUP_ENTRY_EMPTY) {
            slot = candidate;
            break;
        }
    }

    bool was_empty = (s_table->entries[slot].state == VESTA_DEDUP_ENTRY_EMPTY);
    vesta_dedup_record_t prev = s_table->entries[slot];

    vesta_dedup_record_t *rec = &s_table->entries[slot];
    memset(rec, 0, sizeof(*rec));
    strlcpy(rec->command_id, command_id, sizeof(rec->command_id));
    rec->expires_at = expires_at;
    rec->recorded_at = now;
    rec->state = VESTA_DEDUP_ENTRY_IN_FLIGHT;
    rec->final_status = initial_status;

    uint32_t prev_next = s_table->next_slot;
    uint16_t prev_count = s_table->count;

    s_table->next_slot = (slot + 1U) % VESTA_DEDUP_CAPACITY;
    if (was_empty && s_table->count < VESTA_DEDUP_CAPACITY) {
        s_table->count++;
    }

    esp_err_t err = persist_table_locked();
    if (err != ESP_OK) {
        /* Roll back in-memory state if flash commit failed */
        s_table->entries[slot] = prev;
        s_table->next_slot = prev_next;
        s_table->count = prev_count;
    }

    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t vesta_dedup_complete(const char *command_id, uint8_t final_status, int64_t now)
{
    if (!s_table || !s_lock || !command_id || command_id[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    int idx = find_slot_locked(command_id);
    if (idx < 0) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }

    vesta_dedup_record_t prev = s_table->entries[idx];
    s_table->entries[idx].state = VESTA_DEDUP_ENTRY_COMPLETED;
    s_table->entries[idx].final_status = final_status;
    s_table->entries[idx].recorded_at = now;

    esp_err_t err = persist_table_locked();
    if (err != ESP_OK) {
        s_table->entries[idx] = prev;
    }

    xSemaphoreGive(s_lock);
    return err;
}

void vesta_dedup_get_stats(uint16_t *out_count, uint16_t *out_capacity)
{
    if (out_capacity) {
        *out_capacity = VESTA_DEDUP_CAPACITY;
    }
    if (!out_count) {
        return;
    }
    if (!s_table || !s_lock) {
        *out_count = 0;
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out_count = s_table->count;
    xSemaphoreGive(s_lock);
}
