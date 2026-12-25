/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Remotes that can be paired at once. Each paired remote keeps its own link.
#define BLE_REMOTE_MAX_REMOTES 2

// `remote` identifies the link that produced an event: 0..BLE_REMOTE_MAX_REMOTES-1.
// It is not the pairing order. A link's index stays fixed while it is up and is
// reused only after that link's disconnect callback has run. A paired remote
// that reconnects gets the index of its last link.
typedef void (*ble_remote_key_callback_t)(uint8_t remote, uint16_t usage_page, uint16_t usage,
                                        bool pressed, void *context);
typedef void (*ble_remote_disconnect_callback_t)(uint8_t remote, void *context);
typedef enum { BLE_REMOTE_SIRI_BUTTONS, BLE_REMOTE_SIRI_TOUCH, BLE_REMOTE_SIRI_NEW } ble_remote_siri_event_t;
// Siri reports use Apple's protocol, independently of the Atomic HID decoder.
// Data is valid only during this callback; copy it before returning.
// NEW has no data. It comes before the first report of a link whose remote is
// not the one that last had its index: what that one held down is not held here.
typedef void (*ble_remote_siri_callback_t)(uint8_t remote, ble_remote_siri_event_t event,
                                         const uint8_t *data, size_t size, void *context);
typedef struct {
    // Address bytes use the conventional printed order, most significant first.
    uint8_t address[6];
    uint8_t address_type;
    int8_t rssi;
    char name[48];
} ble_remote_peer_t;

// last_error of a paired remote whose pairing key is gone, here or on the remote.
// It stays until the remote connects. The remote is never paired again on its
// own: if it really lost its key, Unpair it and Pair it again.
#define BLE_REMOTE_KEY_MISSING 518

// One paired (bonded and saved) remote.
typedef struct {
    ble_remote_peer_t peer; // Identity address and name.
    bool waiting;           // Listening in the background for this remote to advertise.
    bool connecting;        // Reconnecting this remote.
    bool connected;
    bool unpairing;         // Bond removal or link termination is still in progress.
    int charging;           // While connected: -1 unknown, 0 not charging, 1 charging. Else -1.
    int battery_percent;    // Last reported level, kept while it sleeps; -1 until it reports one.
    int rssi;               // Connected link RSSI in dBm; 127 means unknown.
    int last_error;         // Error that ended this remote's last link, zero after success.
    bool link_failed;       // last_error is a link lost before security.
} ble_remote_paired_t;

typedef struct {
    bool ready;
    // Pairing another remote. These fields never describe an already paired remote.
    bool scanning;
    bool pairing;           // Automatic search/bonding operation is in progress.
    bool too_far;           // Weak supported-remote advertisements seen during pairing search.
    bool connecting;        // Connecting to a candidate during pairing.
    int last_error;         // Result of the last pairing attempt, zero after success.
    bool link_failed;       // last_error is a link lost before security, not a remote's refusal.
    ble_remote_peer_t peer; // Candidate of the current or last pairing attempt.
    // Paired remotes in pairing order, earliest first.
    size_t count;
    ble_remote_paired_t remotes[BLE_REMOTE_MAX_REMOTES];
} ble_remote_status_t;

// Start after the application has initialized NimBLE (Matter does this). This
// component never starts or stops the shared controller/host. Callbacks run on
// the NimBLE host task and must be short, enqueueing work rather than blocking.
esp_err_t ble_remote_start(ble_remote_key_callback_t callback, void *context);
// Register before start. Invoked when one remote's link is lost or it is unpaired;
// no key releases are reported for that remote's keys that were down, so the
// consumer cancels that remote's held input itself. Other remotes are unaffected.
void ble_remote_set_disconnect_callback(ble_remote_disconnect_callback_t callback, void *context);
void ble_remote_set_siri_callback(ble_remote_siri_callback_t callback, void *context);
// Search for another nearby HID or Gen 2/3 Siri Remote accepting a bond; skip
// rejected and already paired peers. Paired remotes stay connected. A remote
// whose link fails before security is tried up to twice more within the search.
// INVALID_STATE when BLE_REMOTE_MAX_REMOTES remotes are paired, a pairing or
// unpairing is in progress, or the saved remotes still cannot be read; it reads
// them again if that failed before. First removes a bond that a failed pairing
// or Unpair could not; if that fails again, the search does not start and
// last_error reports why.
esp_err_t ble_remote_start_pairing(uint32_t seconds);
// Unpair the paired remote with this identity address (printed order, as in
// ble_remote_peer_t). NOT_FOUND when no paired remote has it. Never clears Matter
// fabrics, other remotes or other BLE bonds.
esp_err_t ble_remote_unpair(const uint8_t address[6]);
void ble_remote_get_status(ble_remote_status_t *status);

// Shared-host admission. Hooks must be registered before start; they execute
// outside the remote mutex. Existing links remain connected during setup.
typedef bool (*ble_remote_radio_admit_t)(uint32_t seconds, void *context);
typedef void (*ble_remote_radio_done_t)(void *context);
void ble_remote_set_radio_hooks(ble_remote_radio_admit_t, ble_remote_radio_done_t, void *context);
// Suppress background reconnect of every paired remote and acknowledge controller
// cancellation before handing GAP to another setup workflow. Never cancels
// active remote pairing.
esp_err_t ble_remote_pause_background(bool paused);
// External Matter commissioning has priority over an uncommitted remote setup.
// Cancel only the attempted setup link; preserve previously bonded remotes.
esp_err_t ble_remote_cancel_setup(void);
// User Stop for a search or connection that has not saved a bond. Releases the
// radio without pausing background work. TIMEOUT: the abandoned link is closing.
esp_err_t ble_remote_stop_pairing(void);

#ifdef __cplusplus
}
#endif
