/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#include "ble_remote.h"
#include "hid_keyboard.hpp"
#include "battery_status.hpp"
#include "gatt_layout.hpp"
#include "pairing_policy.hpp"
#include "siri_remote.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
extern "C" {
#include "host/ble_gap.h"
#include "host/ble_att.h"
#include "host/ble_hs.h"
#include "host/ble_hs_adv.h"
#include "host/ble_sm.h"
#include "host/ble_store.h"
#if MYNEWT_VAL(BLE_HS_PVCY)
// The pinned SDK's public ble_gap_unpair() masks controller and store errors.
// Use its checked privacy primitive so an unsuccessful Unpair remains retryable.
int ble_hs_pvcy_remove_entry(uint8_t addr_type, const uint8_t *addr);
#endif
}

#if !CONFIG_BT_NIMBLE_ENABLED || !CONFIG_BT_NIMBLE_ROLE_CENTRAL
#error "BLE remote requires the ESP-IDF NimBLE central options"
#endif
static_assert(ble::not_connected == BLE_HS_ENOTCONN && ble::hci_error_base == BLE_HS_ERR_HCI_BASE,
              "The pairing policy reads NimBLE host results");
// The top CMakeLists.txt sets these options for NimBLE.
static_assert(!MYNEWT_VAL(BLE_RESTART_PAIR), "NimBLE must not replace a saved remote's bond on its own");
static_assert(MYNEWT_VAL(BLE_SM_LVL) == 1, "NimBLE must refuse devices that ask to pair with Amity");
static_assert(BLE_REMOTE_KEY_MISSING == BLE_HS_HCI_ERR(BLE_ERR_PINKEY_MISSING), "The status names NimBLE's error");


