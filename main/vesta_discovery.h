#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Maximum age (in monotonic seconds) for a real device confirmation before its
 * presence expires and is no longer reported as present.
 */
#define VESTA_PRESENCE_TTL_S 120

/**
 * Initializes the in-RAM local device discovery and presence table.
 * IPs are stored strictly in volatile RAM for local probing and are NEVER
 * exported in MQTT responses or logs.
 */
esp_err_t vesta_discovery_init(void);

/**
 * Runs bounded local LAN discovery (SSDP, mDNS, ONVIF WS-Discovery, Xbox UDP 5050,
 * PS4 UDP 987) strictly within deadline_us (< envelope timeout_ms).
 *
 * Privacy contract: out_data contains ONLY sanitized name, type, state,
 * confidence, last_confirmed_ago_s, simulated flag, and local_control note
 * (never IP, MAC, or SSID).
 *
 * Returns ESP_OK on completion; sets *out_real_confirmed to the number of
 * real LAN devices confirmed during this discovery or still within TTL.
 */
esp_err_t vesta_discovery_run_discover(int64_t deadline_us,
                                       int *out_real_confirmed,
                                       cJSON **out_data);

/**
 * Checks presence for target ("all", "self", <vesta_id>, or a specific device
 * name/alias such as "xbox", "chromecast", "fire-tv", "ps4", "camera-1",
 * "echo-dot", "tomada-simulada", "interruptor-simulado") within deadline_us.
 *
 * Honesty contract:
 * - Expired entries (> VESTA_PRESENCE_TTL_S) are never reported as present.
 * - *out_confirmed is true ONLY when a real target device is confirmed alive.
 * - Simulated devices set *out_is_simulated = true and *out_confirmed = false.
 * - Echo Dot sets *out_is_closed_local = true and *out_confirmed = false.
 */
esp_err_t vesta_discovery_run_presence(const char *target,
                                       const char *channel_vesta_id,
                                       int64_t deadline_us,
                                       bool *out_confirmed,
                                       bool *out_is_simulated,
                                       bool *out_is_closed_local,
                                       bool *out_target_unknown,
                                       cJSON **out_data);

/**
 * Internal RAM-only helper to locate the Fire TV Stick's local IPv4 for ADB
 * (TCP 5555). Never logs or exports the IP address.
 */
bool vesta_discovery_locate_firetv_adb(int64_t deadline_us, uint32_t *out_ipv4_net);

/**
 * Internal RAM-only helper to locate the Chromecast's local IPv4 for Cast v2
 * (TLS TCP 8009). Never logs or exports the IP address.
 */
bool vesta_discovery_locate_chromecast(int64_t deadline_us, uint32_t *out_ipv4_net);

/**
 * Internal RAM-only helper returning cached Xbox Series S local IPv4 (if seen).
 * Never logs or exports the IP address.
 */
bool vesta_discovery_get_xbox_cached_ipv4(uint32_t *out_ipv4_net);

#ifdef __cplusplus
}
#endif
