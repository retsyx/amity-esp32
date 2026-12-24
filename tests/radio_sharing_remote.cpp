/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

// components/ble_remote/ble_remote.cpp, built whole for radio_sharing_test.
// See radio_sharing_remote.hpp. Its NimBLE calls either have the shared host's
// types, are answered here, or are renamed to the bridges below because the
// two hosts' types differ.
#include "core_fakes.hpp"
#include "scenario_main.hpp"
#include "freertos/queue.h"

#define ble_gap_connect remote_gap_connect
#define ble_gap_conn_find remote_gap_conn_find
#define ble_gap_disc remote_gap_disc
#define ble_gap_terminate remote_gap_terminate
#define ble_gattc_exchange_mtu remote_gattc_exchange_mtu
#define ble_gattc_write_flat remote_gattc_write_flat
#define ble_hs_adv_parse_fields remote_hs_adv_parse_fields
#define os_mbuf_copydata remote_mbuf_copydata
#define xQueueReceive remote_queue_receive
static BaseType_t remote_queue_receive(QueueHandle_t queue, void *item, TickType_t ticks);
#include "../components/ble_remote/ble_remote.cpp"
#undef xQueueReceive

#include "radio_sharing_remote.hpp"
#include <map>

namespace {

[[noreturn]] void unexpected(const char *name) { amity_test::fail(__FILE__, __LINE__, name); }

std::map<std::string, std::vector<uint8_t>> nvs;
std::vector<ble_addr_t> bonded;    // NimBLE's stored keys.
std::vector<ble_addr_t> resolving; // The controller's own list of them.
ble_addr_t unpaired{};
// Only an unpaired remote loses its key.
bool forget(std::vector<ble_addr_t> &keys, const ble_addr_t &peer) {
    const auto key = std::find_if(keys.begin(), keys.end(), [&](const ble_addr_t &address) { return same_address(address, peer); });
    if (key == keys.end()) return false;
    CHECK(same_address(peer, unpaired));
    keys.erase(key);
    return true;
}
// The remote task's current turn: whether it has received, and its next wait.
bool received = false;
TickType_t next_wait = 0;

struct Attempt {
    ble_gap_event_fn *callback = nullptr;
    void *token = nullptr;
    ble_addr_t peer{};
} attempt, search;

void connected(int status, uint16_t handle, void *) {
    ble_gap_event event{};
    event.type = BLE_GAP_EVENT_CONNECT;
    event.connect.status = status;
    event.connect.conn_handle = handle;
    attempt.callback(&event, attempt.token);
}
void disconnected(int reason, uint16_t handle, void *) {
    ble_gap_event event{};
    event.type = BLE_GAP_EVENT_DISCONNECT;
    event.disconnect.reason = reason;
    event.disconnect.conn.conn_handle = handle;
    event.disconnect.conn.peer_id_addr = attempt.peer;
    attempt.callback(&event, attempt.token);
}

}  // namespace

// Each turn receives what is queued, without waiting, and leaves the task's
// loop at its next receive.
static BaseType_t remote_queue_receive(QueueHandle_t queue, void *item, TickType_t ticks) {
    if (received) {
        next_wait = ticks;
        throw amity_fake::LeaveTask{};
    }
    received = true;
    return xQueueReceive(queue, item, 0);
}

