#include "vesta_cmd.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mbedtls/platform_util.h"
#include "sdkconfig.h"
#include "vesta_adb.h"
#include "vesta_cast.h"
#include "vesta_dedup.h"
#include "vesta_discovery.h"
#include "vesta_led.h"
#include "vesta_mqtt.h"
#include "vesta_time.h"
#include "vesta_version.h"
#include "vesta_wifi.h"
#include "vesta_xbox.h"

static const char *TAG = "vesta_cmd";

#define VESTA_CMD_MAX_PAYLOAD_LEN     2048
#define VESTA_CMD_MIN_TIMEOUT_MS      100U
#define VESTA_CMD_MAX_TIMEOUT_MS      60000U
#define VESTA_CMD_MAX_EXPIRY_WINDOW_S 300LL
#define VESTA_CMD_QUEUE_DEPTH         8
#define VESTA_CMD_WORKER_STACK_SIZE   10240
#define VESTA_DISCOVER_MAX_BUDGET_MS  7000LL
#define VESTA_PRESENCE_MAX_BUDGET_MS  3500LL
#define VESTA_ADB_MAX_BUDGET_MS       10000LL
#define VESTA_CAST_MAX_BUDGET_MS      11000LL
#define VESTA_XBOX_MAX_BUDGET_MS      9000LL

typedef struct {
    char channel_vesta_id[33];
    char *data;
    int data_len;
    int total_data_len;
    int current_offset;
    bool retain;
    int64_t start_us;
    vesta_cmd_publish_fn_t publish_fn;
} vesta_cmd_job_t;

static QueueHandle_t s_cmd_queue = NULL;
static TaskHandle_t s_worker_task = NULL;

const char *vesta_cmd_status_to_str(vesta_cmd_status_t status)
{
    switch (status) {
        case VESTA_CMD_STATUS_RECEIVED:   return "received";
        case VESTA_CMD_STATUS_PROCESSING: return "processing";
        case VESTA_CMD_STATUS_SUCCESS:    return "success";
        case VESTA_CMD_STATUS_UNVERIFIED: return "unverified";
        case VESTA_CMD_STATUS_FAILED:     return "failed";
        case VESTA_CMD_STATUS_TIMEOUT:    return "timeout";
        case VESTA_CMD_STATUS_REJECTED:   return "rejected";
        case VESTA_CMD_STATUS_DUPLICATE:  return "duplicate";
        default:                          return "failed";
    }
}

static const char *reset_reason_to_str(esp_reset_reason_t reason)
{
    switch (reason) {
        case ESP_RST_POWERON:   return "poweron";
        case ESP_RST_EXT:       return "external";
        case ESP_RST_SW:        return "software";
        case ESP_RST_PANIC:     return "panic";
        case ESP_RST_INT_WDT:   return "int_wdt";
        case ESP_RST_TASK_WDT:  return "task_wdt";
        case ESP_RST_WDT:       return "wdt";
        case ESP_RST_DEEPSLEEP: return "deepsleep";
        case ESP_RST_BROWNOUT:  return "brownout";
        case ESP_RST_SDIO:      return "sdio";
        case ESP_RST_USB:       return "usb";
        case ESP_RST_JTAG:      return "jtag";
        default:                return "unknown";
    }
}

static vesta_cmd_type_t parse_allowlisted_command(const char *name)
{
    if (!name) return VESTA_CMD_UNKNOWN;
    if (strcmp(name, "system.status") == 0)    return VESTA_CMD_SYSTEM_STATUS;
    if (strcmp(name, "device.discover") == 0)  return VESTA_CMD_DEVICE_DISCOVER;
    if (strcmp(name, "device.presence") == 0)  return VESTA_CMD_DEVICE_PRESENCE;
    if (strcmp(name, "device.wake") == 0)      return VESTA_CMD_DEVICE_WAKE;
    if (strcmp(name, "device.power.on") == 0)  return VESTA_CMD_DEVICE_POWER_ON;
    if (strcmp(name, "device.power.off") == 0) return VESTA_CMD_DEVICE_POWER_OFF;
    if (strcmp(name, "device.app.open") == 0)  return VESTA_CMD_DEVICE_APP_OPEN;
    if (strcmp(name, "device.media") == 0)     return VESTA_CMD_DEVICE_MEDIA;
    if (strcmp(name, "firmware.update") == 0)  return VESTA_CMD_FIRMWARE_UPDATE;
    return VESTA_CMD_UNKNOWN;
}

static bool is_valid_id_string(const char *s, size_t max_len)
{
    if (!s || s[0] == '\0') {
        return false;
    }
    size_t len = 0;
    for (const char *p = s; *p != '\0'; p++, len++) {
        if (len >= max_len) {
            return false;
        }
        unsigned char c = (unsigned char)*p;
        bool ok = (isalnum(c) || c == '-' || c == '_' || c == '.' || c == ':');
        if (!ok) {
            return false;
        }
    }
    return len > 0;
}

static bool json_get_exact_int64(const cJSON *item, int64_t *out_val)
{
    if (!cJSON_IsNumber(item) || !out_val) {
        return false;
    }
    double d = item->valuedouble;
    if (!isfinite(d) || floor(d) != d) {
        return false;
    }
    if (d < -9007199254740991.0 || d > 9007199254740991.0) {
        return false;
    }
    *out_val = (int64_t)d;
    return true;
}

static bool is_allowed_envelope_key(const char *key)
{
    if (!key) return false;
    return strcmp(key, "version") == 0 ||
           strcmp(key, "command_id") == 0 ||
           strcmp(key, "vesta_id") == 0 ||
           strcmp(key, "command") == 0 ||
           strcmp(key, "target") == 0 ||
           strcmp(key, "timeout_ms") == 0 ||
           strcmp(key, "expires_at") == 0 ||
           strcmp(key, "params") == 0;
}

static void publish_response(vesta_cmd_publish_fn_t publish_fn,
                             const char *channel_vesta_id,
                             const char *command_id,
                             const char *command_name,
                             const char *target,
                             vesta_cmd_status_t status,
                             const char *reason,
                             cJSON *data_obj_owned)
{
    if (!publish_fn) {
        if (data_obj_owned) {
            cJSON_Delete(data_obj_owned);
        }
        return;
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        if (data_obj_owned) {
            cJSON_Delete(data_obj_owned);
        }
        return;
    }

    cJSON_AddNumberToObject(root, "version", VESTA_PROTOCOL_VERSION);
    if (command_id && command_id[0] != '\0') {
        cJSON_AddStringToObject(root, "command_id", command_id);
    }
    if (channel_vesta_id && channel_vesta_id[0] != '\0') {
        cJSON_AddStringToObject(root, "vesta_id", channel_vesta_id);
    }
    if (command_name && command_name[0] != '\0') {
        cJSON_AddStringToObject(root, "command", command_name);
    }
    if (target && target[0] != '\0') {
        cJSON_AddStringToObject(root, "target", target);
    }
    cJSON_AddStringToObject(root, "status", vesta_cmd_status_to_str(status));
    cJSON_AddNumberToObject(root, "timestamp", (double)(int64_t)time(NULL));
    if (reason && reason[0] != '\0') {
        cJSON_AddStringToObject(root, "reason", reason);
    }
    if (data_obj_owned) {
        cJSON_AddItemToObject(root, "data", data_obj_owned);
    }

    char *payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (payload) {
        publish_fn(payload);
        cJSON_free(payload);
    }
}