namespace {
constexpr char kTag[] = "ble_remote";
constexpr size_t kMaxPeers = 16;
constexpr size_t kMaxRemotes = BLE_REMOTE_MAX_REMOTES;
constexpr uint16_t kNoLink = BLE_HS_CONN_HANDLE_NONE;
constexpr size_t kNameSize = sizeof(ble_remote_peer_t::name);
struct Candidate {
    ble_addr_t address;
    int8_t rssi;
    bool hid, connectable, attempted;
    // Attempts repeated after links that failed before security.
    unsigned link_retries = 0;
    ble::SiriGeneration siri = ble::SiriGeneration::None;
    bool supported() const { return siri != ble::SiriGeneration::Unsupported &&
        (hid || siri == ble::SiriGeneration::Gen2 || siri == ble::SiriGeneration::Gen3); }
};
SemaphoreHandle_t mutex;
// Wakes the worker. One place is enough: the worker looks at everything each time.
QueueHandle_t wakes;
// Readiness and the pairing of another remote; paired remotes are in `remotes`.
ble_remote_status_t state{};
std::vector<Candidate> candidates;
ble_remote_key_callback_t key_callback;
void *key_context;
ble_remote_disconnect_callback_t disconnect_callback;
void *disconnect_context;
ble_remote_siri_callback_t siri_callback;
void *siri_context;
struct InputReport { uint16_t handle; uint8_t map, id; };
struct BatteryCharacteristic { uint16_t handle, uuid; bool poll; };
// What setting up a link learned about its remote. The worker fills one and
// installs it in the link when the remote is ready.
struct Profile {
    ble::HidKeyboard keyboard{};
    bool siri = false;
    ble::SiriProfile siri_profile{};
    std::vector<InputReport> input_reports;
    std::vector<BatteryCharacteristic> batteries;
    int battery_percent = -1, charging = -1;
    char name[kNameSize] = "";
};
void update_battery(Profile &profile, uint16_t uuid, const uint8_t *data, size_t size) {
    if (profile.siri && uuid == ble::battery_power_state_uuid) {
        const int charging = ble::siri_charging_state(profile.siri_profile, data, size);
        if (charging >= 0) profile.charging = charging;
        return;
    }
    ble::BatteryStatus value{profile.battery_percent, profile.charging};
    if (ble::parse_battery(uuid, data, size, value)) {
        // A report without a level keeps the last one.
        if (value.percent >= 0) profile.battery_percent = value.percent;
        profile.charging = value.charging;
    }
}
// One connection. Its index in `links` is the `remote` argument of the
// callbacks for its events.
struct Link {
    uint32_t serial = 0; // Identifies this connection; zero while the slot is free.
    uint16_t handle = kNoLink;
    bool setup = false;       // Pairing a remote that is not saved yet.
    bool needs_setup = false; // A saved remote connected; the worker sets it up.
    bool encrypted = false, ready = false;
    bool forgetting = false;  // Its remote is being unpaired; its input is ignored.
    bool disconnect_reported = false;
    bool short_report_logged = false;
    ble_addr_t peer{};        // A saved remote's identity.
    Profile profile;
    // Link timing and signal strength for the link up/down log lines and status.
    int64_t connect_started_us = 0, link_up_us = 0, next_rssi_sample = 0, rssi_sampled_us = 0;
    int64_t next_read = 0;
    int8_t last_rssi = 0;
    bool have_rssi = false;
};
Link links[kMaxRemotes];
uint32_t link_serial;
// Unpair closes the link at once, removes the bond once no GAP procedure uses
// the resolving list, and drops the remote from the list once its link is down.
enum class Unpair { None, Requested, Started, Cleaned };
// A paired remote. `remotes` keeps pairing order, earliest first.
struct Remote {
    ble_addr_t address{}; // Identity.
    char name[kNameSize] = "";
    int link = -1;
    int last_link = -1; // The index of its last link, kept for its next one.
    bool waiting = false; // Listed by the pending background connection.
    Unpair unpair = Unpair::None;
    // The error that ended its last link, and that error when the link failed
    // before it carried security.
    int last_error = 0, link_failure = 0;
    // The key an earlier Pair stored is gone, here or on the remote. Set until
    // the remote is ready again; its repeated refusals stay out of the log.
    bool key_missing = false;
    // Failed links since the last ready one; sets the retry backoff.
    unsigned failures = 0;
    int64_t retry_at = 0;
    // The level its last link reported, kept while it sleeps; -1 until one does.
    int battery_percent = -1;
};
std::vector<Remote> remotes;
// Whether the saved list has been read. Pairing would replace it, so none
// starts before that.
bool remotes_read;

SemaphoreHandle_t procedure_done;
// Worker procedures have even tokens and background connections odd ones, so
// a connection event names the procedure that made it.
uintptr_t generation;
int procedure_status;
bool procedure_pending;
enum class Procedure { Gatt, Connect, Security };
Procedure procedure_kind;
uint16_t procedure_handle = kNoLink;
std::vector<ble_gatt_svc> services;
std::vector<ble_gatt_chr> characteristics;
std::vector<ble_gatt_dsc> descriptors;
std::vector<uint8_t> read_value;

// The candidate of the current or last pairing attempt.
ble_addr_t setup_peer{};
// The error that ended the last pairing attempt when its link failed before it
// carried security, or zero.
int setup_link_failure;
int64_t setup_started_us;
bool paired; // The current search paired a remote.
// The current search's attempt left a bond it could not remove.
bool attempt_cleanup_failed;
// Bonds a failed pairing or Unpair could not remove, and a remote list that
// could not be saved. The next Pair retries them before it searches.
std::vector<ble_addr_t> stale_bonds;
bool remotes_unsaved, retry_cleanup;
// The store can hold a bond that no saved remote needs. The worker looks once
// the radio is idle; until then it does not listen for remotes.
bool bonds_unchecked;
// The controller refused Unpair its part of a bond while Matter setup or Add
// Amity advertised. The worker retries it once neither does.
bool revocation_refused;
// When the current search ends. Its time runs from when the worker begins it, so
// that a busy worker does not shorten it; this is zero until then.
int64_t pairing_deadline;
uint32_t pending_scan_seconds;

// One pending connection covers every sleeping remote through the controller's
// filter accept list, so listening for several remotes costs no more airtime.
bool background_pending;
uintptr_t background_token = 1;
std::vector<ble_addr_t> background_set;
bool background_cancel_pending;
int64_t next_cancel_attempt;
// Background connections that failed without a link; sets their backoff.
unsigned background_failures;
int64_t background_retry_at, background_started_us;

std::atomic_bool radio_paused{false};
std::atomic_bool setup_cancelled{false};
// A user stopped the search; the abandoned setup must not report a failure.
std::atomic_bool pairing_stopped{false};
ble_remote_radio_admit_t radio_admit=nullptr;
ble_remote_radio_done_t radio_done=nullptr;
void *radio_context=nullptr;
std::atomic_bool radio_owned{false};

class RadioAdmission {
public:
    explicit RadioAdmission(uint32_t seconds) : accepted(!radio_admit||radio_admit(seconds,radio_context)) {}
    ~RadioAdmission(){if(accepted&&!committed&&radio_done)radio_done(radio_context);}
    void commit(){committed=true;radio_owned.store(true);}
    bool accepted;
private: bool committed=false;
};


class Guard {
public:
    Guard() { xSemaphoreTakeRecursive(mutex, portMAX_DELAY); }
    ~Guard() { xSemaphoreGiveRecursive(mutex); }
};

void to_public(ble_remote_peer_t &peer, const ble_addr_t &address) {
    for (size_t i = 0; i < 6; ++i) peer.address[i] = address.val[5 - i];
    peer.address_type = address.type;
}
bool same_address(const ble_addr_t &a, const ble_addr_t &b) {
    // Identity and ordinary addresses share the same public/random low bit.
    return (a.type & 1) == (b.type & 1) && !memcmp(a.val, b.val, 6);
}
void copy_name(char (&out)[kNameSize], const char *name) { snprintf(out, kNameSize, "%s", name); }

void on_key(uint16_t page, uint16_t usage, bool pressed, void *context) {
    if (key_callback)
        key_callback(static_cast<uint8_t>(reinterpret_cast<uintptr_t>(context)), page, usage, pressed, key_context);
}
Profile new_profile(int index) {
    Profile profile;
    profile.keyboard = ble::HidKeyboard(on_key, reinterpret_cast<void *>(static_cast<uintptr_t>(index)));
    return profile;
}

// NimBLE's key store takes an all-zero address as any peer. A device can claim it.
bool any_peer(const ble_addr_t &address) { return same_address(address, ble_addr_t{address.type, {}}); }

// Whether the key that Pair stored for this remote is still there.
bool has_key(const ble_addr_t &identity) {
    if (any_peer(identity)) return false;
    ble_store_key_sec key{};
    key.peer_addr = identity;
    key.peer_addr.type &= 1;
    ble_store_value_sec value{};
    return !ble_store_read_peer_sec(&key, &value) && value.ltk_present;
}

// Callers below hold the remote mutex unless they say otherwise.
int find_link(uint16_t handle) {
    if (handle == kNoLink) return -1;
    for (size_t i = 0; i < kMaxRemotes; ++i) if (links[i].serial && links[i].handle == handle) return int(i);
    return -1;
}
int setup_link() {
    for (size_t i = 0; i < kMaxRemotes; ++i) if (links[i].serial && links[i].setup) return int(i);
    return -1;
}
Link *live(int index, uint32_t serial) {
    return index >= 0 && serial && links[index].serial == serial ? &links[index] : nullptr;
}
Remote *find_remote(const ble_addr_t &address) {
    for (auto &remote : remotes) if (same_address(remote.address, address)) return &remote;
    return nullptr;
}
Remote *remote_of(int link) {
    for (auto &remote : remotes) if (remote.link == link) return &remote;
    return nullptr;
}
bool key_refused(int link) {
    const Remote *remote = remote_of(link);
    return remote && remote->key_missing;
}
void reset_link(int index) {
    links[index] = Link{};
    links[index].profile = new_profile(index);
}
// `remote` is null for a remote that is being paired.
uint32_t open_link(int index, uint16_t handle, const Remote *remote) {
    reset_link(index);
    if (!++link_serial) ++link_serial;
    links[index].serial = link_serial;
    links[index].handle = handle;
    links[index].link_up_us = esp_timer_get_time();
    if (siri_callback && !(remote && remote->last_link == index))
        siri_callback(uint8_t(index), BLE_REMOTE_SIRI_NEW, nullptr, 0, siri_context);
    return link_serial;
}
// The input code keeps what is held on a remote under its link index. So a
// paired remote returns to its last one, which no other remote takes. There is
// one for every remote, as none is being paired beside kMaxRemotes paired ones.
int open_slot(const Remote *remote) {
    if (remote && remote->last_link >= 0 && !links[remote->last_link].serial) return remote->last_link;
    for (size_t i = 0; i < kMaxRemotes; ++i)
        if (!links[i].serial && std::none_of(remotes.begin(), remotes.end(),
                                             [&](const Remote &other) { return other.last_link == int(i); })) return int(i);
    return -1;
}
bool setup_active() { return state.pairing || state.scanning || state.connecting || pending_scan_seconds; }
bool unpair_waiting() {
    return std::any_of(remotes.begin(), remotes.end(), [](const Remote &remote) {
        return remote.unpair == Unpair::Requested || remote.unpair == Unpair::Started;
    });
}
void wake() {
    const uint8_t item = 0;
    xQueueSend(wakes, &item, 0);
}

// Log lines name a link's remote by link index and by name, or by address.
std::string describe(int index, const ble_addr_t &address, const char *name) {
    char text[96];
    const int used = index >= 0 ? snprintf(text, sizeof(text), "Remote %d (", index) : snprintf(text, sizeof(text), "Remote (");
    if (name && *name) snprintf(text + used, sizeof(text) - used, "%s)", name);
    else snprintf(text + used, sizeof(text) - used, "%02X:%02X:%02X:%02X:%02X:%02X)", address.val[5], address.val[4],
                  address.val[3], address.val[2], address.val[1], address.val[0]);
    return text;
}
std::string describe(int index) {
    const Link &link = links[index];
    if (link.setup) return describe(index, setup_peer, nullptr);
    const Remote *remote = remote_of(index);
    return describe(index, link.peer, remote ? remote->name : nullptr);
}

constexpr char kNamespace[] = "ble_remote";
constexpr char kRemotesKey[] = "remotes";

esp_err_t erase_key(nvs_handle_t handle, const char *key) {
    const esp_err_t err = nvs_erase_key(handle, key);
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
}

// Saves every remote that Unpair has not removed, in pairing order.
esp_err_t persist_remotes() {
    std::vector<ble::SavedRemote> list;
    for (const auto &remote : remotes) {
        if (remote.unpair == Unpair::Cleaned) continue;
        ble::SavedRemote saved;
        saved.type = remote.address.type & 1;
        memcpy(saved.address.data(), remote.address.val, saved.address.size());
        saved.name = remote.name;
        list.push_back(saved);
    }
    const auto data = ble::encode_saved_remotes(list);
    if (data.empty()) return ESP_FAIL;
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = list.empty() ? erase_key(handle, kRemotesKey) : nvs_set_blob(handle, kRemotesKey, data.data(), data.size());
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

// Only a list that is not there is an empty one. One that could not be read is
// read again by the next Pair.
void load_remotes() {
    std::vector<uint8_t> data;
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kNamespace, NVS_READONLY, &handle);
    if (err == ESP_OK) {
        size_t size = 0;
        err = nvs_get_blob(handle, kRemotesKey, nullptr, &size);
        if (err == ESP_OK) {
            data.resize(size);
            err = nvs_get_blob(handle, kRemotesKey, data.data(), &size);
        }
        nvs_close(handle);
    }
    remotes_read = err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND;
    if (!remotes_read) {
        ESP_LOGW(kTag, "Reading the saved remotes failed: %s", esp_err_to_name(err));
        return;
    }
    std::vector<ble::SavedRemote> list;
    if (err == ESP_OK && !ble::decode_saved_remotes(data.data(), data.size(), kMaxRemotes, list)) {
        // Reading it again cannot help. The next remote that is paired replaces it.
        ESP_LOGW(kTag, "The saved remotes have an unknown format; pair them again");
        return;
    }
    for (const auto &saved : list) {
        Remote remote;
        remote.address.type = saved.type;
        memcpy(remote.address.val, saved.address.data(), sizeof(remote.address.val));
        copy_name(remote.name, saved.name.c_str());
        remotes.push_back(remote);
    }
    // A restart after a remote stored its keys and before it was saved leaves
    // its bond behind. Only a list that was read can tell which ones those are.
    bonds_unchecked = true;
}

// Each remote's GATT layout is saved under "l", its identity type and address.
void layout_key(char (&key)[16], const ble_addr_t &address) {
    snprintf(key, sizeof(key), "l%u%02x%02x%02x%02x%02x%02x", address.type & 1u, address.val[5], address.val[4],
             address.val[3], address.val[2], address.val[1], address.val[0]);
}

esp_err_t erase_layout(const ble_addr_t &address) {
    char key[16];
    layout_key(key, address);
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = erase_key(handle, key);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

// A layout without validators cannot be checked later, so that remote is
// always discovered in full.
esp_err_t store_layout(const ble_addr_t &address, const ble::GattLayout &layout) {
    const auto data = ble::encode_gatt_layout(layout);
    if (data.empty()) return erase_layout(address);
    char key[16];
    layout_key(key, address);
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(handle, key, data.data(), data.size());
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

bool load_layout(const ble_addr_t &address, ble::GattLayout &layout) {
    char key[16];
    layout_key(key, address);
    nvs_handle_t handle;
    if (nvs_open(kNamespace, NVS_READONLY, &handle) != ESP_OK) return false;
    size_t size = 0;
    std::vector<uint8_t> data;
    bool loaded = nvs_get_blob(handle, key, nullptr, &size) == ESP_OK && size &&
                  size <= ble::max_gatt_layout_size;
    if (loaded) {
        data.resize(size);
        loaded = nvs_get_blob(handle, key, data.data(), &size) == ESP_OK &&
                 ble::decode_gatt_layout(data.data(), size, layout);
    }
    nvs_close(handle);
    return loaded;
}

// The controller refuses to change its resolving list while it advertises.
constexpr int kRevocationRefused = BLE_HS_HCI_ERR(BLE_ERR_CMD_DISALLOWED);

int remove_peer(ble_addr_t address) {
    if (any_peer(address)) return 0;
    // A failed connection can still have its scan report's identity type.
    // Security records and controller commands use public/random (0/1).
    address.type &= 1;
    int refused = 0;
#if MYNEWT_VAL(BLE_HS_PVCY)
    // Revocation must precede deleting the security record which owns the IRK.
    const int privacy = ble_hs_pvcy_remove_entry(address.type, address.val);
    // A refused revocation needs a retry, but the record must not outlive a
    // restart meanwhile. The restart empties the resolving list, and NimBLE
    // fills it from the records.
    if (privacy == kRevocationRefused) refused = privacy;
    else if (privacy && privacy != BLE_HS_HCI_ERR(BLE_ERR_UNK_CONN_ID)) return privacy;
#endif
    const int stored = ble_store_util_delete_peer(&address);
    return stored && stored != BLE_HS_ENOENT ? stored : refused;
}

void add_stale_bond(const ble_addr_t &address) {
    for (const auto &stale : stale_bonds) if (same_address(stale, address)) return;
    stale_bonds.push_back(address);
}

// NimBLE stores the keys of a completed pairing under the identity that the
// device claims, over any key that identity already has. It does so right after
// it reports the completion, on its own task and under its host lock, where
// waiting for the remote mutex could deadlock. So the report decides what may
// be stored, and only NimBLE's task uses this.
struct {
    bool open = false;
    std::vector<ble_addr_t> taken; // Paired remotes other than the link's own.
} key_writes;
ble_store_write_fn *store_write;

int write_store(int type, const ble_store_value *value) {
    if (type == BLE_STORE_OBJ_TYPE_OUR_SEC || type == BLE_STORE_OBJ_TYPE_PEER_SEC || type == BLE_STORE_OBJ_TYPE_PEER_ADDR) {
        const ble_addr_t &identity = type == BLE_STORE_OBJ_TYPE_PEER_ADDR ? value->rpa_rec.peer_addr : value->sec.peer_addr;
        // NimBLE does not check the type. A key stored with another type than
        // public or random (0/1) could not be found or removed.
        if (!key_writes.open || any_peer(identity) || identity.type > 1) return BLE_HS_ESTORE_FAIL;
        for (const auto &remote : key_writes.taken) if (same_address(remote, identity)) return BLE_HS_ESTORE_FAIL;
    }
    return store_write(type, value);
}

// When NimBLE restarts after a fault, it installs its own store callbacks
// again. It then calls this, before it handles any link.
ble_hs_sync_fn *host_synced;
void on_host_sync() {
    ble_hs_cfg.store_write_cb = write_store;
    if (host_synced) host_synced();
}

int add_peer(int, ble_store_value *value, void *peers) {
    static_cast<std::vector<ble_addr_t> *>(peers)->push_back(value->sec.peer_addr);
    return 0;
}

// Caller holds the remote mutex. Only saved remotes need their keys. Any other
// key would take a place in NimBLE's small store for good.
int find_stale_bonds() {
    for (const int type : {BLE_STORE_OBJ_TYPE_OUR_SEC, BLE_STORE_OBJ_TYPE_PEER_SEC}) {
        std::vector<ble_addr_t> peers;
        const int err = ble_store_iterate(type, add_peer, &peers);
        if (err) return err;
        for (const auto &peer : peers) if (!find_remote(peer)) add_stale_bond(peer);
    }
    return 0;
}

// NimBLE asks for room when a record does not fit in its store. Matter's
// handler unpairs the oldest peer, which can be a paired remote. Refuse the
// record instead. A warning that the store is full does not stop a pairing.
int on_store_status(ble_store_status_event *event, void *) {
    return event->event_code == BLE_STORE_EVENT_FULL ? 0 : BLE_HS_ESTORE_CAP;
}

// Each procedure has a generation token. Delayed callbacks after timeout or
// disconnection cannot mutate the next operation's result.
void finish_procedure(int status) {
    procedure_status = status;
    procedure_pending = false;
    xSemaphoreGive(procedure_done);
}
void *begin_procedure(Procedure kind = Procedure::Gatt, uint16_t handle = kNoLink) {
    Guard lock;
    while (xSemaphoreTake(procedure_done, 0) == pdTRUE) {}
    generation += 2;
    procedure_pending = true;
    procedure_kind = kind;
    procedure_handle = handle;
    procedure_status = 0;
    return reinterpret_cast<void *>(generation);
}
bool current_procedure(uint16_t handle, void *token) {
    return procedure_pending && handle == procedure_handle && reinterpret_cast<uintptr_t>(token) == generation;
}
int wait_procedure(int start_status, uint32_t timeout_ms = 10000) {
    if (start_status) {
        Guard lock;
        procedure_pending = false;
        return start_status;
    }
    if (xSemaphoreTake(procedure_done, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        Guard lock;
        generation += 2;
        procedure_pending = false;
        return BLE_HS_ETIMEOUT;
    }
    Guard lock;
    return procedure_status;
}
int on_service(uint16_t handle, const ble_gatt_error *error, const ble_gatt_svc *service, void *token) {
    Guard lock;
    if (!current_procedure(handle, token)) return BLE_HS_EDONE;
    if (!error->status && service) {
        if (services.size() == 24) { finish_procedure(BLE_HS_ENOMEM); return BLE_HS_ENOMEM; }
        services.push_back(*service);
    } else finish_procedure(error->status == BLE_HS_EDONE ? 0 : error->status);
    return 0;
}
int on_characteristic(uint16_t handle, const ble_gatt_error *error, const ble_gatt_chr *chr, void *token) {
    Guard lock;
    if (!current_procedure(handle, token)) return BLE_HS_EDONE;
    if (!error->status && chr) {
        if (characteristics.size() == 48) { finish_procedure(BLE_HS_ENOMEM); return BLE_HS_ENOMEM; }
        characteristics.push_back(*chr);
    } else finish_procedure(error->status == BLE_HS_EDONE ? 0 : error->status);
    return 0;
}
int on_descriptor(uint16_t handle, const ble_gatt_error *error, uint16_t, const ble_gatt_dsc *dsc, void *token) {
    Guard lock;
    if (!current_procedure(handle, token)) return BLE_HS_EDONE;
    if (!error->status && dsc) {
        if (descriptors.size() == 16) { finish_procedure(BLE_HS_ENOMEM); return BLE_HS_ENOMEM; }
        descriptors.push_back(*dsc);
    } else finish_procedure(error->status == BLE_HS_EDONE ? 0 : error->status);
    return 0;
}
int on_read(uint16_t handle, const ble_gatt_error *error, ble_gatt_attr *attr, void *token) {
    Guard lock;
    if (!current_procedure(handle, token)) return BLE_HS_EDONE;
    if (!error->status && attr) {
        const size_t length = OS_MBUF_PKTLEN(attr->om);
        if (read_value.size() + length > 4096) { finish_procedure(BLE_HS_ENOMEM); return BLE_HS_ENOMEM; }
        const size_t offset = read_value.size();
        read_value.resize(offset + length);
        if (os_mbuf_copydata(attr->om, 0, length, read_value.data() + offset) != 0) {
            finish_procedure(BLE_HS_EBADDATA); return BLE_HS_EBADDATA;
        }
    } else finish_procedure(error->status == BLE_HS_EDONE ? 0 : error->status);
    return 0;
}
int on_write(uint16_t handle, const ble_gatt_error *error, ble_gatt_attr *, void *token) {
    Guard lock;
    if (current_procedure(handle, token)) finish_procedure(error->status);
    return 0;
}
int on_mtu(uint16_t handle, const ble_gatt_error *error, uint16_t, void *token) {
    Guard lock;
    if (current_procedure(handle, token)) finish_procedure(error->status);
    return 0;
}
int read_attribute(uint16_t handle, uint16_t attribute) {
    void *token = begin_procedure(Procedure::Gatt, handle);
    { Guard lock; read_value.clear(); }
    return wait_procedure(ble_gattc_read_long(handle, attribute, 0, on_read, token));
}
int write_attribute(uint16_t handle, uint16_t attribute, const void *value, size_t length) {
    void *token = begin_procedure(Procedure::Gatt, handle);
    return wait_procedure(ble_gattc_write_flat(handle, attribute, value, length, on_write, token));
}
bool att_error(int err) { return err > BLE_HS_ERR_ATT_BASE && err < BLE_HS_ERR_ATT_BASE + 0x100; }

// Called without the remote mutex.
void sample_rssi(int index, uint32_t serial) {
    uint16_t handle;
    {
        Guard lock;
        const Link *link = live(index, serial);
        if (!link) return;
        handle = link->handle;
    }
    int8_t rssi;
    // 127 means the controller has no measurement.
    if (ble_gap_conn_rssi(handle, &rssi) || rssi == 127) return;
    Guard lock;
    Link *link = live(index, serial);
    if (!link) return;
    link->last_rssi = rssi;
    link->rssi_sampled_us = esp_timer_get_time();
    link->have_rssi = true;
}

void log_link_up(int index, uint32_t serial) {
    sample_rssi(index, serial);
    Guard lock;
    const Link *link = live(index, serial);
    if (!link || !link->link_up_us || key_refused(index)) return;
    char rssi[16] = "unknown";
    if (link->have_rssi) snprintf(rssi, sizeof(rssi), "%d dBm", link->last_rssi);
    ESP_LOGI(kTag, "%s link up after %lld ms, RSSI %s", describe(index).c_str(),
             static_cast<long long>((link->link_up_us - link->connect_started_us) / 1000), rssi);
}

// NimBLE logs several lines for every attempt to connect and one for every
// read. The log is small, so attempts repeated after a refused key and the
// regular reads are kept out of it.
class QuietHost {
public:
    explicit QuietHost(bool repeated) : quiet(repeated) {
        if (!quiet) return;
        level = esp_log_level_get("NimBLE");
        esp_log_level_set("NimBLE", ESP_LOG_WARN);
    }
    ~QuietHost() { if (quiet) esp_log_level_set("NimBLE", level); }
private:
    const bool quiet;
    esp_log_level_t level = ESP_LOG_NONE;
};

// The first retry after a failure starts at once; later ones wait 0.1 s,
// doubling to at most 5 s.
int64_t backoff_us(unsigned failures) {
    if (failures <= 1) return 0;
    return std::min<int64_t>(100000LL << std::min(failures - 2, 6u), 5000000);
}
void count_failure(unsigned &failures) {
    if (failures < 16) ++failures;
}
// Sleeping, going out of range, and intentional link closure are normal for a
// paired remote.
int link_error(int reason) {
    return reason == BLE_HS_HCI_ERR(BLE_ERR_CONN_SPVN_TMO) || reason == BLE_HS_HCI_ERR(BLE_ERR_REM_USER_CONN_TERM) ||
           reason == BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL) ? 0 : reason;
}

// `link` is null for a link NimBLE never reported.
void log_link_down(const std::string &who, int reason, const Link *link) {
    const int64_t now = esp_timer_get_time();
    const bool hci = reason > BLE_HS_ERR_HCI_BASE && reason < BLE_HS_ERR_HCI_BASE + 0x100;
    const char *name = "host error";
    if (hci) switch (reason - BLE_HS_ERR_HCI_BASE) {
    case BLE_ERR_CONN_SPVN_TMO: name = "supervision timeout"; break;
    case BLE_ERR_REM_USER_CONN_TERM: name = "closed by remote"; break;
    case BLE_ERR_RD_CONN_TERM_RESRCS: name = "remote out of resources"; break;
    case BLE_ERR_RD_CONN_TERM_PWROFF: name = "remote powered off"; break;
    case BLE_ERR_CONN_TERM_LOCAL: name = "closed locally"; break;
    case BLE_ERR_LMP_LL_RSP_TMO: name = "link layer response timeout"; break;
    case BLE_ERR_CONN_TERM_MIC: name = "message integrity failure"; break;
    case BLE_ERR_CONN_ESTABLISHMENT: name = "failed to establish"; break;
    case BLE_ERR_AUTH_FAIL: name = "authentication failure"; break;
    default: name = "controller error"; break;
    }
    char rssi[40] = "unknown";
    if (link && link->have_rssi) snprintf(rssi, sizeof(rssi), "%d dBm %lld ms earlier", link->last_rssi,
                                          static_cast<long long>((now - link->rssi_sampled_us) / 1000));
    const int code = hci ? reason - BLE_HS_ERR_HCI_BASE : reason;
    char up[32] = "never reported up";
    if (link && link->link_up_us)
        snprintf(up, sizeof(up), "up %lld ms", static_cast<long long>((now - link->link_up_us) / 1000));
    // Intentional closure is routine; anything else is a dropped link.
    if (reason == BLE_HS_HCI_ERR(BLE_ERR_REM_USER_CONN_TERM) || reason == BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL))
        ESP_LOGI(kTag, "%s link down: %s (%s 0x%02x), %s, RSSI %s", who.c_str(), name, hci ? "HCI" : "status", code, up, rssi);
    else
        ESP_LOGW(kTag, "%s link down: %s (%s 0x%02x), %s, RSSI %s", who.c_str(), name, hci ? "HCI" : "status", code, up, rssi);
}

void end_background() {
    background_pending = false;
    for (auto &remote : remotes) remote.waiting = false;
}

// The background connection ended without a link; the remotes it listed
// report why they stopped waiting.
void background_failed(int err) {
    count_failure(background_failures);
    background_retry_at = esp_timer_get_time() + backoff_us(background_failures);
    for (const auto &address : background_set) if (Remote *remote = find_remote(address)) {
        remote->last_error = err;
        remote->link_failure = ble::pairing_link_failure(ble::PairingStage::Connecting, err) ? err : 0;
    }
    ESP_LOGW(kTag, "Listening for remotes failed: %d", err);
}

// A paired remote connected through the background connection, possibly one
// already cancelled. The worker sets it up.
void accept_background_link(uint16_t handle) {
    ble_gap_conn_desc desc{};
    Remote *remote = ble_gap_conn_find(handle, &desc) ? nullptr : find_remote(desc.peer_id_addr);
    const int index = open_slot(remote);
    // Without a stored key, starting security would pair with whatever device this is.
    if (!remote || remote->unpair != Unpair::None || remote->link >= 0 || index < 0 || !has_key(remote->address)) {
        ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
        return;
    }
    open_link(index, handle, remote);
    Link &link = links[index];
    link.peer = remote->address;
    link.needs_setup = true;
    link.connect_started_us = background_started_us;
    remote->link = index;
    remote->waiting = false;
    background_failures = 0;
}

int on_gap_event(ble_gap_event *event, void *arg) {
    Guard lock;
    const auto token = reinterpret_cast<uintptr_t>(arg);
    const bool background = token & 1;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT: {
        const int status = event->connect.status;
        const uint16_t handle = event->connect.conn_handle;
        if (background) {
            const bool current = background_pending && token == background_token;
            if (current) end_background();
            if (!status) accept_background_link(handle);
            else if (current) background_failed(status);
            // Start security/discovery or listen again promptly, without making
            // the host callback perform any blocking GATT operations.
            wake();
            break;
        }
        if (token != generation || !procedure_pending || procedure_kind != Procedure::Connect) {
            if (!status) ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
            break;
        }
        if (setup_cancelled.load() || pairing_stopped.load()) {
            if (!status) ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
            finish_procedure(BLE_HS_EAPP);
            break;
        }
        const int index = status ? -1 : open_slot(nullptr);
        if (!status && index < 0) {
            ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
            finish_procedure(BLE_HS_ENOMEM);
            break;
        }
        if (index >= 0) {
            open_link(index, handle, nullptr);
            links[index].setup = true;
            links[index].connect_started_us = setup_started_us;
        }
        finish_procedure(status);
        break;
    }
    case BLE_GAP_EVENT_PARING_COMPLETE: {
        // Only the remote that the user is pairing may add a key. A paired
        // remote may renew its own: with a stored key, NimBLE pairs on its link
        // only after that key encrypted it.
        const int index = event->pairing_complete.status ? -1 : find_link(event->pairing_complete.conn_handle);
        if (index < 0) break;
        const Remote *own = remote_of(index);
        key_writes.open = own ? own->unpair == Unpair::None && has_key(own->address)
                              : links[index].setup && state.connecting && !setup_cancelled.load() && !pairing_stopped.load();
        key_writes.taken.clear();
        for (const auto &remote : remotes) if (&remote != own) key_writes.taken.push_back(remote.address);
        break;
    }
    case BLE_GAP_EVENT_ENC_CHANGE: {
        key_writes.open = false; // The keys are stored by now.
        const int index = find_link(event->enc_change.conn_handle);
        if (index < 0) break;
        Link &link = links[index];
        ble_gap_conn_desc desc{};
        const int err = ble_gap_conn_find(link.handle, &desc);
        link.encrypted = !err && desc.sec_state.encrypted;
        if (link.encrypted && link.setup) setup_peer = desc.peer_id_addr;
        if (!link.encrypted && link.ready) ble_gap_terminate(link.handle, BLE_ERR_AUTH_FAIL);
        if (procedure_pending && procedure_kind == Procedure::Security && procedure_handle == link.handle)
            finish_procedure(event->enc_change.status ? event->enc_change.status : link.encrypted ? 0 : BLE_HS_EAUTHEN);
        break;
    }
    case BLE_GAP_EVENT_DISCONNECT: {
        const int reason = event->disconnect.reason;
        const int index = find_link(event->disconnect.conn.conn_handle);
        if (index < 0) {
            // NimBLE reports a central link only after reading the remote's
            // features and version. A link lost before then ends the attempt.
            const ble_addr_t &peer = event->disconnect.conn.peer_id_addr;
            if (background && background_pending && token == background_token) {
                end_background();
                Remote *remote = find_remote(peer);
                log_link_down(describe(-1, peer, remote ? remote->name : nullptr), reason, nullptr);
                if (remote) {
                    remote->last_error = remote->link_failure = reason;
                    count_failure(remote->failures);
                    remote->retry_at = esp_timer_get_time() + backoff_us(remote->failures);
                } else background_failed(reason);
                wake();
            } else if (!background && token == generation && procedure_pending && procedure_kind == Procedure::Connect) {
                log_link_down(describe(-1, setup_peer, nullptr), reason, nullptr);
                finish_procedure(reason);
            }
            break;
        }
        Link &link = links[index];
        if (!key_refused(index)) log_link_down(describe(index), reason, &link);
        if (link.setup) {
            // Keys that arrived after the worker cleaned up are stored by now.
            bonds_unchecked = true;
            setup_peer = event->disconnect.conn.peer_id_addr;
            // Preserve a failed pairing's Security Manager error when its
            // cleanup disconnect arrives; it is more useful than "locally terminated".
            if (!state.last_error && !pairing_stopped.load()) state.last_error = link_error(reason);
        } else if (Remote *remote = remote_of(index)) {
            if (remote->unpair == Unpair::None && (link.ready || !remote->last_error)) remote->last_error = link_error(reason);
            // A ready link that failed counts here; a failed setup was already
            // counted when the worker finished it.
            if (remote->last_error && link.ready) count_failure(remote->failures);
            remote->retry_at = esp_timer_get_time() + (remote->last_error ? backoff_us(remote->failures) : 0);
            if (link.profile.battery_percent >= 0) remote->battery_percent = link.profile.battery_percent;
            remote->last_link = index;
            remote->link = -1;
        }
        if (procedure_pending && procedure_handle == link.handle) finish_procedure(BLE_HS_ENOTCONN);
        if (!link.disconnect_reported && disconnect_callback) disconnect_callback(uint8_t(index), disconnect_context);
        reset_link(index);
        // Listen for the remote again without waiting for the worker's next turn.
        wake();
        break;
    }
    case BLE_GAP_EVENT_NOTIFY_RX: {
        const int index = find_link(event->notify_rx.conn_handle);
        if (index < 0) break;
        Link &link = links[index];
        if (!link.encrypted || link.forgetting) break;
        const size_t length = OS_MBUF_PKTLEN(event->notify_rx.om);
        for (const auto &characteristic : link.profile.batteries) {
            if (event->notify_rx.attr_handle != characteristic.handle || length > 7) continue;
            uint8_t value[7];
            if (!os_mbuf_copydata(event->notify_rx.om, 0, length, value))
                update_battery(link.profile, characteristic.uuid, value, length);
        }
        if (!link.ready || length > 512) break;
        if (link.profile.siri) {
            const uint16_t attribute = event->notify_rx.attr_handle;
            const bool touch = attribute == link.profile.siri_profile.touch_handle;
            if (siri_callback && (touch || attribute == link.profile.siri_profile.input_handle) && length <= 18) {
                uint8_t data[18];
                if (!os_mbuf_copydata(event->notify_rx.om, 0, length, data))
                    siri_callback(uint8_t(index), touch ? BLE_REMOTE_SIRI_TOUCH : BLE_REMOTE_SIRI_BUTTONS,
                                  data, length, siri_context);
            }
            break; // Never pass Apple's reports to the keyboard/Atomic adapter.
        }
        for (const auto &report : link.profile.input_reports) if (report.handle == event->notify_rx.attr_handle) {
            uint8_t data[512];
            const size_t size = link.profile.keyboard.report_size(report.map, report.id);
            if (length < size && !link.short_report_logged) {
                link.short_report_logged = true;
                ESP_LOGW(kTag, "%s sent %u bytes of a report of %u; such reports are ignored", describe(index).c_str(),
                         static_cast<unsigned>(length), static_cast<unsigned>(size));
            }
            if (!os_mbuf_copydata(event->notify_rx.om, 0, length, data))
                link.profile.keyboard.input(report.map, report.id, data, length);
            break;
        }
        break;
    }
    case BLE_GAP_EVENT_REPEAT_PAIRING:
        // Re-pairing requires explicitly forgetting the old peer in the UI.
        // Never silently discard a known remote's identity.
        return BLE_GAP_REPEAT_PAIRING_IGNORE;
    case BLE_GAP_EVENT_PASSKEY_ACTION:
        // Atomic and Siri use Just Works. Reject devices requiring a passkey rather
        // than injecting IDF's example fixed passkey or accepting comparison.
        ble_gap_terminate(event->passkey.conn_handle, BLE_ERR_AUTH_FAIL);
        if (procedure_pending && procedure_handle == event->passkey.conn_handle) finish_procedure(BLE_HS_EAUTHEN);
        break;
    default: break;
    }
    return 0;
}

// Discovery and link setup run on the worker, one GATT procedure at a time.

// Python negotiates 527 bytes for Siri remotes. This uses the existing shared
// host; mbuf chains carry reports larger than an ACL fragment.
int exchange_mtu(uint16_t handle) {
    int err = ble_att_set_preferred_mtu(527);
    if (err) return err;
    void *token = begin_procedure(Procedure::Gatt, handle);
    err = wait_procedure(ble_gattc_exchange_mtu(handle, on_mtu, token));
    return err == BLE_HS_EALREADY ? 0 : err;
}

// A report that does not fit the link's MTU arrives cut off. Only a keyboard
// with such a report is asked for a larger MTU: NimBLE ends the link of a remote
// that does not answer within 30 s. One that refuses keeps its short reports.
void fit_reports(uint16_t handle, size_t longest) {
    if (longest + 3 > ble_att_mtu(handle)) exchange_mtu(handle);
}

int discover_hid(uint16_t handle, const std::vector<ble_gatt_svc> &found_services, bool siri, Profile &profile,
                 ble::GattLayout &layout) {
    void *token;
    int err;
    uint8_t map_index = 0;
    for (const auto &service : found_services) {
        const uint16_t uuid = ble_uuid_u16(&service.uuid.u);
        if (uuid != 0x1812 && uuid != 0x180f && uuid != 0x1800) continue;
        if (siri && uuid == 0x1812) continue;
        { Guard lock; characteristics.clear(); }
        token = begin_procedure(Procedure::Gatt, handle);
        err = wait_procedure(ble_gattc_disc_all_chrs(handle, service.start_handle,
                                                    service.end_handle, on_characteristic, token));
        if (err) return err;
        const auto chars = characteristics;
        if (uuid == 0x1812) {
            if (map_index == 8) return BLE_HS_ENOMEM;
            auto map = std::find_if(chars.begin(), chars.end(), [](const ble_gatt_chr &c) {
                return ble_uuid_u16(&c.uuid.u) == 0x2a4b;
            });
            if (map == chars.end()) return BLE_HS_ENOENT;
            if ((err = read_attribute(handle, map->val_handle))) return err;
            if (!profile.keyboard.add_map(map_index, read_value.data(), read_value.size())) return BLE_HS_ENOTSUP;
            layout.maps.push_back(read_value);
            fit_reports(handle, profile.keyboard.longest_report()); // Before its reports are subscribed to.
        }
        for (size_t c = 0; c < chars.size(); ++c) {
            const auto &chr = chars[c];
            const uint16_t cuuid = ble_uuid_u16(&chr.uuid.u);
            if (uuid == 0x1800 && cuuid == 0x2a00) {
                if (!read_attribute(handle, chr.val_handle)) {
                    const size_t len = std::min(read_value.size(), sizeof(profile.name) - 1);
                    memcpy(profile.name, read_value.data(), len); profile.name[len] = 0;
                }
                continue;
            }
            if (uuid == 0x1812 && cuuid == 0x2a4e) {
                const uint8_t mode = 1; // Report protocol, needed for NKRO and consumer controls.
                const bool without_response = chr.properties & BLE_GATT_CHR_PROP_WRITE_NO_RSP;
                if (without_response)
                    err = ble_gattc_write_no_rsp_flat(handle, chr.val_handle, &mode, 1);
                else if (chr.properties & BLE_GATT_CHR_PROP_WRITE) err = write_attribute(handle, chr.val_handle, &mode, 1);
                else continue;
                if (err) return err;
                layout.protocol_mode = chr.val_handle;
                layout.protocol_mode_without_response = without_response;
                continue;
            }
            const bool battery = uuid == 0x180f && ble::battery_characteristic(cuuid);
            if (!battery && !(uuid == 0x1812 && cuuid == 0x2a4d && (chr.properties & BLE_GATT_CHR_PROP_NOTIFY))) continue;
            if (battery) {
                const bool readable = chr.properties & BLE_GATT_CHR_PROP_READ;
                profile.batteries.push_back({chr.val_handle, cuuid, readable});
                layout.batteries.push_back({chr.val_handle, cuuid, 0, readable, 0});
                ESP_LOGI(kTag, "Battery characteristic 0x%04x", cuuid);
                if ((chr.properties & BLE_GATT_CHR_PROP_READ) && !read_attribute(handle, chr.val_handle))
                    update_battery(profile, cuuid, read_value.data(), read_value.size());
            }
            const uint16_t end = c + 1 < chars.size() ? chars[c + 1].def_handle - 1 : service.end_handle;
            if (end <= chr.val_handle) continue;
            { Guard lock; descriptors.clear(); }
            token = begin_procedure(Procedure::Gatt, handle);
            err = wait_procedure(ble_gattc_disc_all_dscs(handle, chr.val_handle, end, on_descriptor, token));
            if (err) {
                if (!battery) return err;
                ESP_LOGW(kTag, "Battery descriptor discovery failed: %d", err);
                continue;
            }
            uint16_t ccc = 0, reference = 0;
            for (const auto &desc : descriptors) {
                const uint16_t duuid = ble_uuid_u16(&desc.uuid.u);
                if (duuid == 0x2902) ccc = desc.handle;
                if (duuid == 0x2908) reference = desc.handle;
            }
            if (!ccc || !(chr.properties & (BLE_GATT_CHR_PROP_NOTIFY | BLE_GATT_CHR_PROP_INDICATE))) continue;
            const uint8_t notify[] = {static_cast<uint8_t>((chr.properties & BLE_GATT_CHR_PROP_NOTIFY) ? 1 : 2), 0};
            if (!battery) {
                if (!reference) return BLE_HS_ENOENT;
                if ((err = read_attribute(handle, reference))) return err;
                if (read_value.size() != 2) return BLE_HS_EBADDATA;
                if (read_value[1] != 1) continue; // Only input reports produce key events.
                if (profile.input_reports.size() == 16) return BLE_HS_ENOMEM;
                profile.input_reports.push_back(InputReport{chr.val_handle, map_index, read_value[0]});
                layout.reports.push_back({chr.val_handle, ccc, map_index, read_value[0], notify[0]});
            } else {
                layout.batteries.back().ccc = ccc;
                layout.batteries.back().subscription = notify[0];
            }
            if ((err = write_attribute(handle, ccc, notify, sizeof(notify)))) {
                if (!battery) return err; // Optional telemetry must not prevent HID use.
                ESP_LOGW(kTag, "Battery subscription failed: %d", err);
            } else if (battery) {
                for (auto &entry : profile.batteries) if (entry.handle == chr.val_handle) entry.poll = false;
            }
        }
        if (uuid == 0x1812) ++map_index;
    }
    return siri || !profile.input_reports.empty() ? 0 : BLE_HS_ENOENT;
}

// Apple's firmware-specific report setup, repeated on every connection.
int start_siri_reports(uint16_t handle, const ble::SiriProfile &siri) {
    int err;
    const uint8_t notify[] = {1, 0};
    for (size_t i = 0; i < siri.notification_count; ++i)
        if ((err = write_attribute(handle, siri.notification_handles[i], notify, sizeof(notify)))) return err;
    for (size_t i = 0; i < siri.init_count; ++i)
        if ((err = write_attribute(handle, siri.init_handle, siri.init_values[i].data(), 2))) return err;
    return 0;
}

// The Database Hash identifies this GATT layout on later connections. It is
// optional; a remote without one is discovered in full every time.
void discover_database_hash(uint16_t handle, const std::vector<ble_gatt_svc> &found_services, ble::GattLayout &layout) {
    for (const auto &service : found_services) {
        if (ble_uuid_u16(&service.uuid.u) != 0x1801) continue;
        { Guard lock; characteristics.clear(); }
        void *token = begin_procedure(Procedure::Gatt, handle);
        if (wait_procedure(ble_gattc_disc_all_chrs(handle, service.start_handle,
                                                   service.end_handle, on_characteristic, token))) return;
        const auto chars = characteristics;
        for (const auto &chr : chars)
            if (ble_uuid_u16(&chr.uuid.u) == 0x2b2a && !read_attribute(handle, chr.val_handle) && read_value.size() == 16)
                layout.validators.push_back({chr.val_handle, read_value});
        return;
    }
}

int discover_remote(uint16_t handle, ble::SiriGeneration advertised, Profile &profile, ble::GattLayout &layout) {
    { Guard lock; services.clear(); }
    void *token = begin_procedure(Procedure::Gatt, handle);
    int err = wait_procedure(ble_gattc_disc_all_svcs(handle, on_service, token));
    if (err) return err;
    const auto found_services = services;
    uint16_t product = 0, firmware = 0;
    bool have_firmware = false, apple = false;
    ble::GattLayout::Validator firmware_validator;
    const bool advertised_siri = advertised == ble::SiriGeneration::Gen2 ||
                                 advertised == ble::SiriGeneration::Gen3;
    // Probe Device Information on every connection, including saved identities
    // and HID-only advertisements. Early Siri Remotes must not fall back to HID.
    for (const auto &service : found_services) {
        if (ble_uuid_u16(&service.uuid.u) != 0x180a) continue;
        { Guard lock; characteristics.clear(); }
        token = begin_procedure(Procedure::Gatt, handle);
        err = wait_procedure(ble_gattc_disc_all_chrs(handle, service.start_handle,
                                                    service.end_handle, on_characteristic, token));
        if (err) {
            if (advertised_siri) return err;
            continue;
        }
        const auto chars = characteristics;
        for (const auto &chr : chars) {
            const uint16_t uuid = ble_uuid_u16(&chr.uuid.u);
            if (uuid != 0x2a50 && uuid != 0x2a26) continue;
            err = read_attribute(handle, chr.val_handle);
            if (err) {
                if (advertised_siri) return err;
                continue; // Optional information on ordinary HID keyboards.
            }
            if (uuid == 0x2a50) apple = ble::siri_parse_pnp(read_value.data(), read_value.size(), product);
            else {
                have_firmware = ble::siri_parse_firmware(read_value.data(), read_value.size(), firmware);
                firmware_validator = {chr.val_handle, read_value};
            }
        }
    }
    if (apple && (product == 0x0266 || product == 0x026d)) return BLE_HS_ENOTSUP;
    const bool supported_siri = apple && ble::siri_supported_product(product);
    if (advertised_siri && !supported_siri) return BLE_HS_ENOTSUP;
    if (supported_siri) {
        if (!have_firmware) return BLE_HS_EBADDATA;
        if ((err = exchange_mtu(handle))) return err;
        profile.siri_profile = ble::siri_profile(firmware);
        profile.siri = true;
        snprintf(profile.name, sizeof(profile.name), "Siri Remote, Gen %u", product == 0x0314 ? 2 : 3);
        ESP_LOGI(kTag, "Siri Remote product 0x%04x firmware 0x%04x", product, firmware);
        // Apple's profile depends on the firmware, so an update invalidates the saved layout.
        layout.siri = true;
        layout.siri_firmware = firmware;
        layout.validators.push_back(firmware_validator);
    }
    discover_database_hash(handle, found_services, layout);
    // Siri uses dynamically discovered battery and name characteristics, while
    // its input service requires Apple's firmware-specific setup, below.
    if ((err = discover_hid(handle, found_services, supported_siri, profile, layout))) return err;
    if (!supported_siri) return 0;
    if ((err = start_siri_reports(handle, profile.siri_profile))) return err;
    // Read telemetry after enabling Apple's reports, matching Python setup.
    const auto battery_reads = profile.batteries;
    for (const auto &entry : battery_reads) if (!read_attribute(handle, entry.handle))
        update_battery(profile, entry.uuid, read_value.data(), read_value.size());
    return 0;
}

// Reuses a paired remote's saved layout once its validators read back
// unchanged. Returns false to run full discovery on the same link.
bool restore_remote(uint16_t handle, const ble_addr_t &identity, Profile &profile, ble::GattLayout &layout) {
    {
        Guard lock;
        ble_gap_conn_desc desc{};
        if (ble_gap_conn_find(handle, &desc) || !same_address(desc.peer_id_addr, identity)) return false;
    }
    if (!load_layout(identity, layout)) return false;
    ble_addr_t cached{};
    cached.type = layout.peer_type;
    memcpy(cached.val, layout.peer.data(), sizeof(cached.val));
    if (!same_address(cached, identity)) return false;
    for (const auto &validator : layout.validators) {
        const int err = read_attribute(handle, validator.handle);
        bool unchanged;
        { Guard lock; unchanged = !err && read_value == validator.value; }
        if (unchanged) continue;
        // A different value or an attribute error means the database changed;
        // a lost link says nothing about the layout.
        if (!err || att_error(err)) {
            ESP_LOGI(kTag, "Remote GATT layout changed; discovering again");
            erase_layout(identity);
        }
        return false;
    }
    for (size_t i = 0; i < layout.maps.size(); ++i)
        if (!profile.keyboard.add_map(static_cast<uint8_t>(i), layout.maps[i].data(), layout.maps[i].size())) return false;
    for (const auto &report : layout.reports) profile.input_reports.push_back({report.handle, report.map, report.id});
    for (const auto &battery : layout.batteries) profile.batteries.push_back({battery.handle, battery.uuid, battery.readable});
    profile.siri = layout.siri;
    if (!layout.siri) return true;
    profile.siri_profile = ble::siri_profile(layout.siri_firmware);
    int err = exchange_mtu(handle);
    if (!err) err = start_siri_reports(handle, profile.siri_profile);
    if (err && att_error(err)) erase_layout(identity);
    return !err;
}

// Repeats the remaining per-connection setup after a restored remote is ready.
// Paired remotes keep their subscriptions, so input can arrive before this ends.
int complete_restore(int index, uint32_t serial, uint16_t handle, const ble::GattLayout &layout) {
    int err;
    size_t longest = 0;
    {
        Guard lock;
        if (const Link *link = live(index, serial)) longest = link->profile.keyboard.longest_report();
    }
    fit_reports(handle, longest);
    if (layout.protocol_mode) {
        const uint8_t mode = 1;
        err = layout.protocol_mode_without_response
                  ? ble_gattc_write_no_rsp_flat(handle, layout.protocol_mode, &mode, 1)
                  : write_attribute(handle, layout.protocol_mode, &mode, 1);
        if (err) return err;
    }
    for (const auto &report : layout.reports) {
        const uint8_t value[] = {report.subscription, 0};
        if ((err = write_attribute(handle, report.ccc, value, sizeof(value)))) return err;
    }
    for (const auto &battery : layout.batteries) {
        if (battery.ccc) {
            const uint8_t value[] = {battery.subscription, 0};
            if ((err = write_attribute(handle, battery.ccc, value, sizeof(value)))) {
                ESP_LOGW(kTag, "Battery subscription failed: %d", err);
            } else {
                Guard lock;
                if (Link *link = live(index, serial))
                    for (auto &entry : link->profile.batteries) if (entry.handle == battery.handle) entry.poll = false;
            }
        }
        if (battery.readable && !read_attribute(handle, battery.handle)) {
            Guard lock;
            if (Link *link = live(index, serial)) update_battery(link->profile, battery.uuid, read_value.data(), read_value.size());
        }
    }
    return 0;
}

// Sets up a paired remote that the background connection reconnected.
// Called without the remote mutex.
void set_up_remote(int index) {
    uint32_t serial;
    uint16_t handle;
    ble_addr_t identity;
    {
        Guard lock;
        Link &link = links[index];
        if (!link.serial || !link.needs_setup) return;
        link.needs_setup = false;
        serial = link.serial;
        handle = link.handle;
        identity = link.peer;
    }
    log_link_up(index, serial);
    auto stage = ble::PairingStage::Securing;
    begin_procedure(Procedure::Security, handle);
    int err = ble_gap_security_initiate(handle);
    if (err == BLE_HS_EALREADY) {
        // The remote has already asked for security, so NimBLE is encrypting
        // the link. The refused request made NimBLE forget that and report no
        // result: let the encryption finish, then ask again.
        ble_gap_conn_desc desc{};
        for (int waited = 0; !(err = ble_gap_conn_find(handle, &desc)) && !desc.sec_state.encrypted && waited < 5000; waited += 20)
            vTaskDelay(pdMS_TO_TICKS(20));
        if (!err) {
            begin_procedure(Procedure::Security, handle);
            err = ble_gap_security_initiate(handle);
        }
    }
    err = wait_procedure(err, 30000);
    if (!err) stage = ble::PairingStage::Secured;
    Profile profile = new_profile(index);
    ble::GattLayout layout;
    bool reused = false;
    if (!err) {
        reused = restore_remote(handle, identity, profile, layout);
        if (!reused) {
            profile = new_profile(index);
            layout = {};
            err = discover_remote(handle, ble::SiriGeneration::None, profile, layout);
        }
    }
    bool renamed = false;
    {
        Guard lock;
        Link *link = live(index, serial);
        // A link lost during setup is gone already; its remote still counts the failure.
        Remote *remote = link ? remote_of(index) : find_remote(identity);
        ble_gap_conn_desc desc{};
        if (!err) err = link ? ble_gap_conn_find(handle, &desc) : BLE_HS_ENOTCONN;
        if (!err && (!desc.sec_state.bonded || !desc.sec_state.encrypted)) err = BLE_HS_EAUTHEN;
        if (!err && (!remote || remote->unpair != Unpair::None || link->forgetting)) err = BLE_HS_EAPP;
        if (!err) {
            // Discovery reads the remote's current name.
            if (!reused && profile.name[0] && strcmp(profile.name, remote->name)) {
                copy_name(remote->name, profile.name);
                renamed = true;
            }
            link->profile = std::move(profile);
            link->ready = true;
            remote->last_error = remote->link_failure = 0;
            remote->key_missing = false;
            remote->failures = 0;
            ESP_LOGI(kTag, "%s ready: %u HID report characteristics, %s layout", describe(index).c_str(),
                     static_cast<unsigned>(link->profile.input_reports.size()), reused ? "saved" : "discovered");
        } else {
            const bool key_missing = err == BLE_REMOTE_KEY_MISSING;
            const bool repeated = key_missing && remote && remote->key_missing;
            const QuietHost quiet(repeated);
            if (!repeated)
                ESP_LOGW(kTag, "%s setup failed: %d%s", describe(index, identity, remote ? remote->name : nullptr).c_str(),
                         err, key_missing ? " (pairing key missing)" : "");
            if (remote && remote->unpair == Unpair::None) {
                // The disconnect reason of a lost link says more than its loss.
                if (link || err != BLE_HS_ENOTCONN || !remote->last_error) remote->last_error = err;
                remote->link_failure = ble::pairing_link_failure(stage, err) ? remote->last_error : 0;
                if (key_missing) remote->key_missing = true;
                count_failure(remote->failures);
                remote->retry_at = esp_timer_get_time() + backoff_us(remote->failures);
            }
            if (link) ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
        }
        if (renamed && persist_remotes() != ESP_OK) remotes_unsaved = true;
    }
    if (!err && !reused) {
        layout.peer_type = identity.type & 1;
        memcpy(layout.peer.data(), identity.val, layout.peer.size());
        const esp_err_t stored = store_layout(identity, layout);
        if (stored != ESP_OK) ESP_LOGW(kTag, "Saving remote layout failed: %s", esp_err_to_name(stored));
    }
    if (err || !reused) return;
    const int setup = complete_restore(index, serial, handle, layout);
    if (!setup) return;
    Guard lock;
    if (!live(index, serial)) return; // A lost link says nothing about the layout.
    // The link is up but the saved layout did not work; discover it next time.
    ESP_LOGW(kTag, "Saved remote layout setup failed: %d", setup);
    erase_layout(identity);
    ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
}

// A remote being paired is never a saved one, so a bond the host still keeps
// for it is stale: left by earlier firmware or by a removal that failed.
// Security would reuse that key, which the remote may have discarded.
int remove_stale_bond(uint16_t handle, bool &removed) {
    Guard lock;
    ble_gap_conn_desc desc{};
    if (ble_gap_conn_find(handle, &desc)) return BLE_HS_ENOTCONN;
    if (find_remote(desc.peer_id_addr)) return BLE_HS_EALREADY;
    ble_store_key_sec key{};
    key.peer_addr = desc.peer_id_addr;
    key.peer_addr.type &= 1;
    ble_store_value_sec value{};
    if (ble_store_read_peer_sec(&key, &value)) return 0;
    ESP_LOGI(kTag, "Removing an earlier bond of the remote being paired");
    removed = true;
    const int err = remove_peer(desc.peer_id_addr);
    if (err) ESP_LOGW(kTag, "Removing remote bond: %d", err);
    return err;
}

// Finishes a pairing connection attempt: security, discovery and saving the remote.
void finish_setup(int err, ble::SiriGeneration advertised) {
    int index;
    uint32_t serial = 0;
    uint16_t handle = kNoLink;
    {
        Guard lock;
        if (setup_cancelled.load() || pairing_stopped.load()) {
            state.connecting = false;
            return;
        }
        index = setup_link();
        if (!err && index < 0) {
            // The link dropped after the connect callback, before security.
            if (!state.last_error) state.last_error = BLE_HS_ENOTCONN;
            setup_link_failure = ble::pairing_link_failure(ble::PairingStage::Connected, state.last_error)
                ? state.last_error : 0;
            state.connecting = false;
            return;
        }
        if (index >= 0) {
            serial = links[index].serial;
            handle = links[index].handle;
        }
        state.connecting = !err;
    }
    auto stage = ble::PairingStage::Connecting;
    if (!err) {
        log_link_up(index, serial);
        stage = ble::PairingStage::Securing;
        bool stale = false;
        err = remove_stale_bond(handle, stale);
        if (!err) {
            begin_procedure(Procedure::Security, handle);
            err = ble_gap_security_initiate(handle);
            // The remote has already asked for security, so NimBLE is pairing
            // and will report the result. Only with a stale bond is it reusing
            // that key instead; the next attempt pairs without it.
            if (err == BLE_HS_EALREADY && !stale) err = 0;
            err = wait_procedure(err, 30000);
        }
        if (!err) stage = ble::PairingStage::Secured;
    }
    Profile profile = new_profile(index >= 0 ? index : 0);
    ble::GattLayout layout;
    if (!err && advertised == ble::SiriGeneration::Unsupported) err = BLE_HS_ENOTSUP;
    else if (!err) err = discover_remote(handle, advertised, profile, layout);
    ble_addr_t identity{};
    if (!err) {
        Guard lock;
        Link *link = live(index, serial);
        ble_gap_conn_desc desc{};
        err = link ? ble_gap_conn_find(handle, &desc) : BLE_HS_ENOTCONN;
        // The end of an earlier encryption with a stale key can pass for the
        // result of pairing. Only the stored key shows that the remote paired.
        if (!err && (!desc.sec_state.bonded || !desc.sec_state.encrypted || !has_key(desc.peer_id_addr)))
            err = BLE_HS_EAUTHEN;
        if (!err && (setup_cancelled.load() || pairing_stopped.load())) err = BLE_HS_EAPP;
        // A saved remote is never a candidate; never take over its bond.
        if (!err && find_remote(desc.peer_id_addr)) err = BLE_HS_EALREADY;
        if (!err && remotes.size() >= kMaxRemotes) err = BLE_HS_ENOMEM;
        if (!err) {
            identity = desc.peer_id_addr;
            Remote remote;
            remote.address = identity;
            copy_name(remote.name, profile.name);
            remote.link = index;
            remotes.push_back(remote);
            err = persist_remotes();
            if (err) remotes.pop_back();
        }
        if (!err) {
            link->setup = false;
            link->peer = identity;
            link->profile = std::move(profile);
            link->ready = true;
            to_public(state.peer, identity);
            copy_name(state.peer.name, link->profile.name);
            paired = true;
            ESP_LOGI(kTag, "%s ready: %u HID report characteristics, discovered layout", describe(index).c_str(),
                     static_cast<unsigned>(link->profile.input_reports.size()));
        }
    }
    if (!err) {
        layout.peer_type = identity.type & 1;
        memcpy(layout.peer.data(), identity.val, layout.peer.size());
        const esp_err_t stored = store_layout(identity, layout);
        if (stored != ESP_OK) ESP_LOGW(kTag, "Saving remote layout failed: %s", esp_err_to_name(stored));
    }
    if (err) {
        ESP_LOGW(kTag, "Remote connection/discovery failed: %d", err);
        ble_gap_conn_cancel();
        bool close = false;
        {
            Guard lock;
            state.last_error = pairing_stopped.load() ? 0 : err;
            close = live(index, serial) != nullptr;
            ble_gap_conn_desc desc{};
            if (close && !ble_gap_conn_find(handle, &desc)) setup_peer = desc.peer_id_addr;
            // A device that bonded but failed remote setup must not consume a
            // bond slot forever or leave an identity inaccessible to Unpair.
            if (Remote *remote = find_remote(setup_peer)) {
                // The device paired as a remote that is already paired, so its
                // key was not stored. It can be that remote after a reset.
                if (stage == ble::PairingStage::Secured && remote->link < 0) remote->key_missing = true;
            } else {
                const int cleanup = remove_peer(setup_peer);
                if (cleanup) {
                    attempt_cleanup_failed = true;
                    add_stale_bond(setup_peer);
                    ESP_LOGW(kTag, "Removing failed remote bond: %d", cleanup);
                }
            }
        }
        if (close) ble_gap_terminate(handle, BLE_ERR_REM_USER_CONN_TERM);
    }
    Guard lock;
    state.connecting = false;
    state.last_error = pairing_stopped.load() ? 0 : err;
    setup_link_failure = ble::pairing_link_failure(stage, err) ? state.last_error : 0;
}

int on_scan_event(ble_gap_event *event, void *) {
    Guard lock;
    if (event->type == BLE_GAP_EVENT_DISC_COMPLETE) {
        state.scanning = false;
        return 0;
    }
    if (event->type != BLE_GAP_EVENT_DISC) return 0;
    const auto &report = event->disc;
    // Paired remotes are never candidates. The controller reports a paired
    // remote's resolvable address as its identity.
    if (find_remote(report.addr)) return 0;
    ble_hs_adv_fields fields{};
    if (ble_hs_adv_parse_fields(&fields, report.data, report.length_data) != 0) return 0;
    bool hid = fields.appearance_is_present && (fields.appearance >> 6) == 15;
    for (size_t i = 0; i < fields.num_uuids16; ++i)
        hid |= ble_uuid_u16(&fields.uuids16[i].u) == 0x1812;
    const auto siri = ble::siri_classify_manufacturer(fields.mfg_data, fields.mfg_data_len);
    const bool supported = siri != ble::SiriGeneration::Unsupported &&
        (hid || siri == ble::SiriGeneration::Gen2 || siri == ble::SiriGeneration::Gen3);
    auto found = std::find_if(candidates.begin(), candidates.end(), [&](const Candidate &candidate) {
        return same_address(candidate.address, report.addr);
    });
    if (found == candidates.end()) {
        if (candidates.size() == kMaxPeers) {
            // Do not let unrelated advertisements hide keyboards later in scan.
            if (!supported) return 0;
            found = std::find_if(candidates.begin(), candidates.end(), [](const Candidate &c) { return !c.supported(); });
            if (found == candidates.end()) return 0;
            *found = Candidate{};
        } else {
            candidates.push_back(Candidate{});
            found = candidates.end() - 1;
        }
        found->address = report.addr;
    }
    found->hid |= hid;
    if (siri != ble::SiriGeneration::None) found->siri = siri;
    found->connectable |= report.event_type == BLE_HCI_ADV_RPT_EVTYPE_ADV_IND ||
                          report.event_type == BLE_HCI_ADV_RPT_EVTYPE_DIR_IND;
    found->rssi = report.rssi;
    return 0;
}

// Caller holds the remote mutex, with no GAP procedure running: resolver
// changes are illegal while scanning or initiating. A stale bond would make
// security reuse a key its remote discarded.
int retry_bond_cleanup() {
    bonds_unchecked = false;
    int err = find_stale_bonds();
    while (!err && !stale_bonds.empty()) {
        // An unpaired remote is listed until its link is down.
        const Remote *remote = find_remote(stale_bonds.back());
        if (!remote || remote->unpair == Unpair::Cleaned) err = remove_peer(stale_bonds.back());
        if (!err) stale_bonds.pop_back();
    }
    if (!err && remotes_unsaved) {
        err = persist_remotes();
        if (!err) remotes_unsaved = false;
    }
    if (err) ESP_LOGW(kTag, "Removing remote bond: %d", err);
    return err;
}

// Caller holds the remote mutex.
void cancel_background() {
    if (!background_pending) return;
    // Cancellation completes asynchronously. A remote that connects meanwhile
    // is still a paired remote and is kept unless it is being unpaired.
    end_background();
    const int err = ble_gap_conn_cancel();
    background_cancel_pending = err && ble_gap_conn_active();
    next_cancel_attempt = esp_timer_get_time() + 5000000;
    if (background_cancel_pending) ESP_LOGW(kTag, "Cancelling remote wait failed: %d", err);
}

void launch_scan(uint32_t seconds) {
    ble_gap_disc_cancel();
    uint8_t public_address[6];
    int err = ble_hs_id_copy_addr(BLE_ADDR_PUBLIC, public_address, nullptr);
    if (!err) {
        ble_gap_disc_params params{};
        params.itvl = 0x80;
        // Wi-Fi can interrupt listening; keep the full interval available to BLE.
        params.window = params.itvl;
        params.filter_duplicates = 0; // Preserve separate advertisement + scan-response data.
        err = ble_gap_disc(BLE_OWN_ADDR_PUBLIC, seconds * 1000, &params, on_scan_event, nullptr);
    }
    Guard lock;
    state.scanning = !err;
    if (!err) return;
    state.last_error = err;
    state.pairing = false;
}

// Caller holds the remote mutex. Waits for the controller's cancellation
// acknowledgement before scanning; a scan accepted while waiting could
// immediately fail with BUSY. The next Pair first retries failed bond removals.
void launch_pending_scan() {
    if (!pending_scan_seconds || !state.ready || radio_paused.load() || ble_gap_conn_active()) return;
    if (retry_cleanup) {
        retry_cleanup = false;
        const int err = retry_bond_cleanup();
        if (err) {
            pending_scan_seconds = 0;
            state.pairing = state.scanning = false;
            state.last_error = err;
            return;
        }
    }
    const uint32_t seconds = pending_scan_seconds;
    pending_scan_seconds = 0;
    launch_scan(seconds);
}

void open_peer(const ble_addr_t &address, int32_t connect_ms = ble::pairing_connect_ms) {
    ble::SiriGeneration advertised = ble::SiriGeneration::None;
    {
        Guard lock;
        setup_link_failure = 0;
        if (setup_cancelled.load() || radio_paused.load()) return;
        ble_gap_disc_cancel();
        pending_scan_seconds = 0;
        setup_peer = address;
        state.scanning = false;
        state.connecting = true;
        state.last_error = 0;
        state.peer = {};
        to_public(state.peer, address);
        setup_started_us = esp_timer_get_time();
        for (const auto &candidate : candidates)
            if (same_address(address, candidate.address))
                advertised = candidate.siri;
    }
    // Use the stable public identity for HID; Matter's commissioning address
    // changes on boot and would make a paired remote see a different central.
    uint8_t public_address[6];
    int err = ble_hs_id_copy_addr(BLE_ADDR_PUBLIC, public_address, nullptr);
    if (!err) {
        void *token = begin_procedure(Procedure::Connect);
        err = wait_procedure(ble_gap_connect(BLE_OWN_ADDR_PUBLIC, &address, connect_ms, nullptr,
                                            on_gap_event, token), static_cast<uint32_t>(connect_ms) + 2000);
    }
    finish_setup(err, advertised);
}

// Caller holds the remote mutex. Listening for paired remotes yields the GAP
// procedure to pairing, Unpair's bond removal, and other setup workflows.
bool background_allowed() {
    return state.ready && !radio_paused.load() && !setup_active() && !unpair_waiting() && !bonds_unchecked;
}
bool sleeping(const Remote &remote) { return remote.unpair == Unpair::None && remote.link < 0; }

// Caller holds the remote mutex. When background work next becomes due.
int64_t next_due() {
    if (!background_allowed()) return INT64_MAX;
    const int64_t now = esp_timer_get_time();
    int64_t due = INT64_MAX;
    bool any = false;
    for (const auto &remote : remotes) if (sleeping(remote)) {
        any = true;
        if (remote.retry_at > now) due = std::min(due, remote.retry_at);
    }
    if (any && !background_pending && background_retry_at > now) due = std::min(due, background_retry_at);
    return due;
}

// Lists every sleeping paired remote that is not backing off in the
// controller's filter accept list, and connects to the first that advertises.
// The list cannot change while initiating, so a changed set restarts it.
void update_background() {
    Guard lock;
    const int64_t now = esp_timer_get_time();
    std::vector<ble_addr_t> wanted;
    if (background_allowed()) for (auto &remote : remotes) {
        if (!sleeping(remote) || now < remote.retry_at) continue;
        if (has_key(remote.address)) {
            wanted.push_back(remote.address);
            continue;
        }
        // NimBLE pairs with a device it has no key for as soon as that device
        // asks for security, even before it reports the link. A remote whose
        // key is gone is not listened for; only Unpair and Pair bring it back.
        if (!remote.key_missing)
            ESP_LOGW(kTag, "%s has no stored pairing key", describe(-1, remote.address, remote.name).c_str());
        remote.key_missing = true;
    }
    const QuietHost quiet(std::any_of(remotes.begin(), remotes.end(), [](const Remote &remote) { return remote.key_missing; }));
    if (background_pending) {
        const bool same = wanted.size() == background_set.size() &&
            std::equal(wanted.begin(), wanted.end(), background_set.begin(), same_address);
        if (!same) cancel_background();
        return;
    }
    if (background_cancel_pending || ble_gap_conn_active() || wanted.empty() || now < background_retry_at) return;
    for (auto &address : wanted) address.type &= 1; // Identity addresses: the controller resolves private ones.
    background_set = wanted;
    background_started_us = now;
    uint8_t public_address[6];
    int err = ble_hs_id_copy_addr(BLE_ADDR_PUBLIC, public_address, nullptr);
    if (!err) err = ble_gap_wl_set(wanted.data(), static_cast<uint8_t>(wanted.size()));
    if (!err) {
        // Wi-Fi coexistence can interrupt listening, so use a full scan window.
        // An absent or sleeping remote never expires this procedure.
        ble_gap_conn_params params{};
        params.scan_itvl = 0x80;
        params.scan_window = params.scan_itvl;
        params.itvl_min = BLE_GAP_INITIAL_CONN_ITVL_MIN;
        params.itvl_max = BLE_GAP_INITIAL_CONN_ITVL_MAX;
        params.latency = BLE_GAP_INITIAL_CONN_LATENCY;
        params.supervision_timeout = BLE_GAP_INITIAL_SUPERVISION_TIMEOUT;
        params.min_ce_len = BLE_GAP_INITIAL_CONN_MIN_CE_LEN;
        params.max_ce_len = BLE_GAP_INITIAL_CONN_MAX_CE_LEN;
        background_token += 2;
        background_pending = true;
        err = ble_gap_connect(BLE_OWN_ADDR_PUBLIC, nullptr, BLE_HS_FOREVER, &params, on_gap_event,
                              reinterpret_cast<void *>(background_token));
        if (err) background_pending = false;
    }
    if (err) {
        background_failed(err);
        return;
    }
    for (const auto &address : background_set) if (Remote *remote = find_remote(address)) {
        remote->waiting = true;
        remote->last_error = remote->link_failure = 0;
    }
}

// Unpair closed the remote's link when it was accepted. Its held input is
// cancelled here unless its disconnect already did that.
void forget_remotes() {
    Guard lock;
    for (auto &remote : remotes) {
        if (remote.unpair != Unpair::Requested) continue;
        remote.unpair = Unpair::Started;
        remote.waiting = false;
        if (remote.link < 0) continue;
        Link &link = links[remote.link];
        link.profile.keyboard.clear();
        if (!link.disconnect_reported) {
            link.disconnect_reported = true;
            if (disconnect_callback) disconnect_callback(uint8_t(remote.link), disconnect_context);
        }
    }
}

// Removes unpaired remotes' bonds once no GAP procedure is running: resolver
// changes are illegal while initiating or scanning, even though the UI has
// already accepted Unpair. Forgetting a cleaned remote whose link is down needs
// no controller procedure. It must not wait for one: a sleeping remote's
// background connection restarts once the bond is gone and can run indefinitely.
void clean_up_remotes() {
    Guard lock;
    const bool gap_idle = !ble_gap_conn_active() && !ble_gap_disc_active();
    for (auto &remote : remotes) {
        if (!gap_idle || remote.unpair != Unpair::Started) continue;
        int bond = remove_peer(remote.address);
        if (bond) add_stale_bond(remote.address);
        if (bond == kRevocationRefused) {
            revocation_refused = true;
            bond = 0;
        }
        if (bond) ESP_LOGW(kTag, "Removing remote bond: %d", bond);
        const esp_err_t layout = erase_layout(remote.address);
        if (layout != ESP_OK) ESP_LOGW(kTag, "Removing remote layout failed: %s", esp_err_to_name(layout));
        remote.unpair = Unpair::Cleaned;
        const esp_err_t saved = persist_remotes();
        if (saved != ESP_OK) remotes_unsaved = true;
        // A failure is reported unless it would replace a search's result.
        if ((bond || saved != ESP_OK) && !setup_active()) state.last_error = bond ? bond : saved;
    }
    // Later remotes move up once an unpaired remote's link is down.
    remotes.erase(std::remove_if(remotes.begin(), remotes.end(), [](const Remote &remote) {
        return remote.unpair == Unpair::Cleaned && remote.link < 0;
    }), remotes.end());
    if ((bonds_unchecked || revocation_refused) && gap_idle && !ble_gap_adv_active())
        revocation_refused = retry_bond_cleanup() == kRevocationRefused;
}

void worker(void *) {
    for (;;) {
        // Wake when a backed-off remote is due, and at least every 500 ms.
        TickType_t wait = pdMS_TO_TICKS(500);
        {
            Guard lock;
            const int64_t due = next_due();
            // A due time that passed while it was computed waits one tick.
            const int64_t until = std::max<int64_t>(due - esp_timer_get_time(), 0);
            if (until < 500000)
                wait = std::max<TickType_t>(1, pdMS_TO_TICKS((until + 999) / 1000));
        }
        uint8_t item;
        xQueueReceive(wakes, &item, wait);
        {
            Guard lock;
            state.ready = ble_hs_synced();
            // A host reset ends the controller procedure. Let Matter resync
            // its shared host, then start listening again.
            if (background_pending && !background_allowed()) cancel_background();
            if (background_cancel_pending) {
                if (!ble_gap_conn_active()) background_cancel_pending = false;
                else if (state.ready && esp_timer_get_time() >= next_cancel_attempt) {
                    const int err = ble_gap_conn_cancel();
                    background_cancel_pending = err && ble_gap_conn_active();
                    next_cancel_attempt = esp_timer_get_time() + 5000000;
                    if (background_cancel_pending) ESP_LOGW(kTag, "Cancelling remote wait failed: %d", err);
                }
            }
            if (state.pairing && !pairing_deadline)
                pairing_deadline = esp_timer_get_time() + pending_scan_seconds * 1000000LL;
            launch_pending_scan();
        }
        forget_remotes();
        clean_up_remotes();
        // Run connection/security/discovery on this worker, never on the host's
        // scan callback. Selection is first eligible advertisement, not RSSI rank.
        ble_addr_t automatic_peer{};
        bool pair_now = false;
        int32_t connect_ms = 0;
        {
            Guard lock;
            // A Pair that arrived during this turn begins with the next one.
            if (state.pairing && pairing_deadline && !state.connecting) {
                const int64_t remaining = pairing_deadline - esp_timer_get_time();
                // A paired remote or a bond left behind ends the search; the
                // next Pair removes the bond.
                if (paired || attempt_cleanup_failed || remaining <= 0) {
                    state.pairing = false;
                    pending_scan_seconds = 0;
                    if (state.scanning) ble_gap_disc_cancel();
                    state.scanning = false;
                    if (!paired && !state.last_error) state.last_error = BLE_HS_ETIMEOUT;
                } else if (setup_link() < 0) {
                    auto found = std::find_if(candidates.begin(), candidates.end(), [](const Candidate &c) {
                        return ble::pairing_candidate(c.supported(), c.connectable, c.attempted,
                            c.rssi, CONFIG_AMITY_REMOTE_PAIRING_MIN_RSSI);
                    });
                    if (found != candidates.end()) {
                        found->attempted = true;
                        // A retry too close to the end of the search is not started.
                        connect_ms = ble::pairing_attempt_ms(found->link_retries, remaining / 1000);
                    }
                    if (connect_ms) {
                        automatic_peer = found->address;
                        pair_now = true;
                        if (found->link_retries)
                            ESP_LOGI(kTag, "Retrying the remote after its link failed before security, attempt %u",
                                     found->link_retries + 1);
                    } else if (!state.scanning) {
                        state.scanning = true;
                        pending_scan_seconds = static_cast<uint32_t>((remaining + 999999) / 1000000);
                        launch_pending_scan();
                    }
                }
            }
        }
        if (pair_now) {
            open_peer(automatic_peer, connect_ms);
            Guard lock;
            if (paired) state.pairing = false;
            // A link that failed before it carried security says nothing about
            // whether the remote accepts a bond: try it again on the next turn.
            auto tried = std::find_if(candidates.begin(), candidates.end(), [&](const Candidate &c) {
                return same_address(c.address, automatic_peer);
            });
            if (!paired && tried != candidates.end() &&
                ble::retry_pairing_link(setup_link_failure != 0, tried->link_retries, attempt_cleanup_failed)) {
                ++tried->link_retries;
                tried->attempted = false;
            }
        }
        update_background();
        for (size_t i = 0; i < kMaxRemotes; ++i) set_up_remote(int(i));
        bool setup_done = false;
        { Guard lock; setup_done = !setup_active(); }
        if (setup_done && radio_owned.exchange(false) && radio_done) radio_done(radio_context);
        // Keep a recent signal strength for the link-down log and status.
        for (size_t i = 0; i < kMaxRemotes; ++i) {
            uint32_t serial = 0;
            {
                Guard lock;
                Link &link = links[i];
                const int64_t now = esp_timer_get_time();
                if (link.serial && now >= link.next_rssi_sample) {
                    serial = link.serial;
                    link.next_rssi_sample = now + 1000000;
                }
            }
            if (serial) sample_rssi(int(i), serial);
        }
        // Read-only characteristics (or failed subscriptions) still get refreshed.
        // A remote's controller that receives nothing encrypted for 30 s asks for
        // it, and that delays the remote's reports. So every remote is read, if
        // only for the traffic: an unpolled value is older than its last report.
        for (size_t i = 0; i < kMaxRemotes; ++i) {
            uint32_t serial = 0;
            uint16_t handle = kNoLink;
            std::vector<BatteryCharacteristic> reads;
            {
                Guard lock;
                Link &link = links[i];
                if (link.serial && link.ready && !link.forgetting && esp_timer_get_time() >= link.next_read) {
                    const Profile &profile = link.profile;
                    for (const auto &entry : profile.batteries) if (entry.poll) reads.push_back(entry);
                    if (reads.empty() && !profile.batteries.empty()) reads.push_back(profile.batteries.front());
                    if (reads.empty() && !profile.input_reports.empty())
                        reads.push_back({profile.input_reports.front().handle, 0, false});
                    link.next_read = esp_timer_get_time() + 25000000;
                    serial = link.serial;
                    handle = link.handle;
                }
            }
            const QuietHost quiet(!reads.empty());
            for (const auto &entry : reads) if (!read_attribute(handle, entry.handle) && entry.poll) {
                Guard lock;
                Link *link = live(int(i), serial);
                if (link && link->ready && !link->forgetting)
                    update_battery(link->profile, entry.uuid, read_value.data(), read_value.size());
            }
        }
    }
}
} // namespace