namespace radio_sharing {

void start_remote(std::size_t saved) {
    std::vector<ble::SavedRemote> list;
    for (std::size_t i = 0; i < saved; ++i) {
        ble::SavedRemote remote;
        remote.type = BLE_ADDR_PUBLIC;
        remote.address = {uint8_t(i + 1), 2, 3, 4, 5, 6};
        remote.name = "Remote";
        list.push_back(remote);
        ble_addr_t address{};
        std::copy(remote.address.begin(), remote.address.end(), address.val);
        bonded.push_back(address);
    }
    resolving = bonded;
    nvs["remotes"] = ble::encode_saved_remotes(list);
    CHECK(ble_remote_start(nullptr, nullptr) == ESP_OK);
    CHECK(remotes_paired() == saved);
}
bool remote_woken() { return uxQueueMessagesWaiting(commands) != 0; }
int64_t remote_turn() {
    received = false;
    try {
        worker(nullptr);
    } catch (const amity_fake::LeaveTask &) {
    }
    return int64_t(pdTICKS_TO_MS(next_wait));
}
bool remote_listening() { return background_pending && ble_gap_conn_active(); }
std::size_t remotes_paired() {
    ble_remote_status_t status{};
    ble_remote_get_status(&status);
    return status.count;
}
void unpair_remote() {
    ble_remote_status_t status{};
    ble_remote_get_status(&status);
    CHECK(status.count && !status.last_error);
    for (std::size_t i = 0; i < 6; ++i) unpaired.val[i] = status.remotes[0].peer.address[5 - i];
    CHECK(ble_remote_unpair(status.remotes[0].peer.address) == ESP_OK);
}
bool controller_has_unpaired_key() {
    ble_remote_status_t status{};
    ble_remote_get_status(&status);
    // It is gone from everything that a restart reads, and nothing failed.
    std::vector<ble::SavedRemote> saved;
    const auto &data = nvs["remotes"];
    CHECK(!status.last_error && ble::decode_saved_remotes(data.data(), data.size(), kMaxRemotes, saved));
    for (const auto &remote : saved) CHECK(memcmp(remote.address.data(), unpaired.val, 6));
    for (const auto &address : bonded) CHECK(!same_address(address, unpaired));
    return std::any_of(resolving.begin(), resolving.end(), [](const ble_addr_t &key) { return same_address(key, unpaired); });
}
void remote_advertises() {
    static constexpr uint8_t hid[] = {1};
    CHECK(search.callback);
    ble_gap_event event{};
    event.type = BLE_GAP_EVENT_DISC;
    event.disc.addr = {BLE_ADDR_PUBLIC, {9, 9, 9, 9, 9, 9}};
    event.disc.event_type = BLE_HCI_ADV_RPT_EVTYPE_ADV_IND;
    event.disc.rssi = -40;
    event.disc.data = hid;
    event.disc.length_data = sizeof(hid);
    search.callback(&event, search.token);
}

}  // namespace radio_sharing

esp_err_t nvs_open(const char *, nvs_open_mode_t, nvs_handle_t *handle) {
    *handle = 1;
    return ESP_OK;
}
void nvs_close(nvs_handle_t) {}
esp_err_t nvs_get_blob(nvs_handle_t, const char *key, void *data, size_t *size) {
    const auto found = nvs.find(key);
    if (found == nvs.end()) return ESP_ERR_NVS_NOT_FOUND;
    if (data) std::copy(found->second.begin(), found->second.end(), static_cast<uint8_t *>(data));
    *size = found->second.size();
    return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t, const char *key, const void *data, size_t size) {
    if (std::string(key) != "remotes" || any_peer(unpaired)) unexpected("a remote was saved");
    const auto bytes = static_cast<const uint8_t *>(data);
    nvs[key].assign(bytes, bytes + size);
    return ESP_OK;
}
esp_err_t nvs_erase_key(nvs_handle_t, const char *key) { return nvs.erase(key) ? ESP_OK : ESP_ERR_NVS_NOT_FOUND; }
esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }

extern "C" {

struct ble_hs_cfg ble_hs_cfg {};
int ble_hs_synced() { return 1; }
int ble_hs_id_copy_addr(uint8_t, uint8_t *address, int *) {
    std::fill_n(address, 6, uint8_t(0x17));
    return 0;
}
uint16_t ble_uuid_u16(const ble_uuid_t *) { unexpected("ble_uuid_u16"); }
int ble_att_set_preferred_mtu(uint16_t) { return 0; }

int remote_gap_connect(uint8_t, const ble_addr_t *peer, int32_t duration, const ble_gap_conn_params *,
                       ble_gap_event_fn *callback, void *token) {
    const Attempt previous = attempt;
    attempt = {callback, token, peer ? *peer : ble_addr_t{}};
    const int rc = radio_sharing::connect(!peer, duration, {connected, disconnected, nullptr});
    if (rc) attempt = previous;
    return rc;
}
// The controller refuses accept list changes while initiating from the list.
int ble_gap_wl_set(const ble_addr_t *, uint8_t count) {
    CHECK(!ble_gap_conn_active() && count);
    return 0;
}
int remote_gap_conn_find(uint16_t handle, ble_gap_conn_desc *descriptor) {
    if (!radio_sharing::linked(handle)) return BLE_HS_ENOTCONN;
    *descriptor = {};
    descriptor->conn_handle = handle;
    descriptor->peer_id_addr = attempt.peer;
    return 0;
}
int ble_gap_conn_rssi(uint16_t, int8_t *) { return BLE_HS_ENOTCONN; }
int remote_gap_terminate(uint16_t handle, uint8_t) { return radio_sharing::terminate(handle); }
int remote_gap_disc(uint8_t, int32_t duration, const ble_gap_disc_params *, ble_gap_event_fn *callback, void *token) {
    search = {callback, token, {}};
    return radio_sharing::scan(duration);
}
int remote_hs_adv_parse_fields(ble_hs_adv_fields *fields, const uint8_t *, uint8_t) {
    *fields = {};
    fields->appearance_is_present = 1;
    fields->appearance = 15 << 6;  // HID category
    return 0;
}
int remote_mbuf_copydata(const os_mbuf *, int, int, void *) { unexpected("os_mbuf_copydata"); }

// Security never completes, so a setup link stays open until it is cancelled.
int ble_gap_security_initiate(uint16_t) { return 0; }
// The controller refuses to change its list while it advertises.
int ble_hs_pvcy_remove_entry(uint8_t type, const uint8_t *value) {
    CHECK(!ble_gap_conn_active() && !ble_gap_disc_active());
    if (ble_gap_adv_active()) return BLE_HS_HCI_ERR(BLE_ERR_CMD_DISALLOWED);
    ble_addr_t peer{type, {}};
    std::copy(value, value + 6, peer.val);
    return forget(resolving, peer) ? 0 : BLE_HS_HCI_ERR(BLE_ERR_UNK_CONN_ID);
}
int ble_store_util_delete_peer(const ble_addr_t *peer) { return forget(bonded, *peer) ? 0 : BLE_HS_ENOENT; }
int ble_store_read_peer_sec(const ble_store_key_sec *key, ble_store_value_sec *value) {
    for (const auto &address : bonded) {
        if (!same_address(address, key->peer_addr)) continue;
        *value = {};
        value->peer_addr = key->peer_addr;
        value->ltk_present = 1;
        return 0;
    }
    return BLE_HS_ENOENT;
}
int ble_store_iterate(int, ble_store_iterator_fn *, void *) { return 0; }

int ble_gattc_disc_all_svcs(uint16_t, ble_gatt_disc_svc_fn *, void *) { unexpected("ble_gattc_disc_all_svcs"); }
int ble_gattc_disc_all_chrs(uint16_t, uint16_t, uint16_t, ble_gatt_chr_fn *, void *) {
    unexpected("ble_gattc_disc_all_chrs");
}
int ble_gattc_disc_all_dscs(uint16_t, uint16_t, uint16_t, ble_gatt_dsc_fn *, void *) {
    unexpected("ble_gattc_disc_all_dscs");
}
int ble_gattc_read_long(uint16_t, uint16_t, uint16_t, ble_gatt_attr_fn *, void *) { unexpected("ble_gattc_read_long"); }
int remote_gattc_write_flat(uint16_t, uint16_t, const void *, uint16_t, ble_gatt_attr_fn *, void *) {
    unexpected("ble_gattc_write_flat");
}
int ble_gattc_write_no_rsp_flat(uint16_t, uint16_t, const void *, uint16_t) {
    unexpected("ble_gattc_write_no_rsp_flat");
}
int remote_gattc_exchange_mtu(uint16_t, ble_gatt_mtu_fn *, void *) { unexpected("ble_gattc_exchange_mtu"); }

}  // extern "C"