static void execute_system_status(const vesta_cmd_envelope_t *env,
                                  int64_t start_us,
                                  vesta_cmd_status_t *out_status,
                                  const char **out_reason,
                                  cJSON **out_data)
{
    *out_status = VESTA_CMD_STATUS_FAILED;
    *out_reason = "internal_error";
    *out_data = NULL;

    cJSON *data = cJSON_CreateObject();
    if (!data) {
        *out_reason = "out_of_memory";
        return;
    }

    bool all_verified = true;

    cJSON_AddStringToObject(data, "firmware_version", VESTA_FIRMWARE_VERSION);
    cJSON_AddNumberToObject(data, "protocol_version", VESTA_PROTOCOL_VERSION);
    cJSON_AddStringToObject(data, "hardware", VESTA_HARDWARE_TARGET);
    cJSON_AddNumberToObject(data, "uptime_s", (double)(esp_timer_get_time() / 1000000LL));

    bool time_synced = vesta_time_is_synced();
    time_t now = 0;
    time(&now);
    struct tm tm_utc = {0};
    gmtime_r(&now, &tm_utc);
    char iso[32] = {0};
    strftime(iso, sizeof(iso), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
    cJSON_AddBoolToObject(data, "time_synced", time_synced);
    cJSON_AddStringToObject(data, "time_utc", iso);
    if (!time_synced) {
        all_verified = false;
    }

    /* Live Wi-Fi telemetry (no credentials) */
    vesta_wifi_status_t wifi_st = {0};
    esp_err_t wifi_err = vesta_wifi_get_status(&wifi_st);
    cJSON *wifi_obj = cJSON_AddObjectToObject(data, "wifi");
    if (wifi_obj) {
        cJSON_AddBoolToObject(wifi_obj, "connected", wifi_st.connected);
        cJSON_AddStringToObject(wifi_obj, "mode", wifi_st.mode);
        cJSON_AddBoolToObject(wifi_obj, "softap_active", wifi_st.softap_active);
        cJSON_AddStringToObject(wifi_obj, "ip", wifi_st.ip);
        cJSON_AddNumberToObject(wifi_obj, "rssi_dbm", wifi_st.rssi_dbm);
        cJSON_AddNumberToObject(wifi_obj, "channel", wifi_st.channel);
    }
    if (wifi_err != ESP_OK || !wifi_st.connected || wifi_st.ip[0] == '\0') {
        all_verified = false;
    }

    /* Live MQTT telemetry (sanitized broker host only, no credentials/URI) */
    char safe_broker[96] = {0};
    vesta_mqtt_get_broker_host(safe_broker, sizeof(safe_broker));
    cJSON *mqtt_obj = cJSON_AddObjectToObject(data, "mqtt");
    if (mqtt_obj) {
        cJSON_AddBoolToObject(mqtt_obj, "connected", vesta_mqtt_is_connected());
        cJSON_AddStringToObject(mqtt_obj, "broker_host", safe_broker);
    }

    /* Live memory stats */
    cJSON *mem_obj = cJSON_AddObjectToObject(data, "memory");
    if (mem_obj) {
        cJSON_AddNumberToObject(mem_obj, "free_heap_bytes", (double)esp_get_free_heap_size());
        cJSON_AddNumberToObject(mem_obj, "min_free_heap_bytes",
                                (double)esp_get_minimum_free_heap_size());
    }

    /* Running OTA partition */
    const esp_partition_t *running = esp_ota_get_running_partition();
    cJSON *ota_obj = cJSON_AddObjectToObject(data, "ota");
    if (ota_obj) {
        cJSON_AddStringToObject(ota_obj, "running_partition",
                                running ? running->label : "unknown");
#ifdef CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
        cJSON_AddBoolToObject(ota_obj, "rollback_enabled", true);
#else
        cJSON_AddBoolToObject(ota_obj, "rollback_enabled", false);
#endif
    }
    if (!running) {
        all_verified = false;
    }

    /* Persistent deduplication store stats */
    uint16_t dedup_count = 0, dedup_cap = 0;
    vesta_dedup_get_stats(&dedup_count, &dedup_cap);
    cJSON *dedup_obj = cJSON_AddObjectToObject(data, "dedup");
    if (dedup_obj) {
        cJSON_AddStringToObject(dedup_obj, "partition", "storage");
        cJSON_AddNumberToObject(dedup_obj, "stored_entries", dedup_count);
        cJSON_AddNumberToObject(dedup_obj, "capacity", dedup_cap);
    }

    cJSON_AddStringToObject(data, "reset_reason", reset_reason_to_str(esp_reset_reason()));
    cJSON_AddBoolToObject(data, "verified", all_verified);

    int64_t elapsed_ms = (esp_timer_get_time() - start_us) / 1000LL;
    if (elapsed_ms > (int64_t)env->timeout_ms) {
        *out_status = VESTA_CMD_STATUS_TIMEOUT;
        *out_reason = "execution_timeout";
        *out_data = data;
        return;
    }

    if (all_verified) {
        *out_status = VESTA_CMD_STATUS_SUCCESS;
        *out_reason = NULL;
    } else {
        *out_status = VESTA_CMD_STATUS_UNVERIFIED;
        *out_reason = "partial_telemetry_unverified";
    }
    *out_data = data;
}

static int64_t compute_probe_deadline_us(int64_t start_us, uint32_t timeout_ms, int64_t max_cap_ms)
{
    int64_t safety_margin_ms = (timeout_ms > 2000U) ? 800LL : (int64_t)(timeout_ms / 4U);
    if (safety_margin_ms < 50LL) {
        safety_margin_ms = 50LL;
    }
    int64_t budget_ms = (int64_t)timeout_ms - safety_margin_ms;
    if (budget_ms < 50LL) {
        budget_ms = 50LL;
    }
    if (budget_ms > max_cap_ms) {
        budget_ms = max_cap_ms;
    }
    return start_us + budget_ms * 1000LL;
}

static void execute_device_discover(const vesta_cmd_envelope_t *env,
                                    int64_t start_us,
                                    vesta_cmd_status_t *out_status,
                                    const char **out_reason,
                                    cJSON **out_data)
{
    *out_status = VESTA_CMD_STATUS_FAILED;
    *out_reason = "internal_error";
    *out_data = NULL;

    int64_t deadline_us = compute_probe_deadline_us(start_us, env->timeout_ms,
                                                    VESTA_DISCOVER_MAX_BUDGET_MS);
    int real_confirmed = 0;
    cJSON *data = NULL;
    esp_err_t err = vesta_discovery_run_discover(deadline_us, &real_confirmed, &data);
    if (err != ESP_OK) {
        *out_status = VESTA_CMD_STATUS_FAILED;
        *out_reason = (err == ESP_ERR_NO_MEM) ? "out_of_memory" : "discover_failed";
        return;
    }

    int64_t elapsed_ms = (esp_timer_get_time() - start_us) / 1000LL;
    if (elapsed_ms > (int64_t)env->timeout_ms) {
        *out_status = VESTA_CMD_STATUS_TIMEOUT;
        *out_reason = "execution_timeout";
        *out_data = data;
        return;
    }

    if (real_confirmed > 0) {
        *out_status = VESTA_CMD_STATUS_SUCCESS;
        *out_reason = NULL;
    } else {
        *out_status = VESTA_CMD_STATUS_UNVERIFIED;
        *out_reason = "no_real_devices_confirmed";
    }
    *out_data = data;
}

static void execute_device_presence(const vesta_cmd_envelope_t *env,
                                    const char *channel_vesta_id,
                                    int64_t start_us,
                                    vesta_cmd_status_t *out_status,
                                    const char **out_reason,
                                    cJSON **out_data)
{
    *out_status = VESTA_CMD_STATUS_FAILED;
    *out_reason = "internal_error";
    *out_data = NULL;

    int64_t deadline_us = compute_probe_deadline_us(start_us, env->timeout_ms,
                                                    VESTA_PRESENCE_MAX_BUDGET_MS);
    bool confirmed = false;
    bool is_simulated = false;
    bool is_closed_local = false;
    bool target_unknown = false;
    cJSON *data = NULL;

    esp_err_t err = vesta_discovery_run_presence(env->target,
                                                 channel_vesta_id,
                                                 deadline_us,
                                                 &confirmed,
                                                 &is_simulated,
                                                 &is_closed_local,
                                                 &target_unknown,
                                                 &data);
    if (err != ESP_OK) {
        *out_status = VESTA_CMD_STATUS_FAILED;
        *out_reason = (err == ESP_ERR_NO_MEM) ? "out_of_memory" : "presence_failed";
        return;
    }

    int64_t elapsed_ms = (esp_timer_get_time() - start_us) / 1000LL;
    if (elapsed_ms > (int64_t)env->timeout_ms) {
        *out_status = VESTA_CMD_STATUS_TIMEOUT;
        *out_reason = "execution_timeout";
        *out_data = data;
        return;
    }

    if (target_unknown) {
        *out_status = VESTA_CMD_STATUS_REJECTED;
        *out_reason = "unknown_target_device";
        *out_data = data;
        return;
    }

    if (is_closed_local) {
        *out_status = VESTA_CMD_STATUS_UNVERIFIED;
        *out_reason = "closed_for_local_command";
        *out_data = data;
        return;
    }

    if (is_simulated) {
        *out_status = VESTA_CMD_STATUS_UNVERIFIED;
        *out_reason = "simulated_device";
        *out_data = data;
        return;
    }

    if (confirmed) {
        *out_status = VESTA_CMD_STATUS_SUCCESS;
        *out_reason = NULL;
    } else {
        *out_status = VESTA_CMD_STATUS_UNVERIFIED;
        *out_reason = "device_not_confirmed";
    }
    *out_data = data;
}

static bool is_firetv_target(const char *target)
{
    if (!target) return false;
    return strcasecmp(target, "fire-tv") == 0 ||
           strcasecmp(target, "firetv") == 0 ||
           strcasecmp(target, "fire-tv-stick") == 0;
}

static bool is_echo_dot_target(const char *target)
{
    if (!target) return false;
    return strcasecmp(target, "echo") == 0 ||
           strcasecmp(target, "echo-dot") == 0 ||
           strcasecmp(target, "alexa") == 0;
}

static bool is_chromecast_target(const char *target)
{
    if (!target) return false;
    return strcasecmp(target, "chromecast") == 0 ||
           strcasecmp(target, "sala-de-estar") == 0 ||
           strcasecmp(target, "sala de estar") == 0 ||
           strcasecmp(target, "chromecast-sala") == 0 ||
           strcasecmp(target, "living-room") == 0;
}

static bool is_xbox_target(const char *target)
{
    if (!target) return false;
    return strcasecmp(target, "xbox") == 0 ||
           strcasecmp(target, "xbox-series-s") == 0 ||
           strcasecmp(target, "xbox-s") == 0;
}

static void execute_xbox_wake(const vesta_cmd_envelope_t *env,
                              int64_t start_us,
                              vesta_cmd_status_t *out_status,
                              const char **out_reason,
                              cJSON **out_data)
{
    *out_status = VESTA_CMD_STATUS_FAILED;
    *out_reason = "internal_error";
    *out_data = NULL;

    int64_t deadline_us = compute_probe_deadline_us(start_us, env->timeout_ms,
                                                    VESTA_XBOX_MAX_BUDGET_MS);

    uint32_t cached_ip = 0;
    vesta_discovery_get_xbox_cached_ipv4(&cached_ip);

    vesta_xbox_wake_report_t report = {0};
    vesta_xbox_wake_local(cached_ip, deadline_us, &report);

    cJSON *data = cJSON_CreateObject();
    if (!data) {
        *out_reason = "out_of_memory";
        return;
    }
    cJSON_AddStringToObject(data, "device", "Xbox Series S");
    cJSON_AddStringToObject(data, "type", "console");
    cJSON_AddStringToObject(data, "action", "wake");
    cJSON_AddStringToObject(data, "initial_state", report.initial_state);
    cJSON_AddBoolToObject(data, "woke_before_exec", report.woke_before_exec);
    cJSON_AddBoolToObject(data, "live_id_known", report.live_id_known);
    cJSON_AddBoolToObject(data, "state_confirmed", report.state_confirmed);
    cJSON_AddStringToObject(data, "state", report.final_state);

    int64_t elapsed_ms = (esp_timer_get_time() - start_us) / 1000LL;
    if (elapsed_ms > (int64_t)env->timeout_ms || report.result == VESTA_XBOX_RES_TIMEOUT) {
        *out_status = VESTA_CMD_STATUS_TIMEOUT;
        *out_reason = "execution_timeout";
    } else if (report.result == VESTA_XBOX_RES_CONFIRMED && report.state_confirmed) {
        *out_status = VESTA_CMD_STATUS_SUCCESS;
        *out_reason = NULL;
    } else if (report.result == VESTA_XBOX_RES_NEEDS_LEARN) {
        *out_status = VESTA_CMD_STATUS_UNVERIFIED;
        *out_reason = "xbox_live_id_not_learned";
    } else if (report.result == VESTA_XBOX_RES_UNVERIFIED) {
        *out_status = VESTA_CMD_STATUS_UNVERIFIED;
        *out_reason = "xbox_wake_not_confirmed";
    } else {
        *out_status = VESTA_CMD_STATUS_FAILED;
        *out_reason = "xbox_wake_error";
    }
    *out_data = data;
}

static void execute_chromecast_media(const vesta_cmd_envelope_t *env,
                                     vesta_cast_action_t action,
                                     const vesta_cast_resolved_item_t *item,
                                     int64_t start_us,
                                     vesta_cmd_status_t *out_status,
                                     const char **out_reason,
                                     cJSON **out_data)
{
    *out_status = VESTA_CMD_STATUS_FAILED;
    *out_reason = "internal_error";
    *out_data = NULL;

    int64_t deadline_us = compute_probe_deadline_us(start_us, env->timeout_ms,
                                                    VESTA_CAST_MAX_BUDGET_MS);
    int64_t now_us = esp_timer_get_time();
    int64_t locate_deadline_us = now_us + ((deadline_us - now_us) * 3) / 10;

    uint32_t cast_ip = 0;
    bool located = vesta_discovery_locate_chromecast(locate_deadline_us, &cast_ip);

    cJSON *data = cJSON_CreateObject();
    if (!data) {
        *out_reason = "out_of_memory";
        return;
    }
    cJSON_AddStringToObject(data, "device", "Sala de estar");
    cJSON_AddStringToObject(data, "type", "media_player");
    cJSON_AddStringToObject(data, "action", vesta_cast_action_to_str(action));
    if (action == VESTA_CAST_ACTION_PLAY && item) {
        if (item->has_item_id) {
            cJSON_AddStringToObject(data, "item_id", item->item_id);
        }
        if (item->source_kind == VESTA_CAST_SOURCE_OWNER_LIBRARY) {
            cJSON_AddStringToObject(data, "source_kind", "owner_library");
            cJSON_AddStringToObject(data, "media_type", vesta_cast_media_type_to_str(item->media_type));
        } else {
            cJSON_AddStringToObject(data, "source_kind", "catalog");
            cJSON_AddStringToObject(data, "media", vesta_cast_media_to_id(item->catalog_media));
            cJSON_AddStringToObject(data, "media_type", vesta_cast_media_to_type_str(item->catalog_media));
        }
        cJSON_AddStringToObject(data, "media_title", item->title);
        cJSON_AddStringToObject(data, "stream_type", vesta_cast_stream_type_to_str(item->stream_type));
    }

    if (!located || cast_ip == 0) {
        cJSON_AddBoolToObject(data, "state_confirmed", false);
        cJSON_AddStringToObject(data, "state", "unreachable");
        int64_t elapsed_ms = (esp_timer_get_time() - start_us) / 1000LL;
        if (elapsed_ms > (int64_t)env->timeout_ms) {
            *out_status = VESTA_CMD_STATUS_TIMEOUT;
            *out_reason = "execution_timeout";
        } else {
            *out_status = VESTA_CMD_STATUS_FAILED;
            *out_reason = "chromecast_unreachable";
        }
        *out_data = data;
        return;
    }

    vesta_cast_exec_report_t report = {0};
    vesta_cast_execute(cast_ip, action, item, deadline_us, &report);

    cJSON_AddStringToObject(data, "initial_state", report.initial_state);
    cJSON_AddBoolToObject(data, "state_confirmed", report.state_confirmed);
    cJSON_AddStringToObject(data, "state", report.final_state);

    int64_t elapsed_ms = (esp_timer_get_time() - start_us) / 1000LL;
    if (elapsed_ms > (int64_t)env->timeout_ms || report.result == VESTA_CAST_RES_TIMEOUT) {
        *out_status = VESTA_CMD_STATUS_TIMEOUT;
        *out_reason = "execution_timeout";
    } else if (report.result == VESTA_CAST_RES_CONFIRMED && report.state_confirmed) {
        *out_status = VESTA_CMD_STATUS_SUCCESS;
        *out_reason = NULL;
    } else if (report.result == VESTA_CAST_RES_UNREACHABLE) {
        *out_status = VESTA_CMD_STATUS_FAILED;
        *out_reason = "chromecast_unreachable";
    } else if (report.result == VESTA_CAST_RES_PRIVATE_HOST_BLOCKED) {
        *out_status = VESTA_CMD_STATUS_REJECTED;
        *out_reason = "private_or_local_media_host";
    } else if (report.result == VESTA_CAST_RES_LOAD_FAILED) {
        *out_status = VESTA_CMD_STATUS_FAILED;
        *out_reason = "media_load_failed";
    } else if (report.result == VESTA_CAST_RES_RECEIVER_FAILED) {
        *out_status = VESTA_CMD_STATUS_UNVERIFIED;
        *out_reason = "receiver_launch_failed";
    } else if (report.result == VESTA_CAST_RES_UNVERIFIED) {
        *out_status = VESTA_CMD_STATUS_UNVERIFIED;
        *out_reason = (action == VESTA_CAST_ACTION_STOP)
                          ? "stop_not_confirmed"
                          : "playback_not_confirmed";
    } else {
        *out_status = VESTA_CMD_STATUS_FAILED;
        *out_reason = "chromecast_error";
    }
    *out_data = data;
}

static void execute_firetv_command(const vesta_cmd_envelope_t *env,
                                   vesta_firetv_action_t action,
                                   int64_t start_us,
                                   vesta_cmd_status_t *out_status,
                                   const char **out_reason,
                                   cJSON **out_data)
{
    *out_status = VESTA_CMD_STATUS_FAILED;
    *out_reason = "internal_error";
    *out_data = NULL;

    int64_t deadline_us = compute_probe_deadline_us(start_us, env->timeout_ms,
                                                    VESTA_ADB_MAX_BUDGET_MS);

    /* Reserve at least half the budget for ADB handshake + action + state verification */
    int64_t now_us = esp_timer_get_time();
    int64_t locate_deadline_us = now_us + ((deadline_us - now_us) * 6) / 10;

    uint32_t firetv_ip = 0;
    bool located = vesta_discovery_locate_firetv_adb(locate_deadline_us, &firetv_ip);

    cJSON *data = cJSON_CreateObject();
    if (!data) {
        *out_reason = "out_of_memory";
        return;
    }
    cJSON_AddStringToObject(data, "device", "Fire TV Stick");
    cJSON_AddStringToObject(data, "action", vesta_firetv_action_to_str(action));

    if (!located || firetv_ip == 0) {
        cJSON_AddBoolToObject(data, "adb_authorized", false);
        cJSON_AddBoolToObject(data, "state_confirmed", false);
        cJSON_AddStringToObject(data, "state", "unreachable");
        int64_t elapsed_ms = (esp_timer_get_time() - start_us) / 1000LL;
        if (elapsed_ms > (int64_t)env->timeout_ms) {
            *out_status = VESTA_CMD_STATUS_TIMEOUT;
            *out_reason = "execution_timeout";
        } else {
            *out_status = VESTA_CMD_STATUS_FAILED;
            *out_reason = "firetv_adb_unreachable";
        }
        *out_data = data;
        return;
    }

    vesta_adb_exec_report_t report = {0};
    vesta_adb_execute_firetv_action(firetv_ip, action, deadline_us, &report);

    cJSON_AddBoolToObject(data, "adb_authorized", report.adb_authorized);
    cJSON_AddStringToObject(data, "initial_state", report.initial_state);
    cJSON_AddBoolToObject(data, "woke_before_exec", report.woke_before_exec);
    cJSON_AddBoolToObject(data, "state_confirmed", report.state_confirmed);
    cJSON_AddStringToObject(data, "state", report.power_state);

    int64_t elapsed_ms = (esp_timer_get_time() - start_us) / 1000LL;
    if (elapsed_ms > (int64_t)env->timeout_ms || report.result == VESTA_ADB_RES_TIMEOUT) {
        *out_status = VESTA_CMD_STATUS_TIMEOUT;
        *out_reason = "execution_timeout";
    } else if (report.result == VESTA_ADB_RES_CONFIRMED && report.state_confirmed) {
        *out_status = VESTA_CMD_STATUS_SUCCESS;
        *out_reason = NULL;
    } else if (report.result == VESTA_ADB_RES_AUTH_REQUIRED) {
        *out_status = VESTA_CMD_STATUS_UNVERIFIED;
        *out_reason = "adb_authorization_required";
    } else if (report.result == VESTA_ADB_RES_UNREACHABLE) {
        *out_status = VESTA_CMD_STATUS_FAILED;
        *out_reason = "firetv_adb_unreachable";
    } else if (report.result == VESTA_ADB_RES_UNVERIFIED) {
        *out_status = VESTA_CMD_STATUS_UNVERIFIED;
        *out_reason = "device_state_not_confirmed";
    } else {
        *out_status = VESTA_CMD_STATUS_FAILED;
        *out_reason = "firetv_adb_error";
    }
    *out_data = data;
}

static void execute_firetv_app_open(const vesta_cmd_envelope_t *env,
                                    vesta_firetv_app_t app,
                                    int64_t start_us,
                                    vesta_cmd_status_t *out_status,
                                    const char **out_reason,
                                    cJSON **out_data)
{
    *out_status = VESTA_CMD_STATUS_FAILED;
    *out_reason = "internal_error";
    *out_data = NULL;

    int64_t deadline_us = compute_probe_deadline_us(start_us, env->timeout_ms,
                                                    VESTA_ADB_MAX_BUDGET_MS);

    int64_t now_us = esp_timer_get_time();
    int64_t locate_deadline_us = now_us + ((deadline_us - now_us) * 5) / 10;

    uint32_t firetv_ip = 0;
    bool located = vesta_discovery_locate_firetv_adb(locate_deadline_us, &firetv_ip);

    cJSON *data = cJSON_CreateObject();
    if (!data) {
        *out_reason = "out_of_memory";
        return;
    }
    cJSON_AddStringToObject(data, "device", "Fire TV Stick");
    cJSON_AddStringToObject(data, "app", vesta_firetv_app_to_id(app));
    cJSON_AddStringToObject(data, "app_name", vesta_firetv_app_to_display_name(app));

    if (!located || firetv_ip == 0) {
        cJSON_AddBoolToObject(data, "adb_authorized", false);
        cJSON_AddBoolToObject(data, "app_opened", false);
        cJSON_AddBoolToObject(data, "state_confirmed", false);
        cJSON_AddStringToObject(data, "state", "unreachable");
        int64_t elapsed_ms = (esp_timer_get_time() - start_us) / 1000LL;
        if (elapsed_ms > (int64_t)env->timeout_ms) {
            *out_status = VESTA_CMD_STATUS_TIMEOUT;
            *out_reason = "execution_timeout";
        } else {
            *out_status = VESTA_CMD_STATUS_FAILED;
            *out_reason = "firetv_adb_unreachable";
        }
        *out_data = data;
        return;
    }

    vesta_adb_exec_report_t report = {0};
    vesta_adb_open_firetv_app(firetv_ip, app, deadline_us, &report);

    cJSON_AddBoolToObject(data, "adb_authorized", report.adb_authorized);
    cJSON_AddStringToObject(data, "initial_state", report.initial_state);
    cJSON_AddBoolToObject(data, "woke_before_exec", report.woke_before_exec);
    cJSON_AddBoolToObject(data, "app_opened", report.state_confirmed);
    cJSON_AddBoolToObject(data, "state_confirmed", report.state_confirmed);
    cJSON_AddStringToObject(data, "state", report.state_confirmed ? "open" : report.power_state);

    int64_t elapsed_ms = (esp_timer_get_time() - start_us) / 1000LL;
    if (elapsed_ms > (int64_t)env->timeout_ms || report.result == VESTA_ADB_RES_TIMEOUT) {
        *out_status = VESTA_CMD_STATUS_TIMEOUT;
        *out_reason = "execution_timeout";
    } else if (report.result == VESTA_ADB_RES_CONFIRMED && report.state_confirmed) {
        *out_status = VESTA_CMD_STATUS_SUCCESS;
        *out_reason = NULL;
    } else if (report.result == VESTA_ADB_RES_AUTH_REQUIRED) {
        *out_status = VESTA_CMD_STATUS_UNVERIFIED;
        *out_reason = "adb_authorization_required";
    } else if (report.result == VESTA_ADB_RES_UNREACHABLE) {
        *out_status = VESTA_CMD_STATUS_FAILED;
        *out_reason = "firetv_adb_unreachable";
    } else if (report.result == VESTA_ADB_RES_UNVERIFIED) {
        *out_status = VESTA_CMD_STATUS_UNVERIFIED;
        *out_reason = "app_open_not_confirmed";
    } else {
        *out_status = VESTA_CMD_STATUS_FAILED;
        *out_reason = "firetv_adb_error";
    }
    *out_data = data;
}

static void process_command_job(const vesta_cmd_job_t *job)
{
    const char *channel_vesta_id = job->channel_vesta_id;
    const char *data = job->data;
    int data_len = job->data_len;
    int total_data_len = job->total_data_len;
    int current_offset = job->current_offset;
    bool retain = job->retain;
    int64_t start_us = job->start_us;
    vesta_cmd_publish_fn_t publish_fn = job->publish_fn;

    /* 2. Contract v0.1: Commands must never be retained on the broker */
    if (retain) {
        ESP_LOGW(TAG, "Rejecting retained MQTT command message");
        publish_response(publish_fn, channel_vesta_id, NULL, NULL, NULL,
                         VESTA_CMD_STATUS_REJECTED, "retained_command_rejected", NULL);
        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
        return;
    }

    /* 3. Guard payload size and reject fragmented frames */
    if (!data || data_len <= 0 || data_len > VESTA_CMD_MAX_PAYLOAD_LEN ||
        total_data_len != data_len || current_offset != 0) {
        ESP_LOGW(TAG, "Rejecting command: invalid size/fragmentation (len=%d, total=%d, off=%d)",
                 data_len, total_data_len, current_offset);
        publish_response(publish_fn, channel_vesta_id, NULL, NULL, NULL,
                         VESTA_CMD_STATUS_REJECTED, "invalid_payload_size", NULL);
        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
        return;
    }

    /* 4. Parse JSON root object */
    cJSON *root = cJSON_ParseWithLength(data, (size_t)data_len);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        ESP_LOGW(TAG, "Rejecting command: malformed JSON");
        publish_response(publish_fn, channel_vesta_id, NULL, NULL, NULL,
                         VESTA_CMD_STATUS_REJECTED, "malformed_json", NULL);
        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
        return;
    }

    /* Allocate envelope on heap to keep MQTT task stack lean */
    vesta_cmd_envelope_t *env = calloc(1, sizeof(vesta_cmd_envelope_t));
    if (!env) {
        cJSON_Delete(root);
        publish_response(publish_fn, channel_vesta_id, NULL, NULL, NULL,
                         VESTA_CMD_STATUS_FAILED, "out_of_memory", NULL);
        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
        return;
    }

    /* Best-effort extraction of command_id/command/target for rejection correlation */
    const cJSON *j_cmd_id = cJSON_GetObjectItemCaseSensitive(root, "command_id");
    if (cJSON_IsString(j_cmd_id) && j_cmd_id->valuestring) {
        strlcpy(env->command_id, j_cmd_id->valuestring, sizeof(env->command_id));
    }
    const cJSON *j_cmd = cJSON_GetObjectItemCaseSensitive(root, "command");
    if (cJSON_IsString(j_cmd) && j_cmd->valuestring) {
        strlcpy(env->command_name, j_cmd->valuestring, sizeof(env->command_name));
    }
    const cJSON *j_target = cJSON_GetObjectItemCaseSensitive(root, "target");
    if (cJSON_IsString(j_target) && j_target->valuestring) {
        strlcpy(env->target, j_target->valuestring, sizeof(env->target));
    }

    /* 5. Strict schema check: reject unknown top-level envelope keys */
    for (const cJSON *child = root->child; child != NULL; child = child->next) {
        if (!is_allowed_envelope_key(child->string)) {
            ESP_LOGW(TAG, "Rejecting command: unknown envelope field");
            publish_response(publish_fn, channel_vesta_id, env->command_id,
                             env->command_name, env->target,
                             VESTA_CMD_STATUS_REJECTED, "unknown_envelope_field", NULL);
            vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
            goto cleanup;
        }
    }

    /* 6. Validate version */
    int64_t version_val = 0;
    const cJSON *j_ver = cJSON_GetObjectItemCaseSensitive(root, "version");
    if (!json_get_exact_int64(j_ver, &version_val) || version_val != VESTA_PROTOCOL_VERSION) {
        ESP_LOGW(TAG, "Rejecting command: invalid protocol version");
        publish_response(publish_fn, channel_vesta_id, env->command_id,
                         env->command_name, env->target,
                         VESTA_CMD_STATUS_REJECTED, "invalid_version", NULL);
        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
        goto cleanup;
    }
    env->version = (int)version_val;

    /* 7. Validate command_id */
    if (!cJSON_IsString(j_cmd_id) || !is_valid_id_string(j_cmd_id->valuestring, 64)) {
        ESP_LOGW(TAG, "Rejecting command: invalid command_id");
        publish_response(publish_fn, channel_vesta_id, NULL,
                         env->command_name, env->target,
                         VESTA_CMD_STATUS_REJECTED, "invalid_command_id", NULL);
        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
        goto cleanup;
    }

    /* 8. Validate vesta_id bound to authenticated channel identity */
    const cJSON *j_vesta_id = cJSON_GetObjectItemCaseSensitive(root, "vesta_id");
    if (!cJSON_IsString(j_vesta_id) || !is_valid_id_string(j_vesta_id->valuestring, 32)) {
        ESP_LOGW(TAG, "Rejecting command %s: invalid vesta_id", env->command_id);
        publish_response(publish_fn, channel_vesta_id, env->command_id,
                         env->command_name, env->target,
                         VESTA_CMD_STATUS_REJECTED, "invalid_vesta_id", NULL);
        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
        goto cleanup;
    }
    strlcpy(env->vesta_id, j_vesta_id->valuestring, sizeof(env->vesta_id));
    if (strcmp(env->vesta_id, channel_vesta_id) != 0) {
        ESP_LOGW(TAG, "Rejecting command %s: vesta_id mismatch against channel identity",
                 env->command_id);
        publish_response(publish_fn, channel_vesta_id, env->command_id,
                         env->command_name, env->target,
                         VESTA_CMD_STATUS_REJECTED, "vesta_id_channel_mismatch", NULL);
        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
        goto cleanup;
    }

    /* 9. Validate command against closed allowlist */
    if (!cJSON_IsString(j_cmd) || j_cmd->valuestring[0] == '\0') {
        publish_response(publish_fn, channel_vesta_id, env->command_id,
                         NULL, env->target,
                         VESTA_CMD_STATUS_REJECTED, "invalid_command", NULL);
        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
        goto cleanup;
    }
    env->command_type = parse_allowlisted_command(env->command_name);
    if (env->command_type == VESTA_CMD_UNKNOWN) {
        ESP_LOGW(TAG, "Rejecting command %s: '%s' not in closed allowlist",
                 env->command_id, env->command_name);
        publish_response(publish_fn, channel_vesta_id, env->command_id,
                         env->command_name, env->target,
                         VESTA_CMD_STATUS_REJECTED, "unknown_command", NULL);
        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
        goto cleanup;
    }

    /* 10. Validate target */
    if (!cJSON_IsString(j_target) || !is_valid_id_string(j_target->valuestring, 64)) {
        ESP_LOGW(TAG, "Rejecting command %s: invalid target", env->command_id);
        publish_response(publish_fn, channel_vesta_id, env->command_id,
                         env->command_name, NULL,
                         VESTA_CMD_STATUS_REJECTED, "invalid_target", NULL);
        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
        goto cleanup;
    }

    /* 11. Validate timeout_ms */
    int64_t timeout_val = 0;
    const cJSON *j_timeout = cJSON_GetObjectItemCaseSensitive(root, "timeout_ms");
    if (!json_get_exact_int64(j_timeout, &timeout_val) ||
        timeout_val < (int64_t)VESTA_CMD_MIN_TIMEOUT_MS ||
        timeout_val > (int64_t)VESTA_CMD_MAX_TIMEOUT_MS) {
        ESP_LOGW(TAG, "Rejecting command %s: invalid timeout_ms", env->command_id);
        publish_response(publish_fn, channel_vesta_id, env->command_id,
                         env->command_name, env->target,
                         VESTA_CMD_STATUS_REJECTED, "invalid_timeout_ms", NULL);
        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
        goto cleanup;
    }
    env->timeout_ms = (uint32_t)timeout_val;

    /* 12. Validate expires_at (absolute Unix epoch seconds) */
    int64_t expires_val = 0;
    const cJSON *j_expires = cJSON_GetObjectItemCaseSensitive(root, "expires_at");
    if (!json_get_exact_int64(j_expires, &expires_val) || expires_val <= 0) {
        ESP_LOGW(TAG, "Rejecting command %s: invalid expires_at", env->command_id);
        publish_response(publish_fn, channel_vesta_id, env->command_id,
                         env->command_name, env->target,
                         VESTA_CMD_STATUS_REJECTED, "invalid_expires_at", NULL);
        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
        goto cleanup;
    }
    env->expires_at = expires_val;

    /* 13. Validate optional params object */
    const cJSON *j_params = cJSON_GetObjectItemCaseSensitive(root, "params");
    if (j_params != NULL && !cJSON_IsObject(j_params)) {
        ESP_LOGW(TAG, "Rejecting command %s: params must be JSON object", env->command_id);
        publish_response(publish_fn, channel_vesta_id, env->command_id,
                         env->command_name, env->target,
                         VESTA_CMD_STATUS_REJECTED, "invalid_params", NULL);
        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
        goto cleanup;
    }

    /* 14. Persistent deduplication check (survives reconnect & reboot) */
    vesta_dedup_record_t prev_rec = {0};
    if (vesta_dedup_lookup(env->command_id, &prev_rec)) {
        bool ambiguous = (prev_rec.state == VESTA_DEDUP_ENTRY_IN_FLIGHT);
        vesta_cmd_status_t orig_st = ambiguous
            ? VESTA_CMD_STATUS_UNVERIFIED
            : (vesta_cmd_status_t)prev_rec.final_status;

        ESP_LOGW(TAG, "Duplicate command_id=%s (prior_state=%s, original_status=%s)",
                 env->command_id,
                 ambiguous ? "in_flight_interrupted" : "completed",
                 vesta_cmd_status_to_str(orig_st));

        cJSON *dup_data = cJSON_CreateObject();
        if (dup_data) {
            cJSON_AddStringToObject(dup_data, "duplicate_of", env->command_id);
            cJSON_AddStringToObject(dup_data, "prior_state",
                                    ambiguous ? "in_flight_interrupted" : "completed");
            cJSON_AddStringToObject(dup_data, "original_status",
                                    vesta_cmd_status_to_str(orig_st));
            cJSON_AddBoolToObject(dup_data, "ambiguous", ambiguous);
            cJSON_AddNumberToObject(dup_data, "recorded_at", (double)prev_rec.recorded_at);
        }

        publish_response(publish_fn, channel_vesta_id, env->command_id,
                         env->command_name, env->target,
                         VESTA_CMD_STATUS_DUPLICATE,
                         ambiguous ? "duplicate_after_ambiguous_interruption"
                                   : "duplicate_command_id",
                         dup_data);
        goto cleanup;
    }

    /* 15. Absolute expiration check against synchronized wall-clock time */
    if (!vesta_time_is_synced()) {
        ESP_LOGW(TAG, "Rejecting command %s: wall-clock not synced", env->command_id);
        publish_response(publish_fn, channel_vesta_id, env->command_id,
                         env->command_name, env->target,
                         VESTA_CMD_STATUS_REJECTED, "clock_not_synced", NULL);
        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
        goto cleanup;
    }

    int64_t now = (int64_t)time(NULL);
    if (now >= env->expires_at) {
        ESP_LOGW(TAG, "Rejecting expired command_id=%s (now=%lld >= expires_at=%lld)",
                 env->command_id, (long long)now, (long long)env->expires_at);
        publish_response(publish_fn, channel_vesta_id, env->command_id,
                         env->command_name, env->target,
                         VESTA_CMD_STATUS_REJECTED, "command_expired", NULL);
        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
        goto cleanup;
    }

    if (env->expires_at > now + VESTA_CMD_MAX_EXPIRY_WINDOW_S) {
        ESP_LOGW(TAG, "Rejecting command_id=%s: expires_at exceeds max window (%lld > %lld + %lld)",
                 env->command_id, (long long)env->expires_at,
                 (long long)now, (long long)VESTA_CMD_MAX_EXPIRY_WINDOW_S);
        publish_response(publish_fn, channel_vesta_id, env->command_id,
                         env->command_name, env->target,
                         VESTA_CMD_STATUS_REJECTED, "expires_at_too_far", NULL);
        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
        goto cleanup;
    }

    /* 16. Command-specific validation & Stage 6 dispatch */
    if (env->command_type != VESTA_CMD_SYSTEM_STATUS &&
        env->command_type != VESTA_CMD_DEVICE_DISCOVER &&
        env->command_type != VESTA_CMD_DEVICE_PRESENCE &&
        env->command_type != VESTA_CMD_DEVICE_WAKE &&
        env->command_type != VESTA_CMD_DEVICE_POWER_ON &&
        env->command_type != VESTA_CMD_DEVICE_APP_OPEN &&
        env->command_type != VESTA_CMD_DEVICE_MEDIA) {
        ESP_LOGW(TAG, "Rejecting allowlisted command %s (%s): not implemented in Stage 6",
                 env->command_id, env->command_name);
        publish_response(publish_fn, channel_vesta_id, env->command_id,
                         env->command_name, env->target,
                         VESTA_CMD_STATUS_REJECTED, "command_not_implemented_in_stage6", NULL);
        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
        goto cleanup;
    }

    vesta_firetv_action_t firetv_action = VESTA_FIRETV_ACTION_WAKE;
    vesta_firetv_app_t firetv_app = VESTA_FIRETV_APP_PRIME_VIDEO;
    vesta_cast_action_t cast_action = VESTA_CAST_ACTION_PLAY;
    vesta_cast_resolved_item_t cast_item;
    vesta_cast_init_default_item(VESTA_CAST_MEDIA_DEMO_AUDIO, &cast_item);

    if (env->command_type == VESTA_CMD_SYSTEM_STATUS) {
        if (strcmp(env->target, "self") != 0 && strcmp(env->target, channel_vesta_id) != 0) {
            ESP_LOGW(TAG, "Rejecting system.status %s: invalid target '%s'",
                     env->command_id, env->target);
            publish_response(publish_fn, channel_vesta_id, env->command_id,
                             env->command_name, env->target,
                             VESTA_CMD_STATUS_REJECTED, "invalid_target", NULL);
            vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
            goto cleanup;
        }
        if (j_params != NULL && j_params->child != NULL) {
            ESP_LOGW(TAG, "Rejecting system.status %s: unexpected params", env->command_id);
            publish_response(publish_fn, channel_vesta_id, env->command_id,
                             env->command_name, env->target,
                             VESTA_CMD_STATUS_REJECTED, "unexpected_params", NULL);
            vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
            goto cleanup;
        }
    } else if (env->command_type == VESTA_CMD_DEVICE_DISCOVER) {
        if (strcmp(env->target, "lan") != 0 && strcmp(env->target, "all") != 0 &&
            strcmp(env->target, "self") != 0 && strcmp(env->target, channel_vesta_id) != 0) {
            ESP_LOGW(TAG, "Rejecting device.discover %s: invalid target '%s'",
                     env->command_id, env->target);
            publish_response(publish_fn, channel_vesta_id, env->command_id,
                             env->command_name, env->target,
                             VESTA_CMD_STATUS_REJECTED, "invalid_target", NULL);
            vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
            goto cleanup;
        }
        if (j_params != NULL && j_params->child != NULL) {
            ESP_LOGW(TAG, "Rejecting device.discover %s: unexpected params", env->command_id);
            publish_response(publish_fn, channel_vesta_id, env->command_id,
                             env->command_name, env->target,
                             VESTA_CMD_STATUS_REJECTED, "unexpected_params", NULL);
            vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
            goto cleanup;
        }
    } else if (env->command_type == VESTA_CMD_DEVICE_PRESENCE) {
        if (j_params != NULL && j_params->child != NULL) {
            ESP_LOGW(TAG, "Rejecting device.presence %s: unexpected params", env->command_id);
            publish_response(publish_fn, channel_vesta_id, env->command_id,
                             env->command_name, env->target,
                             VESTA_CMD_STATUS_REJECTED, "unexpected_params", NULL);
            vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
            goto cleanup;
        }
    } else if (env->command_type == VESTA_CMD_DEVICE_WAKE ||
               env->command_type == VESTA_CMD_DEVICE_POWER_ON) {
        if (is_echo_dot_target(env->target)) {
            ESP_LOGW(TAG, "Refusing local command %s for Echo Dot: closed for local control",
                     env->command_id);
            cJSON *echo_data = cJSON_CreateObject();
            if (echo_data) {
                cJSON_AddStringToObject(echo_data, "device", "Echo Dot");
                cJSON_AddStringToObject(echo_data, "state", "closed_for_local_command");
                cJSON_AddStringToObject(echo_data, "local_control", "closed");
            }
            publish_response(publish_fn, channel_vesta_id, env->command_id,
                             env->command_name, env->target,
                             VESTA_CMD_STATUS_UNVERIFIED, "closed_for_local_command", echo_data);
            goto cleanup;
        }

        if (!is_firetv_target(env->target) && !is_xbox_target(env->target)) {
            ESP_LOGW(TAG, "Rejecting %s %s: target '%s' not supported",
                     env->command_name, env->command_id, env->target);
            publish_response(publish_fn, channel_vesta_id, env->command_id,
                             env->command_name, env->target,
                             VESTA_CMD_STATUS_REJECTED, "unsupported_target", NULL);
            vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
            goto cleanup;
        }

        /* Strictly allow only optional {"action": "<closed_action>"} in params */
        if (j_params != NULL) {
            for (const cJSON *p = j_params->child; p != NULL; p = p->next) {
                if (!p->string || strcmp(p->string, "action") != 0) {
                    ESP_LOGW(TAG, "Rejecting %s %s: unexpected param key",
                             env->command_name, env->command_id);
                    publish_response(publish_fn, channel_vesta_id, env->command_id,
                                     env->command_name, env->target,
                                     VESTA_CMD_STATUS_REJECTED, "unexpected_params", NULL);
                    vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                    goto cleanup;
                }
                if (!cJSON_IsString(p) || !vesta_firetv_parse_action(p->valuestring, &firetv_action)) {
                    ESP_LOGW(TAG, "Rejecting %s %s: unsupported action",
                             env->command_name, env->command_id);
                    publish_response(publish_fn, channel_vesta_id, env->command_id,
                                     env->command_name, env->target,
                                     VESTA_CMD_STATUS_REJECTED, "unsupported_action", NULL);
                    vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                    goto cleanup;
                }
                if ((env->command_type == VESTA_CMD_DEVICE_POWER_ON || is_xbox_target(env->target)) &&
                    firetv_action != VESTA_FIRETV_ACTION_WAKE) {
                    ESP_LOGW(TAG, "Rejecting %s %s: only 'wake' action allowed for this target",
                             env->command_name, env->command_id);
                    publish_response(publish_fn, channel_vesta_id, env->command_id,
                                     env->command_name, env->target,
                                     VESTA_CMD_STATUS_REJECTED, "unsupported_action", NULL);
                    vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                    goto cleanup;
                }
            }
        }
    } else if (env->command_type == VESTA_CMD_DEVICE_APP_OPEN) {
        if (is_echo_dot_target(env->target)) {
            ESP_LOGW(TAG, "Refusing device.app.open %s for Echo Dot: closed for local control",
                     env->command_id);
            cJSON *echo_data = cJSON_CreateObject();
            if (echo_data) {
                cJSON_AddStringToObject(echo_data, "device", "Echo Dot");
                cJSON_AddStringToObject(echo_data, "state", "closed_for_local_command");
                cJSON_AddStringToObject(echo_data, "local_control", "closed");
            }
            publish_response(publish_fn, channel_vesta_id, env->command_id,
                             env->command_name, env->target,
                             VESTA_CMD_STATUS_UNVERIFIED, "closed_for_local_command", echo_data);
            goto cleanup;
        }

        if (!is_firetv_target(env->target)) {
            ESP_LOGW(TAG, "Rejecting device.app.open %s: target '%s' not supported in Stage 5",
                     env->command_id, env->target);
            publish_response(publish_fn, channel_vesta_id, env->command_id,
                             env->command_name, env->target,
                             VESTA_CMD_STATUS_REJECTED, "unsupported_target_in_stage5", NULL);
            vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
            goto cleanup;
        }

        /* Strictly require {"app": "<fixed_allowlisted_app>"} and reject any extra key */
        bool has_app = false;
        if (j_params != NULL) {
            for (const cJSON *p = j_params->child; p != NULL; p = p->next) {
                if (!p->string || strcmp(p->string, "app") != 0) {
                    ESP_LOGW(TAG, "Rejecting device.app.open %s: unexpected param key",
                             env->command_id);
                    publish_response(publish_fn, channel_vesta_id, env->command_id,
                                     env->command_name, env->target,
                                     VESTA_CMD_STATUS_REJECTED, "unexpected_params", NULL);
                    vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                    goto cleanup;
                }
                if (!cJSON_IsString(p) || !vesta_firetv_parse_app(p->valuestring, &firetv_app)) {
                    ESP_LOGW(TAG, "Rejecting device.app.open %s: unsupported app",
                             env->command_id);
                    publish_response(publish_fn, channel_vesta_id, env->command_id,
                                     env->command_name, env->target,
                                     VESTA_CMD_STATUS_REJECTED, "unsupported_app", NULL);
                    vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                    goto cleanup;
                }
                has_app = true;
            }
        }
        if (!has_app) {
            ESP_LOGW(TAG, "Rejecting device.app.open %s: missing required 'app' param",
                     env->command_id);
            publish_response(publish_fn, channel_vesta_id, env->command_id,
                             env->command_name, env->target,
                             VESTA_CMD_STATUS_REJECTED, "missing_app_param", NULL);
            vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
            goto cleanup;
        }
    } else if (env->command_type == VESTA_CMD_DEVICE_MEDIA) {
        if (is_echo_dot_target(env->target)) {
            ESP_LOGW(TAG, "Refusing device.media %s for Echo Dot: closed for local control",
                     env->command_id);
            cJSON *echo_data = cJSON_CreateObject();
            if (echo_data) {
                cJSON_AddStringToObject(echo_data, "device", "Echo Dot");
                cJSON_AddStringToObject(echo_data, "state", "closed_for_local_command");
                cJSON_AddStringToObject(echo_data, "local_control", "closed");
            }
            publish_response(publish_fn, channel_vesta_id, env->command_id,
                             env->command_name, env->target,
                             VESTA_CMD_STATUS_UNVERIFIED, "closed_for_local_command", echo_data);
            goto cleanup;
        }

        if (!is_chromecast_target(env->target)) {
            ESP_LOGW(TAG, "Rejecting device.media %s: target '%s' not supported in Stage 6",
                     env->command_id, env->target);
            publish_response(publish_fn, channel_vesta_id, env->command_id,
                             env->command_name, env->target,
                             VESTA_CMD_STATUS_REJECTED, "unsupported_target_in_stage6", NULL);
            vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
            goto cleanup;
        }

        /*
         * Strictly allow:
         * - {"action": "stop"}
         * - {"action": "play"} (defaults to demo-audio from flash catalog)
         * - {"action": "play", "media": "<fixed_catalog_id>"}
         * - {"action": "play", "item": {item_id, title, media_type, source_kind, catalog_id, [mime_type], [stream_type]}}
         * Reject any unknown key (including any free url/uri).
         */
        bool has_action = false;
        bool has_media = false;
        bool has_item = false;
        const cJSON *j_item_obj = NULL;
        vesta_cast_media_t legacy_media = VESTA_CAST_MEDIA_DEMO_AUDIO;

        if (j_params != NULL) {
            for (const cJSON *p = j_params->child; p != NULL; p = p->next) {
                if (!p->string) {
                    publish_response(publish_fn, channel_vesta_id, env->command_id,
                                     env->command_name, env->target,
                                     VESTA_CMD_STATUS_REJECTED, "unexpected_params", NULL);
                    vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                    goto cleanup;
                }
                if (strcmp(p->string, "action") == 0) {
                    if (!cJSON_IsString(p) || !vesta_cast_parse_action(p->valuestring, &cast_action)) {
                        publish_response(publish_fn, channel_vesta_id, env->command_id,
                                         env->command_name, env->target,
                                         VESTA_CMD_STATUS_REJECTED, "unsupported_action", NULL);
                        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                        goto cleanup;
                    }
                    has_action = true;
                } else if (strcmp(p->string, "media") == 0) {
                    if (!cJSON_IsString(p) || !vesta_cast_parse_media(p->valuestring, &legacy_media)) {
                        publish_response(publish_fn, channel_vesta_id, env->command_id,
                                         env->command_name, env->target,
                                         VESTA_CMD_STATUS_REJECTED, "unsupported_media", NULL);
                        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                        goto cleanup;
                    }
                    has_media = true;
                } else if (strcmp(p->string, "item") == 0) {
                    if (!cJSON_IsObject(p)) {
                        publish_response(publish_fn, channel_vesta_id, env->command_id,
                                         env->command_name, env->target,
                                         VESTA_CMD_STATUS_REJECTED, "invalid_media_item", NULL);
                        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                        goto cleanup;
                    }
                    has_item = true;
                    j_item_obj = p;
                } else {
                    publish_response(publish_fn, channel_vesta_id, env->command_id,
                                     env->command_name, env->target,
                                     VESTA_CMD_STATUS_REJECTED, "unexpected_params", NULL);
                    vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                    goto cleanup;
                }
            }
        }
        if (!has_action) {
            publish_response(publish_fn, channel_vesta_id, env->command_id,
                             env->command_name, env->target,
                             VESTA_CMD_STATUS_REJECTED, "missing_action_param", NULL);
            vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
            goto cleanup;
        }
        if (cast_action == VESTA_CAST_ACTION_STOP && (has_media || has_item)) {
            publish_response(publish_fn, channel_vesta_id, env->command_id,
                             env->command_name, env->target,
                             VESTA_CMD_STATUS_REJECTED, "unexpected_params", NULL);
            vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
            goto cleanup;
        }
        if (has_media && has_item) {
            publish_response(publish_fn, channel_vesta_id, env->command_id,
                             env->command_name, env->target,
                             VESTA_CMD_STATUS_REJECTED, "unexpected_params", NULL);
            vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
            goto cleanup;
        }

        if (has_media) {
            vesta_cast_init_default_item(legacy_media, &cast_item);
        } else if (has_item && j_item_obj) {
            /*
             * Validate strict typed media library item:
             * - source_kind="catalog": requires item_id, title, media_type, catalog_id, [mime_type], [stream_type]
             * - source_kind="owner_library": requires item_id, title, media_type, media_url (public HTTPS), mime_type, [stream_type]
             */
            bool f_id = false, f_title = false, f_mtype = false, f_skind = false;
            bool f_cid = false, f_url = false, f_mime = false;
            vesta_cast_source_kind_t resolved_source = VESTA_CAST_SOURCE_CATALOG;
            vesta_cast_media_type_t resolved_mtype = VESTA_CAST_MEDIA_TYPE_AUDIO;
            const char *req_mtype = NULL;
            const char *req_mime = NULL;
            const char *req_title = NULL;
            const char *req_url = NULL;
            vesta_cast_media_t resolved_media = VESTA_CAST_MEDIA_DEMO_AUDIO;
            vesta_cast_stream_type_t resolved_stream = VESTA_CAST_STREAM_BUFFERED;
            char resolved_item_id[65] = {0};

            for (const cJSON *f = j_item_obj->child; f != NULL; f = f->next) {
                if (!f->string) {
                    publish_response(publish_fn, channel_vesta_id, env->command_id,
                                     env->command_name, env->target,
                                     VESTA_CMD_STATUS_REJECTED, "unexpected_params", NULL);
                    vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                    goto cleanup;
                }
                if (strcmp(f->string, "item_id") == 0) {
                    if (!cJSON_IsString(f) || !is_valid_id_string(f->valuestring, 64)) {
                        publish_response(publish_fn, channel_vesta_id, env->command_id,
                                         env->command_name, env->target,
                                         VESTA_CMD_STATUS_REJECTED, "invalid_media_item", NULL);
                        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                        goto cleanup;
                    }
                    strlcpy(resolved_item_id, f->valuestring, sizeof(resolved_item_id));
                    f_id = true;
                } else if (strcmp(f->string, "title") == 0) {
                    if (!cJSON_IsString(f) || f->valuestring[0] == '\0' ||
                        strlen(f->valuestring) > 64) {
                        publish_response(publish_fn, channel_vesta_id, env->command_id,
                                         env->command_name, env->target,
                                         VESTA_CMD_STATUS_REJECTED, "invalid_media_item", NULL);
                        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                        goto cleanup;
                    }
                    req_title = f->valuestring;
                    f_title = true;
                } else if (strcmp(f->string, "media_type") == 0) {
                    if (!cJSON_IsString(f)) {
                        publish_response(publish_fn, channel_vesta_id, env->command_id,
                                         env->command_name, env->target,
                                         VESTA_CMD_STATUS_REJECTED, "invalid_media_item", NULL);
                        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                        goto cleanup;
                    }
                    if (strcasecmp(f->valuestring, "audio") == 0) {
                        resolved_mtype = VESTA_CAST_MEDIA_TYPE_AUDIO;
                    } else if (strcasecmp(f->valuestring, "video") == 0) {
                        resolved_mtype = VESTA_CAST_MEDIA_TYPE_VIDEO;
                    } else {
                        publish_response(publish_fn, channel_vesta_id, env->command_id,
                                         env->command_name, env->target,
                                         VESTA_CMD_STATUS_REJECTED, "invalid_media_item", NULL);
                        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                        goto cleanup;
                    }
                    req_mtype = f->valuestring;
                    f_mtype = true;
                } else if (strcmp(f->string, "source_kind") == 0) {
                    if (!cJSON_IsString(f)) {
                        publish_response(publish_fn, channel_vesta_id, env->command_id,
                                         env->command_name, env->target,
                                         VESTA_CMD_STATUS_REJECTED, "unsupported_source_kind", NULL);
                        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                        goto cleanup;
                    }
                    if (strcasecmp(f->valuestring, "catalog") == 0) {
                        resolved_source = VESTA_CAST_SOURCE_CATALOG;
                    } else if (strcasecmp(f->valuestring, "owner_library") == 0) {
                        resolved_source = VESTA_CAST_SOURCE_OWNER_LIBRARY;
                    } else {
                        publish_response(publish_fn, channel_vesta_id, env->command_id,
                                         env->command_name, env->target,
                                         VESTA_CMD_STATUS_REJECTED, "unsupported_source_kind", NULL);
                        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                        goto cleanup;
                    }
                    f_skind = true;
                } else if (strcmp(f->string, "catalog_id") == 0) {
                    if (!cJSON_IsString(f) || !vesta_cast_parse_media(f->valuestring, &resolved_media)) {
                        publish_response(publish_fn, channel_vesta_id, env->command_id,
                                         env->command_name, env->target,
                                         VESTA_CMD_STATUS_REJECTED, "unsupported_catalog_id", NULL);
                        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                        goto cleanup;
                    }
                    f_cid = true;
                } else if (strcmp(f->string, "media_url") == 0) {
                    if (!cJSON_IsString(f) || f->valuestring[0] == '\0') {
                        publish_response(publish_fn, channel_vesta_id, env->command_id,
                                         env->command_name, env->target,
                                         VESTA_CMD_STATUS_REJECTED, "invalid_media_url", NULL);
                        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                        goto cleanup;
                    }
                    req_url = f->valuestring;
                    f_url = true;
                } else if (strcmp(f->string, "mime_type") == 0) {
                    if (!cJSON_IsString(f) || f->valuestring[0] == '\0' ||
                        strlen(f->valuestring) >= VESTA_CAST_MAX_MIME_LEN) {
                        publish_response(publish_fn, channel_vesta_id, env->command_id,
                                         env->command_name, env->target,
                                         VESTA_CMD_STATUS_REJECTED, "invalid_media_item", NULL);
                        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                        goto cleanup;
                    }
                    req_mime = f->valuestring;
                    f_mime = true;
                } else if (strcmp(f->string, "stream_type") == 0) {
                    if (!cJSON_IsString(f)) {
                        publish_response(publish_fn, channel_vesta_id, env->command_id,
                                         env->command_name, env->target,
                                         VESTA_CMD_STATUS_REJECTED, "invalid_media_item", NULL);
                        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                        goto cleanup;
                    }
                    if (strcasecmp(f->valuestring, "buffered") == 0) {
                        resolved_stream = VESTA_CAST_STREAM_BUFFERED;
                    } else if (strcasecmp(f->valuestring, "live") == 0) {
                        resolved_stream = VESTA_CAST_STREAM_LIVE;
                    } else {
                        publish_response(publish_fn, channel_vesta_id, env->command_id,
                                         env->command_name, env->target,
                                         VESTA_CMD_STATUS_REJECTED, "invalid_media_item", NULL);
                        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                        goto cleanup;
                    }
                } else {
                    publish_response(publish_fn, channel_vesta_id, env->command_id,
                                     env->command_name, env->target,
                                     VESTA_CMD_STATUS_REJECTED, "unexpected_params", NULL);
                    vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                    goto cleanup;
                }
            }

            if (!f_id || !f_title || !f_mtype || !f_skind) {
                publish_response(publish_fn, channel_vesta_id, env->command_id,
                                 env->command_name, env->target,
                                 VESTA_CMD_STATUS_REJECTED, "invalid_media_item", NULL);
                vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                goto cleanup;
            }

            if (resolved_source == VESTA_CAST_SOURCE_CATALOG) {
                if (!f_cid || f_url) {
                    publish_response(publish_fn, channel_vesta_id, env->command_id,
                                     env->command_name, env->target,
                                     VESTA_CMD_STATUS_REJECTED, "invalid_media_item", NULL);
                    vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                    goto cleanup;
                }
                if (strcasecmp(req_mtype, vesta_cast_media_to_type_str(resolved_media)) != 0 ||
                    (f_mime && strcasecmp(req_mime, vesta_cast_media_to_mime(resolved_media)) != 0)) {
                    publish_response(publish_fn, channel_vesta_id, env->command_id,
                                     env->command_name, env->target,
                                     VESTA_CMD_STATUS_REJECTED, "media_type_mismatch", NULL);
                    vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                    goto cleanup;
                }
                vesta_cast_init_default_item(resolved_media, &cast_item);
                cast_item.has_item_id = true;
                strlcpy(cast_item.item_id, resolved_item_id, sizeof(cast_item.item_id));
                cast_item.stream_type = resolved_stream;
                vesta_cast_sanitize_title(req_title, vesta_cast_media_to_title(resolved_media),
                                          cast_item.title, sizeof(cast_item.title));
            } else {
                /* source_kind == "owner_library": requires validated public HTTPS media_url + allowed mime_type */
                if (!f_url || !f_mime || f_cid) {
                    publish_response(publish_fn, channel_vesta_id, env->command_id,
                                     env->command_name, env->target,
                                     VESTA_CMD_STATUS_REJECTED, "invalid_media_item", NULL);
                    vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                    goto cleanup;
                }
                if (!vesta_cast_is_allowed_mime(resolved_mtype, req_mime)) {
                    publish_response(publish_fn, channel_vesta_id, env->command_id,
                                     env->command_name, env->target,
                                     VESTA_CMD_STATUS_REJECTED, "media_type_mismatch", NULL);
                    vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                    goto cleanup;
                }
                vesta_cast_url_err_t uerr = vesta_cast_validate_public_https_url(req_url);
                if (uerr != VESTA_CAST_URL_OK) {
                    const char *ureason = "invalid_media_url";
                    if (uerr == VESTA_CAST_URL_INSECURE_SCHEME) {
                        ureason = "insecure_media_url_scheme";
                    } else if (uerr == VESTA_CAST_URL_EMBEDDED_CREDENTIALS) {
                        ureason = "media_url_embedded_credentials";
                    } else if (uerr == VESTA_CAST_URL_PRIVATE_OR_LOCAL_HOST) {
                        ureason = "private_or_local_media_host";
                    }
                    publish_response(publish_fn, channel_vesta_id, env->command_id,
                                     env->command_name, env->target,
                                     VESTA_CMD_STATUS_REJECTED, ureason, NULL);
                    vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
                    goto cleanup;
                }

                memset(&cast_item, 0, sizeof(cast_item));
                cast_item.has_item_id = true;
                strlcpy(cast_item.item_id, resolved_item_id, sizeof(cast_item.item_id));
                cast_item.source_kind = VESTA_CAST_SOURCE_OWNER_LIBRARY;
                cast_item.media_type = resolved_mtype;
                cast_item.stream_type = resolved_stream;
                strlcpy(cast_item.mime_type, req_mime, sizeof(cast_item.mime_type));
                strlcpy(cast_item.media_url, req_url, sizeof(cast_item.media_url));
                vesta_cast_sanitize_title(req_title, "Midia da Biblioteca",
                                          cast_item.title, sizeof(cast_item.title));
            }
        }
    }

    /* 17. Write-ahead persist IN_FLIGHT record before execution */
    esp_err_t dedup_err = vesta_dedup_begin(env->command_id, env->expires_at, now,
                                            (uint8_t)VESTA_CMD_STATUS_PROCESSING);
    if (dedup_err != ESP_OK) {
        ESP_LOGE(TAG, "Aborting command %s: failed to persist dedup record (%s)",
                 env->command_id, esp_err_to_name(dedup_err));
        publish_response(publish_fn, channel_vesta_id, env->command_id,
                         env->command_name, env->target,
                         VESTA_CMD_STATUS_FAILED, "dedup_persist_failed", NULL);
        vesta_led_pulse_state(VESTA_LED_ERROR, 1000);
        goto cleanup;
    }

    /* 18. Emit received -> processing -> execute -> final status */
    ESP_LOGI(TAG, "Accepted command_id=%s cmd=%s target=%s timeout=%lums",
             env->command_id, env->command_name, env->target,
             (unsigned long)env->timeout_ms);

    publish_response(publish_fn, channel_vesta_id, env->command_id,
                     env->command_name, env->target,
                     VESTA_CMD_STATUS_RECEIVED, NULL, NULL);

    vesta_led_pulse_state(VESTA_LED_PROCESSING, 500);
    publish_response(publish_fn, channel_vesta_id, env->command_id,
                     env->command_name, env->target,
                     VESTA_CMD_STATUS_PROCESSING, NULL, NULL);

    vesta_cmd_status_t final_status = VESTA_CMD_STATUS_FAILED;
    const char *final_reason = NULL;
    cJSON *resp_data = NULL;
    if (env->command_type == VESTA_CMD_SYSTEM_STATUS) {
        execute_system_status(env, start_us, &final_status, &final_reason, &resp_data);
    } else if (env->command_type == VESTA_CMD_DEVICE_DISCOVER) {
        execute_device_discover(env, start_us, &final_status, &final_reason, &resp_data);
    } else if (env->command_type == VESTA_CMD_DEVICE_PRESENCE) {
        execute_device_presence(env, channel_vesta_id, start_us, &final_status, &final_reason, &resp_data);
    } else if (env->command_type == VESTA_CMD_DEVICE_WAKE ||
               env->command_type == VESTA_CMD_DEVICE_POWER_ON) {
        if (is_xbox_target(env->target)) {
            execute_xbox_wake(env, start_us, &final_status, &final_reason, &resp_data);
        } else {
            execute_firetv_command(env, firetv_action, start_us, &final_status, &final_reason, &resp_data);
        }
    } else if (env->command_type == VESTA_CMD_DEVICE_APP_OPEN) {
        execute_firetv_app_open(env, firetv_app, start_us, &final_status, &final_reason, &resp_data);
    } else if (env->command_type == VESTA_CMD_DEVICE_MEDIA) {
        execute_chromecast_media(env, cast_action, &cast_item, start_us, &final_status, &final_reason, &resp_data);
    }

    vesta_dedup_complete(env->command_id, (uint8_t)final_status, (int64_t)time(NULL));

    if (final_status == VESTA_CMD_STATUS_SUCCESS) {
        vesta_led_pulse_state(VESTA_LED_SUCCESS, 1200);
    } else if (final_status == VESTA_CMD_STATUS_FAILED ||
               final_status == VESTA_CMD_STATUS_TIMEOUT) {
        vesta_led_pulse_state(VESTA_LED_ERROR, 1200);
    }

    ESP_LOGI(TAG, "Completed command_id=%s status=%s",
             env->command_id, vesta_cmd_status_to_str(final_status));

    publish_response(publish_fn, channel_vesta_id, env->command_id,
                     env->command_name, env->target,
                     final_status, final_reason, resp_data);

cleanup:
    mbedtls_platform_zeroize(&cast_item, sizeof(cast_item));
    free(env);
    cJSON_Delete(root);
}