extern "C" esp_err_t ble_remote_start(ble_remote_key_callback_t callback, void *context) {
    if (mutex) return ESP_ERR_INVALID_STATE;
    // Wait for Matter's asynchronous host sync before calling. Requiring it here prevents accidental
    // reinitialization of its controller or overwriting its host configuration.
    if (!ble_hs_synced()) return ESP_ERR_INVALID_STATE;
    mutex = xSemaphoreCreateRecursiveMutex();
    wakes = xQueueCreate(1, sizeof(uint8_t));
    procedure_done = xSemaphoreCreateBinary();
    if (!mutex || !wakes || !procedure_done) return ESP_ERR_NO_MEM;
    key_callback = callback;
    key_context = context;
    for (size_t i = 0; i < kMaxRemotes; ++i) reset_link(int(i));
    state.ready = true;
    load_remotes();
    // Atomic has no pairing display or text input. Standard Just Works bonding
    // matches its firmware. Avoid IDF HID's keyboard-only default and its fixed
    // input passkey fallback.
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.store_status_cb = on_store_status;
    store_write = ble_hs_cfg.store_write_cb;
    ble_hs_cfg.store_write_cb = write_store;
    host_synced = ble_hs_cfg.sync_cb;
    ble_hs_cfg.sync_cb = on_host_sync;
    return xTaskCreate(worker, "ble_remote", 6144, nullptr, 4, nullptr) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

extern "C" esp_err_t ble_remote_start_pairing(uint32_t seconds) {
    if (!wakes) return ESP_ERR_INVALID_STATE;
    if (!seconds || seconds > 60) return ESP_ERR_INVALID_ARG;
    RadioAdmission admission(seconds);if(!admission.accepted)return ESP_ERR_INVALID_STATE;
    Guard lock;
    if (!remotes_read) load_remotes();
    if (!remotes_read || !state.ready || radio_paused.load() || remotes.size() >= kMaxRemotes || setup_active() || setup_link() >= 0 ||
        std::any_of(remotes.begin(), remotes.end(), [](const Remote &remote) { return remote.unpair != Unpair::None; }))
        return ESP_ERR_INVALID_STATE;
    candidates.clear();
    paired = attempt_cleanup_failed = false;
    state.pairing = state.scanning = true;
    pending_scan_seconds = seconds;
    pairing_deadline = 0;
    retry_cleanup = true;
    state.last_error = 0;
    setup_cancelled.store(false);
    pairing_stopped.store(false);
    wake();
    admission.commit();
    return ESP_OK;
}

extern "C" void ble_remote_set_disconnect_callback(ble_remote_disconnect_callback_t callback, void *context) {
    if (mutex) {
        Guard lock;
        disconnect_callback = callback;
        disconnect_context = context;
    } else {
        disconnect_callback = callback;
        disconnect_context = context;
    }
}

extern "C" void ble_remote_set_siri_callback(ble_remote_siri_callback_t callback, void *context) {
    if (mutex) {
        Guard lock;
        siri_callback = callback;
        siri_context = context;
    } else {
        siri_callback = callback;
        siri_context = context;
    }
}

extern "C" esp_err_t ble_remote_unpair(const uint8_t address[6]) {
    if (!wakes) return ESP_ERR_INVALID_STATE;
    if (!address) return ESP_ERR_INVALID_ARG;
    Guard lock;
    ble_addr_t identity{};
    for (size_t i = 0; i < 6; ++i) identity.val[i] = address[5 - i];
    // A remote whose bond and saved entry are gone is no longer paired, even
    // while its link is still closing.
    auto remote = std::find_if(remotes.begin(), remotes.end(), [&](const Remote &candidate) {
        return candidate.unpair != Unpair::Cleaned && !memcmp(candidate.address.val, identity.val, sizeof(identity.val));
    });
    if (remote == remotes.end()) return ESP_ERR_NOT_FOUND;
    if (remote->unpair != Unpair::None) return ESP_ERR_INVALID_STATE;
    remote->unpair = Unpair::Requested;
    if (!setup_active()) state.last_error = 0;
    if (remote->link >= 0) {
        // Its input stops now; the worker removes the bond.
        links[remote->link].forgetting = true;
        ble_gap_terminate(links[remote->link].handle, BLE_ERR_REM_USER_CONN_TERM);
    }
    wake();
    return ESP_OK;
}

extern "C" void ble_remote_get_status(ble_remote_status_t *out) {
    if (!out) return;
    *out = {};
    if (!mutex) return;
    Guard lock;
    out->ready = state.ready;
    out->scanning = state.scanning;
    out->pairing = state.pairing;
    out->connecting = state.connecting;
    out->last_error = state.last_error;
    out->peer = state.peer;
    // Derive the hint from current scan RSSI so moving a remote closer clears
    // it. Show it even before the remote allows connections; rejected peers
    // do not cause a proximity prompt.
    out->too_far = state.pairing && state.scanning && !state.connecting &&
        std::any_of(candidates.begin(), candidates.end(), [](const Candidate &c) {
            return c.supported() && !c.attempted &&
                   c.rssi < CONFIG_AMITY_REMOTE_PAIRING_MIN_RSSI;
        }) &&
        !std::any_of(candidates.begin(), candidates.end(), [](const Candidate &c) {
            return ble::pairing_candidate(c.supported(), c.connectable, c.attempted,
                c.rssi, CONFIG_AMITY_REMOTE_PAIRING_MIN_RSSI);
        });
    // Any later error, or none, replaces the link failure.
    out->link_failed = state.last_error && state.last_error == setup_link_failure;
    out->count = std::min(remotes.size(), kMaxRemotes);
    for (size_t i = 0; i < out->count; ++i) {
        const Remote &remote = remotes[i];
        ble_remote_paired_t &paired_remote = out->remotes[i];
        to_public(paired_remote.peer, remote.address);
        copy_name(paired_remote.peer.name, remote.name);
        const Link *link = remote.link >= 0 ? &links[remote.link] : nullptr;
        paired_remote.connected = link && link->ready;
        paired_remote.connecting = link && !link->ready;
        paired_remote.waiting = remote.waiting;
        paired_remote.unpairing = remote.unpair != Unpair::None;
        const auto battery = ble::reported_battery(paired_remote.connected, remote.battery_percent,
            link ? ble::BatteryStatus{link->profile.battery_percent, link->profile.charging} : ble::BatteryStatus{});
        paired_remote.battery_percent = battery.percent;
        paired_remote.charging = battery.charging;
        paired_remote.rssi = paired_remote.connected && link->have_rssi ? link->last_rssi : 127;
        // A lost key outlives the next attempt: the user must act on it.
        paired_remote.last_error = remote.key_missing ? BLE_REMOTE_KEY_MISSING : remote.last_error;
        paired_remote.link_failed = paired_remote.last_error && paired_remote.last_error == remote.link_failure;
    }
}

extern "C" void ble_remote_set_radio_hooks(ble_remote_radio_admit_t admit,ble_remote_radio_done_t done,void *context) {
    radio_admit=admit;radio_done=done;radio_context=context;
}
extern "C" esp_err_t ble_remote_pause_background(bool paused) {
    if(!mutex){radio_paused.store(paused);return ESP_OK;}
    Guard lock;
    if(paused&&(state.scanning||state.pairing||state.connecting))return ESP_ERR_INVALID_STATE;
    radio_paused.store(paused);
    if(!paused){setup_cancelled.store(false);return ESP_OK;}
    cancel_background();
    return ble_gap_conn_active()?ESP_ERR_TIMEOUT:ESP_OK;
}
// Caller holds the remote mutex. Abandons an uncommitted setup attempt, keeps
// paired remotes, and returns whether the radio must be released after unlocking.
static bool abandon_setup_locked(bool &waiting) {
    setup_cancelled.store(true);
    state.pairing=false;state.scanning=false;pending_scan_seconds=0;
    ble_gap_disc_cancel();cancel_background();
    const int index=setup_link();
    const bool connecting=procedure_pending&&procedure_kind==Procedure::Connect;
    if(connecting||(procedure_pending&&index>=0&&procedure_handle==links[index].handle))finish_procedure(BLE_HS_EAPP);
    if(connecting&&ble_gap_conn_active())ble_gap_conn_cancel();
    if(index>=0)ble_gap_terminate(links[index].handle,BLE_ERR_REM_USER_CONN_TERM);
    waiting=ble_gap_conn_active()||index>=0;
    if(!waiting)state.connecting=false;
    return radio_owned.exchange(false);
}
extern "C" esp_err_t ble_remote_cancel_setup(void) {
    if(!mutex)return ESP_OK;
    bool owned=false,waiting=false;
    {
        Guard lock;
        radio_paused.store(true);
        owned=abandon_setup_locked(waiting);
    }
    if(owned&&radio_done)radio_done(radio_context);
    return waiting?ESP_ERR_TIMEOUT:ESP_OK;
}
extern "C" esp_err_t ble_remote_stop_pairing(void) {
    if(!mutex)return ESP_ERR_INVALID_STATE;
    bool owned=false,waiting=false;
    {
        Guard lock;
        if(!(state.pairing||state.scanning||state.connecting))return ESP_OK;
        pairing_stopped.store(true);state.last_error=0;
        owned=abandon_setup_locked(waiting);
    }
    if(owned&&radio_done)radio_done(radio_context);
    return waiting?ESP_ERR_TIMEOUT:ESP_OK;
}