static void vesta_cmd_worker_task(void *arg)
{
    (void)arg;
    /* Pre-load or generate persistent ADB RSA-2048 keypair once on worker stack */
    vesta_adb_ensure_key();

    vesta_cmd_job_t *job = NULL;
    while (true) {
        if (xQueueReceive(s_cmd_queue, &job, portMAX_DELAY) == pdTRUE && job != NULL) {
            process_command_job(job);
            free(job->data);
            free(job);
            job = NULL;
        }
    }
}

esp_err_t vesta_cmd_init(void)
{
    if (s_cmd_queue && s_worker_task) {
        return ESP_OK;
    }
    s_cmd_queue = xQueueCreate(VESTA_CMD_QUEUE_DEPTH, sizeof(vesta_cmd_job_t *));
    if (!s_cmd_queue) {
        return ESP_ERR_NO_MEM;
    }
    BaseType_t ok = xTaskCreate(vesta_cmd_worker_task, "vesta_cmd_wk",
                                VESTA_CMD_WORKER_STACK_SIZE, NULL, 5, &s_worker_task);
    if (ok != pdPASS) {
        vQueueDelete(s_cmd_queue);
        s_cmd_queue = NULL;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "Command worker initialized (queue_depth=%u, stack=%u)",
             (unsigned)VESTA_CMD_QUEUE_DEPTH, (unsigned)VESTA_CMD_WORKER_STACK_SIZE);
    return ESP_OK;
}

void vesta_cmd_handle_message(const char *channel_vesta_id,
                              const char *topic,
                              int topic_len,
                              const char *data,
                              int data_len,
                              int total_data_len,
                              int current_offset,
                              bool retain,
                              vesta_cmd_publish_fn_t publish_fn)
{
    if (!channel_vesta_id || channel_vesta_id[0] == '\0') {
        return;
    }

    /* 1. Fast O(1) topic check in MQTT handler before allocating or enqueuing */
    char expected_topic[96] = {0};
    int exp_len = snprintf(expected_topic, sizeof(expected_topic), "vesta/%s/cmd",
                           channel_vesta_id);
    if (!topic || topic_len != exp_len || memcmp(topic, expected_topic, (size_t)exp_len) != 0) {
        ESP_LOGW(TAG, "Ignoring message on unexpected topic");
        return;
    }

    if (!s_cmd_queue) {
        ESP_LOGE(TAG, "Command worker not initialized; dropping message");
        return;
    }

    vesta_cmd_job_t *job = calloc(1, sizeof(vesta_cmd_job_t));
    if (!job) {
        ESP_LOGE(TAG, "Out of memory allocating command job");
        return;
    }

    strlcpy(job->channel_vesta_id, channel_vesta_id, sizeof(job->channel_vesta_id));
    job->data_len = data_len;
    job->total_data_len = total_data_len;
    job->current_offset = current_offset;
    job->retain = retain;
    job->start_us = esp_timer_get_time();
    job->publish_fn = publish_fn;

    if (data && data_len > 0 && data_len <= VESTA_CMD_MAX_PAYLOAD_LEN &&
        total_data_len == data_len && current_offset == 0) {
        job->data = malloc((size_t)data_len);
        if (!job->data) {
            ESP_LOGE(TAG, "Out of memory copying command payload");
            free(job);
            return;
        }
        memcpy(job->data, data, (size_t)data_len);
    }

    if (xQueueSend(s_cmd_queue, &job, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Command worker queue full; dropping incoming message");
        free(job->data);
        free(job);
    }
}
