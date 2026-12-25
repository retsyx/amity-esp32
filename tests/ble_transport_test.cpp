/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

// Execute the real worker and GAP callbacks with a deterministic BLE controller.
// Including the implementation exposes its private worker without a test API.
#include "../components/ble_remote/ble_remote.cpp"

#include <array>
#include <cassert>
#include <cstdarg>
#include <deque>
#include <initializer_list>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <utility>

struct TestSemaphore { bool recursive, available; };
struct TestQueue { unsigned capacity, item_size; std::deque<std::vector<uint8_t>> items; };

namespace fake {
struct Stopped {};
struct Connect {
    int32_t duration;
    bool custom_params;
    ble_gap_conn_params params;
    ble_gap_event_fn *callback;
    void *token;
    int64_t at;
    // A connection to any listed remote through the filter accept list, or to `target`.
    bool accept_list;
    std::vector<ble_addr_t> listed;
    ble_addr_t target;
};
// The test remotes. The first has a public identity, the second a random one.
struct Device {
    ble_addr_t address;
    bool host_bond, controller_irk;
    // The remote, or a device that took its address, does not have the host's key.
    bool forgot_bond;
};
Device devices[2] = {{{BLE_ADDR_PUBLIC, {1, 2, 3, 4, 5, 6}}, false, false, false},
                     {{1, {0x21, 0x22, 0x23, 0x24, 0x25, 0xe6}}, false, false, false}};
ble_addr_t &peer = devices[0].address;
bool &host_bond = devices[0].host_bond;
bool &controller_irk = devices[0].controller_irk;
// A stored key of no saved remote, such as one that an earlier firmware let
// another device store.
struct Leftover {
    ble_addr_t address;
    bool ours; // Amity's half of the key is there as well as the device's.
};
std::vector<Leftover> leftovers;
int64_t now;
// The clock moves this far once the next reading has been taken, as if the
// worker were preempted there.
int64_t clock_jump;
unsigned steps, blocking_waits, cancellations, scans, security_calls, discovery_calls,
    persisted, removed_bonds, accept_list_sets;
// Keys NimBLE stored. A new one replaces the peer's stored key.
unsigned stored_keys;
// NimBLE's own log level, and the calls that logged at it.
esp_log_level_t host_log_level = ESP_LOG_INFO;
unsigned host_log_calls;
// NimBLE writes to its key store under its host lock, which the component
// takes under its own. These are the records the store took.
bool host_locked;
std::vector<std::pair<int, ble_addr_t>> writes;
// The identity that the next pairing device sends, instead of its own.
const ble_addr_t *claimed;
bool synced = true, connecting, scanning, immediate_connect,
    disconnect_after_connect, disconnect_during_discovery, stop_during_connect, stop_during_security, stop_before_keys;
// The pairing ends this way once NimBLE has reported it complete, and before
// NimBLE has stored its keys: store_keys() then follows whenever the test says.
enum class Interrupt { None, Stop, MatterSetup } interrupt_before_storing;
int connect_error, cancel_error, discovery_error, bond_delete_error, remotes_error;
// Flash that cannot be opened, or a list of saved remotes that cannot be read.
int nvs_open_error, remotes_read_error;
int privacy_remove_error;
// How the next pairing links end, one per connection attempt; a link without
// an entry connects as usual. Each loss carries its HCI disconnect reason.
enum class Loss { BeforeReport, AfterReport, DuringSecurity };
struct LostLink { Loss loss; int reason; };
std::deque<LostLink> lost_links;
// Security ends with this link loss once, or always with this refusal.
int security_loss, security_error;
// The remotes ask for security as soon as they connect. NimBLE is then already
// encrypting the link, with the stored key or by pairing, and refuses the
// worker's request. With a stored key, that refusal also drops NimBLE's own
// procedure, and the encryption ends without an event. Pairing goes on.
bool remotes_ask_first, encryption_fails;
int64_t encryption_us = 300000;
struct { int64_t ends; bool pairs, reported; } encryption; // The running one; ends is 0 without.
int64_t lose_link_at;
// An encryption with a stale key ended just before the worker asked to pair.
// Its event arrives after that request, and then the pairing fails.
bool stale_result_late;
// Matter setup or Add Amity advertises on the same controller.
bool advertising;
// Pair arrives in the middle of a worker's turn, once its clean-up lets go of the lock.
bool pair_mid_turn, pair_at_unlock;
// A connection needs this long to reach the advertising remote; an attempt
// with a shorter duration ends with NimBLE's connect timeout.
int connect_latency_ms;
// A remote with a Database Hash can have its GATT layout saved.
bool database_hash, disconnect_on_hash_read;
uint8_t hash[16] = {0xa5, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
std::map<std::string, std::vector<uint8_t>> nvs;
unsigned hash_reads, ccc_writes, layouts_saved;
// Stop arrives once the remote is saved, before its layout is.
bool stop_after_saving;
std::vector<ble_addr_t> privacy_removals, bond_removals, accept_list;
unsigned recursive_depth, positive_keys, key_releases, disconnects;
// Key and disconnect callbacks: the link index with the key, or 0xffff for a disconnect.
std::vector<std::tuple<uint8_t, uint16_t, bool>> events;
struct Conn {
    uint16_t handle; int device; ble_gap_event_fn *callback; void *token; ble_gap_conn_desc descriptor;
    uint16_t mtu = 23; // A notification carries at most three bytes less.
    bool mtu_asked = false;
    // When the host last sent a request, and the longest time without one. After
    // 30 s without anything encrypted the remote's controller asks for something.
    int64_t requested_at = 0, longest_silence = 0;
};
std::vector<Conn> conns;
ble_gap_event_fn *scan_callback;
void *scan_token;
std::vector<Connect> connects;
std::vector<uint16_t> terminations;
std::vector<std::string> warnings, infos;
std::vector<std::unique_ptr<TestSemaphore>> semaphores;
std::unique_ptr<TestQueue> queue;
constexpr uint8_t report_map[] = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x05, 0x07,
    0x19, 0x04, 0x29, 0x0b, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0xc0
};
// A second HID service with one bit for each of 224 keys: a report of 28 bytes.
constexpr uint8_t long_report_map[] = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x05, 0x07,
    0x19, 0x00, 0x29, 0xdf, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0xe0, 0x81, 0x02, 0xc0
};
bool long_reports;
// The remotes raise the MTU themselves, as soon as they connect.
bool remotes_raise_mtu;
// How they answer a request for a larger MTU, and how often the main made one.
// A key can be pressed while an answer is awaited.
enum class MtuAnswer { Granted, Refused, None } mtu_answer = MtuAnswer::Granted;
unsigned mtu_requests;
bool key_during_mtu_request;
std::vector<uint16_t> subscribed_mtus; // The MTU at each subscription.
// A Battery Service, if any: its level can be read, and perhaps notified.
enum class Battery { None, ReadOnly, Notified } battery = Battery::None;
uint8_t battery_level = 100;
// A key pressed and released while the answer to a read is awaited.
bool key_during_read;

bool same(const ble_addr_t &a, const ble_addr_t &b) { return (a.type & 1) == (b.type & 1) && !memcmp(a.val, b.val, 6); }
int device_of(const ble_addr_t &address) {
    for (int i = 0; i < 2; ++i) if (same(devices[i].address, address)) return i;
    return -1;
}
// NimBLE's key store holds the test remotes' keys and then the leftover ones.
std::vector<ble_addr_t> key_store(int type = BLE_STORE_OBJ_TYPE_PEER_SEC) {
    std::vector<ble_addr_t> peers;
    for (const auto &device : devices) if (device.host_bond) peers.push_back(device.address);
    for (const auto &leftover : leftovers)
        if (type == BLE_STORE_OBJ_TYPE_PEER_SEC || leftover.ours) peers.push_back(leftover.address);
    return peers;
}
bool store_full() { return key_store().size() >= MYNEWT_VAL(BLE_STORE_MAX_BONDS); }
void forget_key(const ble_addr_t &address) {
    const int device = device_of(address);
    if (device >= 0) devices[device].host_bond = false;
    else leftovers.erase(std::remove_if(leftovers.begin(), leftovers.end(), [&](const Leftover &leftover) {
        return same(leftover.address, address);
    }), leftovers.end());
}
// The handler that Matter sets. It unpairs the oldest peer.
int matter_store_status(ble_store_status_event *event, void *) {
    if (event->event_code == BLE_STORE_EVENT_OVERFLOW) forget_key(key_store().front());
    return 0;
}
int store_status(int code) {
    ble_store_status_event event{code};
    return ble_hs_cfg.store_status_cb(&event, nullptr);
}
// To the SDK's own key store, an all-zero address means the first peer, or every peer.
bool any_peer(const ble_addr_t &address) { return !address.type && std::all_of(address.val, address.val + 6, [](uint8_t byte) { return !byte; }); }
// The SDK's own key store. One write replaces what an identity has.
const Device *pairing_device;
int nimble_store_write(int type, const ble_store_value *value) {
    assert(host_locked);
    const ble_addr_t &identity = type == BLE_STORE_OBJ_TYPE_PEER_ADDR ? value->rpa_rec.peer_addr : value->sec.peer_addr;
    const int index = device_of(any_peer(identity) && !key_store().empty() ? key_store().front() : identity);
    if (type == BLE_STORE_OBJ_TYPE_PEER_SEC) {
        if (store_full() && !(index >= 0 && devices[index].host_bond)) return BLE_HS_ESTORE_CAP;
        ++stored_keys;
        if (index >= 0) {
            devices[index].host_bond = true;
            devices[index].controller_irk = MYNEWT_VAL(BLE_HS_PVCY);
            devices[index].forgot_bond = pairing_device != &devices[index];
        } else leftovers.push_back({identity, true});
    }
    writes.emplace_back(type, identity);
    return 0;
}
int store_write(int type, const ble_store_value &value) {
    for (;;) {
        host_locked = true;
        const int err = ble_hs_cfg.store_write_cb(type, &value);
        host_locked = false;
        if (err != BLE_HS_ESTORE_CAP) return err;
        if (const int full = store_status(BLE_STORE_EVENT_OVERFLOW)) return full;
    }
}
// A pairing succeeds. NimBLE reports it to the link's owner, stores the keys
// under the identity that the device sent, and then reports the encryption.
// tests/nimble_key_store_test.py runs the SDK's code for this.
void report_pairing(const Conn &link) {
    ble_gap_event event{};
    event.type = BLE_GAP_EVENT_PARING_COMPLETE;
    event.pairing_complete.conn_handle = link.handle;
    link.callback(&event, link.token);
}
void store_keys(Conn &link) {
    pairing_device = &devices[link.device];
    ble_addr_t identity = claimed ? *claimed : pairing_device->address;
    identity.type &= 1;
    link.descriptor.peer_id_addr = identity;
    ble_store_value keys{}, addresses{};
    keys.sec.peer_addr = addresses.rpa_rec.peer_addr = identity;
    keys.sec.ltk_present = 1;
    store_write(BLE_STORE_OBJ_TYPE_OUR_SEC, keys);
    store_write(BLE_STORE_OBJ_TYPE_PEER_SEC, keys);
    store_write(BLE_STORE_OBJ_TYPE_PEER_ADDR, addresses);
}
void complete_pairing(Conn &link) {
    report_pairing(link);
    store_keys(link);
}
void report_encryption(const Conn &link) {
    ble_gap_event event{};
    event.type = BLE_GAP_EVENT_ENC_CHANGE;
    event.enc_change.conn_handle = link.handle;
    link.callback(&event, link.token);
}
// A device pairs on a link that is not a remote's, as during Matter setup or Add Amity.
int other_link_event(ble_gap_event *, void *) { return 0; }
void pair_on_other_link(int device) {
    Conn link{90, device, other_link_event, nullptr, {}};
    complete_pairing(link);
    report_encryption(link);
}
// Bond removal only ever targets a test remote or a leftover key.
Device &bonded_device(const ble_addr_t &address) {
    const int device = device_of(address);
    assert(device >= 0);
    return devices[device];
}
Conn *conn(uint16_t handle) {
    for (auto &entry : conns) if (entry.handle == handle) return &entry;
    return nullptr;
}
// The host sends a request on an encrypted link.
Conn *request(uint16_t handle) {
    Conn *entry = conn(handle);
    if (!entry) return nullptr;
    entry->longest_silence = std::max(entry->longest_silence, now - std::exchange(entry->requested_at, now));
    return entry;
}
Conn *conn_of(int device) {
    for (auto &entry : conns) if (entry.device == device) return &entry;
    return nullptr;
}
uint16_t handle_of(int device) { return device ? 44 : 42; }
std::array<uint8_t, 6> printed(const ble_addr_t &address) {
    std::array<uint8_t, 6> result{};
    for (size_t i = 0; i < 6; ++i) result[i] = address.val[5 - i];
    return result;
}

// Ends the encryption the remote asked for, if it is due by then.
void end_encryption(int64_t due) {
    if (!encryption.ends || encryption.ends > due) return;
    const auto ended = std::exchange(encryption, {});
    now = std::max(now, ended.ends);
    Conn &link = conns.front();
    Device &device = devices[link.device];
    // A device without the key that NimBLE offers refuses it, as below.
    const bool refused = !ended.pairs && device.forgot_bond;
    const bool pairs = ended.pairs || (refused && ended.reported && MYNEWT_VAL(BLE_RESTART_PAIR));
    const int failure = refused && !pairs ? BLE_HS_HCI_ERR(BLE_ERR_PINKEY_MISSING) : encryption_fails ? BLE_HS_EAUTHEN : 0;
    if (!failure) {
        link.descriptor.sec_state.encrypted = true;
        if (pairs) complete_pairing(link);
    }
    if (!ended.reported) return;
    ble_gap_event event{};
    event.type = BLE_GAP_EVENT_ENC_CHANGE;
    event.enc_change.conn_handle = link.handle;
    event.enc_change.status = failure;
    link.callback(&event, link.token);
}

void complete_connect(int status, const Connect &attempt, uint16_t handle, int device = 0) {
    connecting = false;
    if (!status) {
        if (attempt.accept_list)
            assert(std::any_of(attempt.listed.begin(), attempt.listed.end(),
                               [&](const ble_addr_t &a) { return same(a, devices[device].address); }));
        else assert(device_of(attempt.target) == device);
        Conn entry{handle, device, attempt.callback, attempt.token, {}};
        entry.requested_at = now;
        entry.descriptor.conn_handle = handle;
        entry.descriptor.peer_id_addr = devices[device].address;
        entry.descriptor.peer_id_addr.type &= 1;
        entry.descriptor.sec_state.bonded = true;
        if (remotes_raise_mtu) entry.mtu = 247;
        entry.mtu_asked = remotes_raise_mtu;
        conns.push_back(entry);
        if (remotes_ask_first) encryption = {now + encryption_us, !devices[device].host_bond, true};
    }
    ble_gap_event event{};
    event.type = BLE_GAP_EVENT_CONNECT;
    event.connect.status = status;
    event.connect.conn_handle = handle;
    attempt.callback(&event, attempt.token);
    end_encryption(now); // It can end before the worker makes its own request.
}

void complete_connect(int status = 0, int device = 0) {
    assert(!connects.empty());
    const auto attempt = connects.back(); // Callbacks can append future attempts.
    complete_connect(status, attempt, handle_of(device), device);
}

void disconnect(int reason = BLE_HS_HCI_ERR(BLE_ERR_REM_USER_CONN_TERM), int device = 0) {
    Conn *entry = conn_of(device);
    assert(entry);
    const Conn gone = *entry;
    encryption = {};
    conns.erase(conns.begin() + (entry - conns.data()));
    ble_gap_event event{};
    event.type = BLE_GAP_EVENT_DISCONNECT;
    event.disconnect.reason = reason;
    event.disconnect.conn = gone.descriptor;
    gone.callback(&event, gone.token);
}

// NimBLE reports a central link only after reading the remote's features and
// version. A link lost before then produces a disconnect without a connect.
void lose_unreported_link(int reason, int device = 0) {
    connecting = false;
    ble_gap_event event{};
    event.type = BLE_GAP_EVENT_DISCONNECT;
    event.disconnect.reason = reason;
    event.disconnect.conn.conn_handle = 43;
    event.disconnect.conn.peer_id_addr = devices[device].address;
    connects.back().callback(&event, connects.back().token);
}

void notify(uint16_t attribute, std::initializer_list<uint8_t> bytes, int device = 0) {
    const Conn *entry = conn_of(device);
    assert(entry);
    std::vector<uint8_t> data(bytes);
    data.resize(std::min<size_t>(data.size(), entry->mtu - 3u));
    os_mbuf mbuf{data.data(), uint16_t(data.size())};
    ble_gap_event event{};
    event.type = BLE_GAP_EVENT_NOTIFY_RX;
    event.notify_rx.conn_handle = entry->handle;
    event.notify_rx.attr_handle = attribute;
    event.notify_rx.om = &mbuf;
    entry->callback(&event, entry->token);
}

std::string layout_key(int device) {
    char key[16];
    ::layout_key(key, devices[device].address);
    return key;
}
std::vector<uint8_t> layout(int device = 0) {
    const auto found = nvs.find(layout_key(device));
    return found == nvs.end() ? std::vector<uint8_t>{} : found->second;
}
ble::GattLayout saved_layout(int device = 0) {
    ble::GattLayout result;
    const auto data = layout(device);
    assert(ble::decode_gatt_layout(data.data(), data.size(), result));
    return result;
}
// The saved remotes, earliest first.
std::vector<ble::SavedRemote> saved() {
    std::vector<ble::SavedRemote> result;
    const auto found = nvs.find("remotes");
    if (found != nvs.end()) assert(ble::decode_saved_remotes(found->second.data(), found->second.size(), 2, result));
    return result;
}
bool saved_device(int device) {
    const auto list = saved();
    return std::any_of(list.begin(), list.end(), [&](const ble::SavedRemote &remote) {
        return remote.type == (devices[device].address.type & 1) &&
               !memcmp(remote.address.data(), devices[device].address.val, 6);
    });
}
// Saves remotes as an earlier boot paired them, with their bonds.
void save(std::initializer_list<std::pair<int, const char *>> list) {
    std::vector<ble::SavedRemote> remotes;
    for (const auto &[device, name] : list) {
        ble::SavedRemote remote;
        remote.type = devices[device].address.type & 1;
        memcpy(remote.address.data(), devices[device].address.val, 6);
        remote.name = name;
        remotes.push_back(remote);
        devices[device].host_bond = true;
        devices[device].controller_irk = MYNEWT_VAL(BLE_HS_PVCY);
    }
    nvs["remotes"] = ble::encode_saved_remotes(remotes);
}

// The test remote advertises a connectable HID appearance to the search.
void advertise(int device = 0, uint8_t address_type = 0xff) {
    assert(scanning && scan_callback);
    static constexpr uint8_t hid[] = {1};
    ble_gap_event event{};
    event.type = BLE_GAP_EVENT_DISC;
    event.disc.addr = devices[device].address;
    if (address_type != 0xff) event.disc.addr.type = address_type;
    event.disc.event_type = BLE_HCI_ADV_RPT_EVTYPE_ADV_IND;
    event.disc.rssi = -40;
    event.disc.data = hid;
    event.disc.length_data = sizeof(hid);
    scan_callback(&event, scan_token);
}

void run_steps(unsigned count) {
    steps = count;
    try { worker(nullptr); assert(false); }
    catch (const Stopped &) {}
}

ble_remote_status_t status() {
    ble_remote_status_t result{};
    ble_remote_get_status(&result);
    return result;
}
ble_remote_paired_t remote(size_t index = 0) {
    const auto current = status();
    assert(index < current.count);
    return current.remotes[index];
}
bool is(const ble_remote_paired_t &remote, int device) {
    return !memcmp(remote.peer.address, printed(devices[device].address).data(), 6);
}
esp_err_t unpair(int device = 0) { return ble_remote_unpair(printed(devices[device].address).data()); }

// A device that advertises the first remote's address answers the listening
// host, whose worker then has a turn. Its link ends when the worker closes it.
void refused_link() {
    complete_connect();
    run_steps(1);
    const auto refused = remote();
    assert(!refused.connected && refused.connecting && terminations.back() == handle_of(0));
    disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL));
}
size_t log_lines() { return warnings.size() + infos.size() + host_log_calls; }

// NimBLE logs each of its GAP procedures and GATT reads at INFO.
void host_log() { if (host_log_level >= ESP_LOG_INFO) ++host_log_calls; }

// The retries a pairing search started, from their log lines.
long retries_logged() {
    return std::count_if(infos.begin(), infos.end(), [](const std::string &line) {
        return line.find("Retrying the remote") != std::string::npos;
    });
}

// Starts the UI's 20 s pairing search and returns its deadline.
int64_t start_search() {
    const int64_t deadline = now + 20000000;
    assert(ble_remote_start_pairing(20) == ESP_OK);
    run_steps(1);
    assert(scanning && status().pairing);
    return deadline;
}

ble_uuid_any_t uuid(uint16_t value) {
    ble_uuid_any_t result{};
    result.u16.u.type = 16;
    result.u16.value = value;
    return result;
}

void record_keys() {
    key_callback = [](uint8_t remote, uint16_t, uint16_t, bool pressed, void *) {
        if (pressed) ++positive_keys; else ++key_releases;
        events.emplace_back(remote, 0, pressed);
    };
    disconnect_callback = [](uint8_t remote, void *) {
        ++disconnects;
        events.emplace_back(remote, 0xffff, false);
    };
}
} // namespace fake

void test_ble_log(bool warning, const char *format, ...) {
    char text[256];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    (warning ? fake::warnings : fake::infos).emplace_back(text);
}
void esp_log_level_set(const char *tag, esp_log_level_t level) { assert(!strcmp(tag, "NimBLE")); fake::host_log_level = level; }
esp_log_level_t esp_log_level_get(const char *tag) { assert(!strcmp(tag, "NimBLE")); return fake::host_log_level; }
int64_t esp_timer_get_time() {
    const int64_t time = fake::now;
    fake::now += std::exchange(fake::clock_jump, int64_t(0));
    return time;
}

SemaphoreHandle_t xSemaphoreCreateRecursiveMutex() {
    fake::semaphores.push_back(std::make_unique<TestSemaphore>(TestSemaphore{true, true}));
    return fake::semaphores.back().get();
}
SemaphoreHandle_t xSemaphoreCreateBinary() {
    fake::semaphores.push_back(std::make_unique<TestSemaphore>(TestSemaphore{false, false}));
    return fake::semaphores.back().get();
}
BaseType_t xSemaphoreTakeRecursive(SemaphoreHandle_t sem, TickType_t) {
    assert(sem && sem->recursive && !fake::host_locked); ++fake::recursive_depth; return pdTRUE;
}
BaseType_t xSemaphoreGiveRecursive(SemaphoreHandle_t sem) {
    assert(sem && sem->recursive && fake::recursive_depth);
    if (!--fake::recursive_depth && std::exchange(fake::pair_at_unlock, false)) assert(ble_remote_start_pairing(20) == ESP_OK);
    return pdTRUE;
}
BaseType_t xSemaphoreTake(SemaphoreHandle_t sem, TickType_t ticks) {
    assert(sem && !sem->recursive);
    if (ticks) ++fake::blocking_waits;
    if (!sem->available && ticks) {
        const int64_t until = fake::now + int64_t(ticks) * 1000;
        fake::end_encryption(until);
        if (!sem->available) fake::now = until;
    }
    if (!sem->available) return pdFALSE;
    sem->available = false;
    return pdTRUE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t sem) {
    assert(sem && !sem->recursive); sem->available = true; return pdTRUE;
}
void vTaskDelay(TickType_t ticks) {
    const int64_t until = fake::now + int64_t(ticks) * 1000;
    fake::end_encryption(until);
    fake::now = until;
    if (fake::lose_link_at && fake::now >= fake::lose_link_at) {
        fake::lose_link_at = 0;
        fake::disconnect();
    }
}
QueueHandle_t xQueueCreate(unsigned capacity, unsigned item_size) {
    fake::queue = std::make_unique<TestQueue>(TestQueue{capacity, item_size, {}});
    return fake::queue.get();
}
BaseType_t xQueueSend(QueueHandle_t queue, const void *item, TickType_t ticks) {
    assert(queue && !ticks);
    if (queue->items.size() == queue->capacity) return pdFALSE;
    const auto data = static_cast<const uint8_t *>(item);
    queue->items.emplace_back(data, data + queue->item_size);
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t queue, void *item, TickType_t ticks) {
    assert(queue && ticks <= 500); // One tick is one millisecond here.
    if(ticks){if (!fake::steps) throw fake::Stopped{};--fake::steps;}
    else if(queue->items.empty())return pdFALSE;
    if (queue->items.empty()) { fake::now += int64_t(ticks) * 1000; return pdFALSE; }
    memcpy(item, queue->items.front().data(), queue->item_size);
    queue->items.pop_front();
    return pdTRUE;
}
BaseType_t xTaskCreate(TaskFunction_t function, const char *, uint32_t, void *, unsigned, TaskHandle_t *) {
    assert(function == worker); return pdPASS;
}

esp_err_t nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *handle) {
    assert(!strcmp(name, "ble_remote"));
    if (fake::nvs_open_error) return fake::nvs_open_error;
    // Nothing has been saved yet on a new Amity.
    if (mode == NVS_READONLY && fake::nvs.empty()) return ESP_ERR_NVS_NOT_FOUND;
    *handle = 1; return ESP_OK;
}
void nvs_close(nvs_handle_t) {}
esp_err_t nvs_get_blob(nvs_handle_t, const char *key, void *data, size_t *size) {
    if (!strcmp(key, "remotes") && fake::remotes_read_error) return fake::remotes_read_error;
    const auto found = fake::nvs.find(key);
    if (found == fake::nvs.end()) return ESP_ERR_NVS_NOT_FOUND;
    if (data) { assert(*size >= found->second.size()); memcpy(data, found->second.data(), found->second.size()); }
    *size = found->second.size();
    return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t, const char *key, const void *data, size_t size) {
    const std::string name = key;
    assert(name.size() <= 15);
    if (name == "remotes") {
        if (fake::remotes_error) return fake::remotes_error;
        ++fake::persisted;
    } else {
        assert(name[0] == 'l');
        if (std::exchange(fake::stop_after_saving, false)) assert(!fake::recursive_depth && ble_remote_stop_pairing() == ESP_OK);
        ++fake::layouts_saved;
    }
    const auto bytes = static_cast<const uint8_t *>(data);
    fake::nvs[name].assign(bytes, bytes + size);
    return ESP_OK;
}
esp_err_t nvs_erase_key(nvs_handle_t, const char *key) {
    if (!strcmp(key, "remotes") && fake::remotes_error) return fake::remotes_error;
    return fake::nvs.erase(key) ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}
esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }

extern "C" {
struct ble_hs_cfg ble_hs_cfg{};
int ble_hs_synced() { return fake::synced; }
int ble_hs_id_copy_addr(uint8_t type, uint8_t *address, int *) {
    assert(type == BLE_ADDR_PUBLIC); memset(address, 0x17, 6); return 0;
}
uint16_t ble_uuid_u16(const ble_uuid_t *uuid) {
    return uuid->type == 16 ? reinterpret_cast<const ble_uuid16_t *>(uuid)->value : 0;
}
int os_mbuf_copydata(const os_mbuf *mbuf, int offset, int length, void *out) {
    assert(offset >= 0 && length >= 0 && offset + length <= mbuf->length);
    memcpy(out, mbuf->data + offset, length); return 0;
}
int ble_hs_adv_parse_fields(ble_hs_adv_fields *fields, const uint8_t *data, uint8_t length) {
    if (length != 1 || data[0] != 1) return BLE_HS_EBADDATA;
    *fields = {};
    fields->appearance_is_present = 1;
    fields->appearance = 15 << 6; // HID category
    return 0;
}
int ble_gap_wl_set(const ble_addr_t *addresses, uint8_t count) {
    // The controller refuses list changes while initiating from the list.
    assert(!fake::connecting && count && count <= 12);
    fake::accept_list.assign(addresses, addresses + count);
    for (const auto &address : fake::accept_list) assert(address.type <= 1 && fake::device_of(address) >= 0);
    ++fake::accept_list_sets;
    fake::host_log();
    return 0;
}
int ble_gap_connect(uint8_t own, const ble_addr_t *peer, int32_t duration,
                    const ble_gap_conn_params *params, ble_gap_event_fn *callback, void *token) {
    assert(own == BLE_OWN_ADDR_PUBLIC && (!peer || fake::device_of(*peer) >= 0));
    assert(!fake::connecting && !fake::scanning);
    fake::Connect attempt{duration, params != nullptr, params ? *params : ble_gap_conn_params{}, callback, token,
                          fake::now, !peer, {}, peer ? *peer : ble_addr_t{}};
    if (!peer) attempt.listed = fake::accept_list;
    fake::connects.push_back(attempt);
    fake::host_log();
    if (fake::connect_error) return fake::connect_error;
    fake::connecting = true;
    if (!fake::lost_links.empty()) {
        const auto link = fake::lost_links.front();
        fake::lost_links.pop_front();
        if (link.loss == fake::Loss::BeforeReport) {
            fake::lose_unreported_link(link.reason);
        } else {
            fake::complete_connect();
            if (link.loss == fake::Loss::AfterReport) fake::disconnect(link.reason);
            else fake::security_loss = link.reason;
        }
        return 0;
    }
    if (fake::connect_latency_ms) {
        if (duration < fake::connect_latency_ms) {
            // NimBLE cancels an attempt whose duration ends and reports a timeout.
            fake::now += int64_t(duration) * 1000;
            fake::complete_connect(BLE_HS_ETIMEOUT);
            return 0;
        }
        fake::now += int64_t(fake::connect_latency_ms) * 1000;
    }
    if (fake::stop_during_connect) {
        // Stop arrives from the web task while the worker waits for this link.
        assert(ble_remote_stop_pairing() == ESP_ERR_TIMEOUT); // The link is still closing.
        assert(ble_remote_pause_background(false) == ESP_OK); // Radio control resumes once idle.
    }
    if (fake::immediate_connect && peer) { // Background connections wait for their remote.
        const int device = fake::device_of(*peer);
        fake::complete_connect(0, device);
        if (fake::disconnect_after_connect) fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_SPVN_TMO), device);
    }
    return 0;
}
int ble_gap_conn_active() { return fake::connecting; }
int ble_gap_conn_cancel() {
    if (!fake::connecting) return BLE_HS_EALREADY;
    ++fake::cancellations;
    fake::host_log();
    if (fake::cancel_error) return fake::cancel_error;
    // The controller remains busy until its connection-completion event arrives.
    return 0;
}
int ble_gap_conn_find(uint16_t handle, ble_gap_conn_desc *out) {
    const auto *entry = fake::conn(handle);
    if (!entry) return BLE_HS_ENOTCONN;
    *out = entry->descriptor; return 0;
}
int ble_gap_conn_rssi(uint16_t handle, int8_t *rssi) {
    const auto *entry = fake::conn(handle);
    if (!entry) return BLE_HS_ENOTCONN;
    *rssi = entry->device ? -70 : -61; return 0;
}
int ble_gap_terminate(uint16_t handle, uint8_t) {
    assert(handle != BLE_HS_CONN_HANDLE_NONE);
    fake::host_log();
    fake::terminations.push_back(handle); return 0;
}
int ble_gap_disc(uint8_t own, int32_t duration, const ble_gap_disc_params *params, ble_gap_event_fn *callback, void *token) {
    assert(own == BLE_OWN_ADDR_PUBLIC && duration > 0);
    assert(params && params->itvl==0x80 && params->window==params->itvl && !params->filter_duplicates);
    assert(!fake::connecting); // Cancellation must finish before a pairing search.
    ++fake::scans; fake::scanning = true; fake::scan_callback = callback; fake::scan_token = token; return 0;
}
int ble_gap_disc_cancel() { fake::scanning = false; return 0; }
int ble_gap_disc_active() {
    if (std::exchange(fake::pair_mid_turn, false)) fake::pair_at_unlock = true;
    return fake::scanning;
}
int ble_gap_adv_active() { return fake::advertising; }
int ble_gap_security_initiate(uint16_t handle) {
    auto *entry = fake::conn(handle);
    assert(entry);
    auto &device = fake::devices[entry->device];
    ++fake::security_calls;
    if (fake::encryption.ends) {
        if (!fake::encryption.reported) return BLE_HS_HCI_ERR(BLE_ERR_CMD_DISALLOWED);
        if (device.host_bond) fake::encryption.reported = false;
        return BLE_HS_EALREADY;
    }
    if (std::exchange(fake::stale_result_late, false)) {
        entry->descriptor.sec_state.encrypted = true; // The failed pairing leaves the link as it is.
        for (const int status : {0, BLE_HS_EAUTHEN}) {
            ble_gap_event event{};
            event.type = BLE_GAP_EVENT_ENC_CHANGE;
            event.enc_change.conn_handle = handle;
            event.enc_change.status = status;
            entry->callback(&event, entry->token);
        }
        return 0;
    }
    if (fake::security_loss || fake::security_error) {
        // Neither a lost link nor a refusal leaves a bond. NimBLE ends the
        // pairing of a lost link before it reports the disconnect.
        const int loss = fake::security_loss;
        ble_gap_event event{};
        event.type = BLE_GAP_EVENT_ENC_CHANGE;
        event.enc_change.conn_handle = handle;
        event.enc_change.status = loss ? BLE_HS_ENOTCONN : fake::security_error;
        entry->callback(&event, entry->token);
        if (loss) { fake::security_loss = 0; fake::disconnect(loss, entry->device); }
        return 0;
    }
    // NimBLE encrypts with a stored key and pairs without one. A device that
    // does not have the key answers "PIN or Key Missing", and the link stays
    // up. ble_sm_process_result() then either pairs at once and replaces the
    // key, or reports the answer. tests/nimble_lost_key_test.py runs it.
    if (device.host_bond && device.forgot_bond && !MYNEWT_VAL(BLE_RESTART_PAIR)) {
        ble_gap_event event{};
        event.type = BLE_GAP_EVENT_ENC_CHANGE;
        event.enc_change.conn_handle = handle;
        event.enc_change.status = BLE_HS_HCI_ERR(BLE_ERR_PINKEY_MISSING);
        entry->callback(&event, entry->token);
        return 0;
    }
    if (!device.host_bond || device.forgot_bond) {
        if (fake::store_full()) if (const int err = fake::store_status(BLE_STORE_EVENT_FULL)) return err;
        if (fake::stop_before_keys) {
            assert(ble_remote_stop_pairing() == ESP_ERR_TIMEOUT); // The pairing is still running.
            return 0;
        }
        if (fake::interrupt_before_storing != fake::Interrupt::None) {
            const bool stop = std::exchange(fake::interrupt_before_storing, fake::Interrupt::None) == fake::Interrupt::Stop;
            fake::report_pairing(*entry);
            assert((stop ? ble_remote_stop_pairing() : ble_remote_cancel_setup()) == ESP_ERR_TIMEOUT); // The link is still closing.
            if (stop) assert(ble_remote_pause_background(false) == ESP_OK); // Radio control resumes once idle.
            return 0;
        }
        fake::complete_pairing(*entry);
    }
    entry->descriptor.sec_state.encrypted = true;
    if (fake::stop_during_security) {
        // Stop arrives from the web task while the worker waits for bonding.
        assert(ble_remote_stop_pairing() == ESP_ERR_TIMEOUT); // The link is still closing.
        assert(ble_remote_pause_background(false) == ESP_OK); // Radio control resumes once idle.
    }
    ble_gap_event event{};
    event.type = BLE_GAP_EVENT_ENC_CHANGE;
    event.enc_change.conn_handle = handle;
    entry->callback(&event, entry->token);
    return 0;
}
int ble_hs_pvcy_remove_entry(uint8_t type, const uint8_t *address) {
    // The pinned controller API cannot change its resolver while initiating
    // or discovering. Its state is independent of persisted security records.
    assert(!fake::connecting && !fake::scanning);
    ble_addr_t peer{}; peer.type = type & 1; memcpy(peer.val, address, sizeof(peer.val));
    fake::privacy_removals.push_back(peer);
    if (fake::device_of(peer) < 0) return fake::advertising ? BLE_HS_HCI_ERR(BLE_ERR_CMD_DISALLOWED) : fake::privacy_remove_error;
    auto &device = fake::bonded_device(peer);
    assert(peer.type == (device.address.type & 1));
    // The controller also refuses while advertising. NimBLE passes that on.
    if (fake::advertising) return BLE_HS_HCI_ERR(BLE_ERR_CMD_DISALLOWED);
    if (fake::privacy_remove_error) return fake::privacy_remove_error;
    if (!device.controller_irk) return BLE_HS_HCI_ERR(BLE_ERR_UNK_CONN_ID);
    device.controller_irk = false;
    return 0;
}
int ble_store_util_delete_peer(const ble_addr_t *peer) {
    ++fake::removed_bonds; fake::bond_removals.push_back(*peer);
    if (fake::any_peer(*peer)) {
        for (const auto &every : fake::key_store()) fake::forget_key(every);
        return 0;
    }
    if (fake::device_of(*peer) < 0) {
        if (!fake::bond_delete_error) fake::forget_key(*peer);
        return fake::bond_delete_error;
    }
    auto &device = fake::bonded_device(*peer);
    assert(peer->type == (device.address.type & 1));
    if (!fake::bond_delete_error) device.host_bond = false;
    return fake::bond_delete_error;
}
int ble_store_read_peer_sec(const ble_store_key_sec *key, ble_store_value_sec *value) {
    assert(key->peer_addr.type <= 1); // As the SDK asserts.
    const bool any = fake::any_peer(key->peer_addr) && !fake::key_store().empty();
    const int device = fake::device_of(any ? fake::key_store().front() : key->peer_addr);
    if (device < 0 || !fake::devices[device].host_bond) return BLE_HS_ENOENT;
    *value = {};
    value->peer_addr = key->peer_addr;
    value->ltk_present = 1;
    return 0;
}
int ble_store_iterate(int type, ble_store_iterator_fn *callback, void *cookie) {
    for (const auto &peer : fake::key_store(type)) {
        ble_store_value value{};
        value.sec.peer_addr = peer;
        value.sec.ltk_present = 1;
        if (callback(type, &value, cookie)) break;
    }
    return 0;
}
int ble_att_set_preferred_mtu(uint16_t) { return 0; }
uint16_t ble_att_mtu(uint16_t handle) {
    const auto *entry = fake::conn(handle);
    return entry ? entry->mtu : 0;
}
int ble_gattc_disc_all_svcs(uint16_t handle, ble_gatt_disc_svc_fn *callback, void *token) {
    const auto *entry = fake::conn(handle);
    if (!entry) return BLE_HS_ENOTCONN;
    ++fake::discovery_calls;
    if (fake::disconnect_during_discovery) { fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_REM_USER_CONN_TERM), entry->device); return 0; }
    if (fake::discovery_error) return fake::discovery_error;
    const ble_gatt_error success{}, done{BLE_HS_EDONE, 0};
    const ble_gatt_svc service{1, 10, fake::uuid(0x1812)}, gatt{11, 14, fake::uuid(0x1801)},
        battery{15, 18, fake::uuid(0x180f)}, long_service{21, 30, fake::uuid(0x1812)};
    callback(handle, &success, &service, token);
    if (fake::database_hash) callback(handle, &success, &gatt, token);
    if (fake::battery != fake::Battery::None) callback(handle, &success, &battery, token);
    if (fake::long_reports) callback(handle, &success, &long_service, token);
    callback(handle, &done, nullptr, token); return 0;
}
int ble_gattc_disc_all_chrs(uint16_t handle, uint16_t start, uint16_t end, ble_gatt_chr_fn *callback, void *token) {
    if (!fake::conn(handle)) return BLE_HS_ENOTCONN;
    const ble_gatt_error success{}, done{BLE_HS_EDONE, 0};
    if (start == 11) {
        assert(fake::database_hash && end == 14);
        const ble_gatt_chr hash{12, 13, BLE_GATT_CHR_PROP_READ, fake::uuid(0x2b2a)};
        callback(handle, &success, &hash, token);
        callback(handle, &done, nullptr, token); return 0;
    }
    if (start == 15) {
        assert(end == 18);
        const bool notified = fake::battery == fake::Battery::Notified;
        const ble_gatt_chr level{16, 17, uint8_t(BLE_GATT_CHR_PROP_READ | (notified ? BLE_GATT_CHR_PROP_NOTIFY : 0)),
                                 fake::uuid(0x2a19)};
        callback(handle, &success, &level, token);
        callback(handle, &done, nullptr, token); return 0;
    }
    assert((start == 1 || (start == 21 && fake::long_reports)) && end == start + 9);
    const ble_gatt_chr map{uint16_t(start + 1), uint16_t(start + 2), BLE_GATT_CHR_PROP_READ, fake::uuid(0x2a4b)};
    const ble_gatt_chr report{uint16_t(start + 3), uint16_t(start + 4), BLE_GATT_CHR_PROP_NOTIFY, fake::uuid(0x2a4d)};
    callback(handle, &success, &map, token);
    callback(handle, &success, &report, token);
    callback(handle, &done, nullptr, token); return 0;
}
int ble_gattc_disc_all_dscs(uint16_t handle, uint16_t start, uint16_t end, ble_gatt_dsc_fn *callback, void *token) {
    if (!fake::conn(handle)) return BLE_HS_ENOTCONN;
    const ble_gatt_error success{}, done{BLE_HS_EDONE, 0};
    if (start == 17) {
        const ble_gatt_dsc ccc{18, fake::uuid(0x2902)};
        if (fake::battery == fake::Battery::Notified) callback(handle, &success, start, &ccc, token);
        callback(handle, &done, start, nullptr, token); return 0;
    }
    assert((start == 5 || (start == 25 && fake::long_reports)) && end == start + 5);
    const ble_gatt_dsc ccc{uint16_t(start + 1), fake::uuid(0x2902)}, reference{uint16_t(start + 2), fake::uuid(0x2908)};
    callback(handle, &success, start, &ccc, token);
    callback(handle, &success, start, &reference, token);
    callback(handle, &done, start, nullptr, token); return 0;
}
int ble_gattc_read_long(uint16_t handle, uint16_t attr_handle, uint16_t, ble_gatt_attr_fn *callback, void *token) {
    const auto *entry = fake::request(handle);
    if (!entry) return BLE_HS_ENOTCONN;
    fake::host_log();
    if (fake::key_during_read) {
        assert(!fake::recursive_depth); // The host task delivers the key at once.
        fake::notify(5, {0x01}, entry->device);
        fake::notify(5, {0x00}, entry->device);
    }
    constexpr uint8_t reference[] = {0, 1};
    assert(attr_handle == 3 || attr_handle == 5 || attr_handle == 7 || (attr_handle == 13 && fake::database_hash) ||
           (attr_handle == 17 && fake::battery != fake::Battery::None) ||
           ((attr_handle == 23 || attr_handle == 27) && fake::long_reports));
    os_mbuf mbuf{reference, sizeof(reference)};
    if (attr_handle == 3) mbuf = {fake::report_map, sizeof(fake::report_map)};
    if (attr_handle == 23) mbuf = {fake::long_report_map, sizeof(fake::long_report_map)};
    if (attr_handle == 13) {
        ++fake::hash_reads;
        if (fake::disconnect_on_hash_read) {
            fake::disconnect_on_hash_read = false;
            fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_REM_USER_CONN_TERM), entry->device);
            return BLE_HS_ENOTCONN;
        }
        mbuf = {fake::hash, sizeof(fake::hash)};
    }
    if (attr_handle == 17) mbuf = {&fake::battery_level, 1};
    ble_gatt_attr attr{attr_handle, 0, &mbuf};
    const ble_gatt_error success{}, done{BLE_HS_EDONE, 0};
    callback(handle, &success, &attr, token);
    callback(handle, &done, nullptr, token); return 0;
}
int ble_gattc_write_flat(uint16_t handle, uint16_t attr, const void *value, uint16_t length,
                        ble_gatt_attr_fn *callback, void *token) {
    const auto *entry = fake::request(handle);
    if (!entry) return BLE_HS_ENOTCONN;
    assert((attr == 6 || (attr == 26 && fake::long_reports) ||
            (attr == 18 && fake::battery == fake::Battery::Notified)) && length == 2 &&
           static_cast<const uint8_t *>(value)[0] == 1);
    ++fake::ccc_writes;
    fake::subscribed_mtus.push_back(entry->mtu);
    const ble_gatt_error success{};
    callback(handle, &success, nullptr, token); return 0;
}
int ble_gattc_write_no_rsp_flat(uint16_t, uint16_t, const void *, uint16_t) { return 0; }
int ble_gattc_exchange_mtu(uint16_t handle, ble_gatt_mtu_fn *callback, void *token) {
    auto *entry = fake::conn(handle);
    if (!entry) return BLE_HS_ENOTCONN;
    ++fake::mtu_requests;
    if (std::exchange(entry->mtu_asked, true)) return BLE_HS_EALREADY; // Once per link.
    if (fake::key_during_mtu_request) fake::notify(5, {0x01}, entry->device);
    if (fake::mtu_answer == fake::MtuAnswer::None) return 0;
    const bool granted = fake::mtu_answer == fake::MtuAnswer::Granted;
    if (granted) entry->mtu = 247;
    const ble_gatt_error result{uint16_t(granted ? 0 : BLE_HS_ATT_ERR(6)), 0};
    callback(handle, &result, granted ? 247 : 0, token); return 0;
}
} // extern "C"

int main(int argc, char **argv) {
    assert(argc == 2);
    const std::string scenario = argv[1];
    const bool unpaired = scenario == "pairing" || scenario == "pairing-cleanup-privacy" ||
        scenario == "pairing-cleanup-privacy-error" || scenario == "pairing-disconnected-privacy" ||
        scenario == "pairing-disconnected-before-security" || scenario == "pairing-resolved-identity-error" ||
        scenario == "pairing-resolved-random-error" || scenario == "pairing-cleanup-retry" ||
        scenario.rfind("pairing-retry", 0) == 0 || scenario.rfind("stop-pairing", 0) == 0 ||
        scenario.rfind("pairing-remote-asks-first", 0) == 0 || scenario.rfind("pairing-key-refused", 0) == 0 ||
        scenario == "pairing-stale-result-late" || scenario == "pairing-failure-late-keys" || scenario == "pairing-mid-turn" ||
        scenario == "pairing-while-paused" || scenario == "unsaved-bond-alone" ||
        scenario == "earlier-firmware-bond" || scenario == "short-reports" || scenario.rfind("long-reports", 0) == 0;
    const bool two = scenario == "two-remotes" || scenario == "remote-keeps-index" || scenario == "unpair-one-keeps-other" ||
        scenario == "unpair-first-order" || scenario == "unpair-beside-sleeping" || scenario == "pairing-full" ||
        scenario.rfind("unpair-during-setup", 0) == 0 ||
        scenario == "remote-backoff" || scenario.rfind("key-refused-beside-other", 0) == 0 ||
        scenario == "key-gone" || scenario == "remote-renews-key" || scenario == "key-store-full-pair-again" ||
        scenario == "saved-bonds-at-start";
    if (scenario == "pairing-resolved-random-error") fake::peer.type = 1;
    if (scenario == "saved-bonds-at-start") fake::devices[1].address.type = 1;
    if (two) fake::save({{0, "First remote"}, {1, "Second remote"}});
    else if (scenario == "restart-order") fake::save({{1, "Second remote"}, {0, "First remote"}});
    else if (!unpaired) fake::save({{0, ""}});
    if (scenario == "earlier-firmware-bond") {
        // A single-remote firmware's saved peer and layout, and a bond the
        // remote has since discarded.
        fake::nvs["peer"] = std::vector<uint8_t>(sizeof(ble_addr_t), 1);
        fake::nvs["layout"] = {1};
        fake::host_bond = fake::controller_irk = fake::devices[0].forgot_bond = true;
    }
    if (scenario.rfind("unsaved-bond", 0) == 0) {
        // Amity restarted after a remote had stored its keys and before it was
        // saved. A second one left only its own half of a key.
        fake::devices[1].host_bond = fake::devices[1].controller_irk = true;
        fake::leftovers = {{{1, {1, 9, 9, 9, 9, 0xc9}}, false}};
        fake::advertising = scenario == "unsaved-bond-advertising";
    }
    if (scenario == "saved-list-open-error") fake::nvs_open_error = ESP_ERR_TIMEOUT;
    if (scenario == "saved-list-read-error") fake::remotes_read_error = ESP_FAIL;
    if (scenario == "saved-list-unknown-format") fake::nvs["remotes"] = {99, 1, 2, 3};
    ble_hs_cfg.store_write_cb = fake::nimble_store_write;
    ble_hs_cfg.store_status_cb = fake::matter_store_status;
    assert(ble_remote_start(nullptr, nullptr) == ESP_OK);

    if(scenario=="pairing-disconnected-before-security") {
        fake::immediate_connect=true;fake::disconnect_after_connect=true;
        open_peer(fake::peer);
        const auto status=fake::status();
        assert(!status.connecting && !status.count && status.last_error==BLE_HS_ENOTCONN);
        assert(!fake::security_calls && !fake::discovery_calls && !fake::saved_device(0));
    }else if(scenario=="pairing-disconnected-privacy") {
        fake::immediate_connect=true;fake::disconnect_during_discovery=true;
        open_peer(fake::peer);
        assert(fake::security_calls==1 && fake::discovery_calls==1);
        assert(fake::status().last_error==BLE_HS_ENOTCONN && !fake::status().count);
        assert(fake::privacy_removals.size()==1 && fake::removed_bonds==1);
        assert(!fake::controller_irk && !fake::host_bond && !fake::saved_device(0));
        assert(fake::terminations.empty()); // The peer has already disconnected.
    }else if(scenario=="pairing-resolved-identity-error" || scenario=="pairing-resolved-random-error") {
        // Scan reports can use identity types before a connection descriptor exists.
        auto resolved=fake::peer;resolved.type+=2;
        fake::connect_error=BLE_HS_EBUSY;
        open_peer(resolved);
        assert(fake::status().last_error==BLE_HS_EBUSY);
        assert(fake::privacy_removals.size()==1 && fake::privacy_removals[0].type==fake::peer.type);
        assert(fake::removed_bonds==1 && fake::bond_removals[0].type==fake::peer.type);
    }else if(scenario=="unpair-privacy") {
        assert(fake::unpair()==ESP_OK);fake::run_steps(1);
        assert(!fake::controller_irk && !fake::host_bond && !fake::saved_device(0));
        assert(fake::privacy_removals.size()==1 && fake::removed_bonds==1);
        assert(!fake::status().count && !fake::status().last_error);
        // Repeating a completed UI Unpair finds no paired remote to revoke.
        assert(fake::unpair()==ESP_ERR_NOT_FOUND);fake::run_steps(1);
        assert(fake::privacy_removals.size()==1 && fake::removed_bonds==1);
        assert(!fake::status().last_error);
    }else if(scenario=="unpair-privacy-cancel") {
        fake::run_steps(1);assert(fake::connecting);
        assert(fake::unpair()==ESP_OK);fake::run_steps(1);
        assert(fake::privacy_removals.empty() && !fake::removed_bonds && fake::saved_device(0));
        assert(fake::remote().unpairing && fake::unpair()==ESP_ERR_INVALID_STATE);
        fake::complete_connect(BLE_HS_EPREEMPTED);fake::run_steps(1);
        assert(fake::privacy_removals.size()==1 && fake::removed_bonds==1);
        assert(!fake::controller_irk && !fake::host_bond && !fake::saved_device(0));
        assert(!fake::status().count && !fake::status().last_error);
    }else if(scenario=="unpair-privacy-error") {
        fake::privacy_remove_error=77;
        assert(fake::unpair()==ESP_OK);fake::run_steps(1);
        assert(fake::controller_irk && fake::host_bond && !fake::removed_bonds);
        assert(fake::status().last_error==77 && !fake::status().count && !fake::saved_device(0));
        // The first turn looks for bonds of no saved remote too, and tried it again.
        assert(fake::privacy_removals.size()==2);
        fake::privacy_remove_error=0;
        assert(ble_remote_start_pairing(20)==ESP_OK);fake::run_steps(1);
        assert(fake::privacy_removals.size()==3 && fake::removed_bonds==1);
        assert(!fake::controller_irk && !fake::host_bond && !fake::status().last_error);
        assert(fake::status().pairing && fake::status().scanning && fake::scans==1);
    }else if(scenario=="unpair-privacy-connected") {
        fake::run_steps(1);fake::complete_connect();fake::run_steps(1);
        assert(fake::remote().connected);
        assert(fake::unpair()==ESP_OK);fake::run_steps(1);
        assert(fake::terminations.size()==1 && fake::privacy_removals.size()==1);
        assert(!fake::controller_irk && !fake::host_bond && fake::remote().unpairing);
        // Its bond and saved entry are gone while its link closes: no longer paired.
        assert(fake::unpair()==ESP_ERR_NOT_FOUND);
        fake::disconnect();fake::run_steps(1);
        assert(!fake::status().count);
    }else if(scenario=="unpair-during-setup" || scenario=="unpair-during-setup-connected") {
        // The radio is given to Matter setup, which advertises.
        const bool connected=scenario=="unpair-during-setup-connected";
        fake::run_steps(1);
        if(connected){fake::complete_connect();fake::run_steps(1);assert(fake::remote().connected);}
        fake::nvs[fake::layout_key(0)]={1};
        assert(ble_remote_pause_background(true)==ESP_ERR_TIMEOUT);
        fake::complete_connect(BLE_HS_EPREEMPTED);
        fake::advertising=true;
        assert(fake::unpair()==ESP_OK);fake::run_steps(1);
        // The remote is gone at once, and a restart now finds nothing of it.
        assert(!fake::host_bond && !fake::saved_device(0) && fake::layout().empty());
        assert(fake::status().count==(connected?2:1) && !fake::status().last_error);
        // The controller has its copy of the key until setup has ended. The
        // page shows no failure, and the controller is not asked meanwhile.
        fake::run_steps(600);
        assert(fake::controller_irk && fake::privacy_removals.size()==1 && !fake::status().last_error);
        assert(fake::warnings.empty());
        if(connected)assert(fake::remote(0).unpairing);
        fake::advertising=false;
        assert(ble_remote_pause_background(false)==ESP_OK);
        const auto connects=fake::connects.size();
        fake::run_steps(1);
        assert(!fake::controller_irk && fake::privacy_removals.size()==2 && !fake::status().last_error);
        assert(fake::connects.size()==connects+1); // The other remote is listened for again.
        if(connected)fake::disconnect();
        fake::run_steps(3);
        assert(fake::privacy_removals.size()==2 && fake::warnings.empty() && !fake::status().last_error);
        assert(fake::status().count==1 && fake::is(fake::remote(),1) && fake::devices[1].host_bond && fake::devices[1].controller_irk);
    }else if(scenario=="unpair-no-privacy") {
        assert(!MYNEWT_VAL(BLE_HS_PVCY));
        assert(fake::unpair()==ESP_OK);fake::run_steps(1);
        assert(fake::privacy_removals.empty() && fake::removed_bonds==1 && !fake::host_bond);
        assert(!fake::status().last_error && !fake::status().count);
    }else if(scenario=="pairing-cleanup-privacy" || scenario=="pairing-cleanup-privacy-error") {
        fake::immediate_connect=true;fake::discovery_error=BLE_HS_ENOTSUP;
        if(scenario=="pairing-cleanup-privacy-error")fake::privacy_remove_error=77;
        open_peer(fake::peer);
        assert(fake::status().last_error==BLE_HS_ENOTSUP);
        assert(fake::privacy_removals.size()==1 && fake::terminations.size()==1);
        if(fake::privacy_remove_error) {
            assert(fake::controller_irk && fake::host_bond && !fake::removed_bonds);
            fake::disconnect();fake::run_steps(1);
            // The next Pair removes the bond before it searches.
            fake::privacy_remove_error=0;
            assert(ble_remote_start_pairing(20)==ESP_OK);fake::run_steps(1);
            assert(!fake::controller_irk && !fake::host_bond && !fake::status().last_error && fake::status().scanning);
        } else assert(!fake::controller_irk && !fake::host_bond && fake::removed_bonds==1);
    }else if (scenario == "absence") {
        fake::run_steps(1);
        const auto remote = fake::remote();
        assert(remote.waiting && !remote.connecting && !remote.connected && !remote.last_error);
        assert(fake::connects.size() == 1 && fake::connects[0].duration == BLE_HS_FOREVER);
        const auto &attempt = fake::connects[0];
        // The controller connects to whichever listed remote advertises first.
        assert(attempt.accept_list && attempt.listed.size() == 1 && fake::same(attempt.listed[0], fake::peer));
        assert(attempt.custom_params && attempt.params.scan_itvl == 0x80);
        assert(attempt.params.scan_window == attempt.params.scan_itvl);
        assert(attempt.params.itvl_min && attempt.params.itvl_max >= attempt.params.itvl_min);
        assert(attempt.params.supervision_timeout);
        fake::run_steps(1200); // Ten minutes of absence must remain one initiator.
        assert(fake::connects.size() == 1 && fake::accept_list_sets == 1 && !fake::blocking_waits && fake::warnings.empty());
        assert(fake::remote().waiting && !fake::remote().last_error);
    } else if (scenario == "success") {
        fake::run_steps(1);
        fake::complete_connect();
        assert(!fake::remote().waiting && fake::remote().connecting);
        assert(!fake::security_calls && !fake::discovery_calls); // Setup belongs to the worker.
        const auto completion_time = fake::now;
        fake::run_steps(1);
        assert(fake::now == completion_time); // Completion wakes the worker promptly.
        const auto remote = fake::remote();
        assert(remote.connected && !remote.waiting && !remote.connecting && !remote.last_error);
        assert(fake::security_calls == 1 && fake::discovery_calls == 1);
        assert(!fake::persisted && fake::saved_device(0)); // A reconnect leaves the saved remotes alone.
        fake::run_steps(60);
        assert(fake::connects.size() == 1 && fake::warnings.empty());
        fake::disconnect();
        const auto lost_time = fake::now;
        fake::run_steps(1);
        assert(fake::now == lost_time); // Link loss wakes the worker promptly.
        assert(fake::connects.size() == 2 && fake::remote().waiting && !fake::remote().last_error);
    } else if (scenario == "unpair-delete-error") {
        fake::run_steps(1);fake::bond_delete_error=77;
        assert(fake::unpair()==ESP_OK);fake::run_steps(1);
        assert(!fake::status().last_error && !fake::removed_bonds && fake::controller_irk);
        fake::complete_connect(BLE_HS_EPREEMPTED);fake::run_steps(1);
        assert(!fake::status().count&&!fake::saved_device(0)&&fake::status().last_error==77);
        assert(!fake::controller_irk && fake::host_bond);
        assert(fake::removed_bonds==1);
        fake::bond_delete_error=0;assert(ble_remote_start_pairing(20)==ESP_OK);fake::run_steps(1);
        assert(fake::removed_bonds==2&&!fake::status().last_error&&fake::status().pairing&&!fake::status().count);
        assert(!fake::host_bond && fake::privacy_removals.size()==2);
    } else if (scenario == "unpair-storage-error") {
        fake::remotes_error=ESP_ERR_TIMEOUT;
        assert(fake::unpair()==ESP_OK);fake::run_steps(1);
        assert(!fake::status().count&&fake::status().last_error==ESP_ERR_TIMEOUT&&fake::saved_device(0));
        assert(fake::removed_bonds==1);
        // The next Pair saves the remaining remotes before it searches.
        fake::remotes_error=0;
        assert(ble_remote_start_pairing(20)==ESP_OK);fake::run_steps(1);
        assert(fake::removed_bonds==1&&!fake::saved_device(0)&&!fake::status().last_error&&fake::status().scanning);
    } else if (scenario == "unpair") {
        fake::run_steps(1);
        const auto stale = fake::connects.back();
        assert(fake::unpair() == ESP_OK);
        fake::run_steps(1);
        assert(fake::cancellations >= 1 && fake::remote().unpairing && !fake::remote().waiting);
        assert(fake::saved_device(0) && !fake::removed_bonds && fake::privacy_removals.empty());
        fake::complete_connect(0, stale, 77);
        assert(fake::terminations.size() == 1 && fake::terminations.back() == 77);
        fake::run_steps(60);
        assert(fake::connects.size() == 1 && !fake::security_calls && !fake::persisted);
        assert(!fake::saved_device(0) && fake::removed_bonds == 1 && !fake::controller_irk && !fake::status().count);
    } else if (scenario == "unpair-pairing") {
        fake::run_steps(1);
        const auto stale = fake::connects.back();
        assert(fake::unpair() == ESP_OK);
        assert(ble_remote_start_pairing(20) == ESP_ERR_INVALID_STATE);
        fake::run_steps(1);
        fake::complete_connect(BLE_HS_EPREEMPTED);
        fake::run_steps(1);
        assert(!fake::status().count);
        assert(ble_remote_start_pairing(20) == ESP_OK);
        fake::run_steps(1);
        assert(fake::scans == 1 && fake::status().pairing && fake::status().scanning);
        // Allowing a new search must not revive the cancelled saved-peer attempt.
        fake::complete_connect(0, stale, 77);
        assert(fake::terminations.size() == 1 && fake::terminations.back() == 77);
        fake::disconnect();
        fake::run_steps(10);
        assert(!fake::status().count && !fake::status().connecting);
        assert(!fake::security_calls && !fake::discovery_calls && !fake::persisted);
        assert(fake::connects.size() == 1 && fake::status().pairing);
    } else if (scenario == "unpair-cancel-error") {
        fake::run_steps(1);
        fake::cancel_error = BLE_HS_EBUSY;
        assert(fake::unpair() == ESP_OK);
        fake::run_steps(1);
        assert(fake::remote().unpairing && fake::saved_device(0));
        assert(fake::cancellations == 1);
        fake::cancel_error = 0;
        fake::run_steps(10);
        assert(fake::cancellations == 2 && fake::remote().unpairing);
        fake::complete_connect(BLE_HS_EPREEMPTED);
        fake::run_steps(1);
        assert(!fake::status().count && fake::connects.size() == 1);
        assert(!fake::saved_device(0) && !fake::controller_irk && fake::removed_bonds==1);
    } else if (scenario == "unpair-before-completion") {
        fake::run_steps(1);
        assert(fake::unpair() == ESP_OK);
        fake::complete_connect(); // Event races with accepted Unpair, before worker cleanup.
        assert(fake::terminations.size() == 1);
        fake::run_steps(60);
        assert(fake::connects.size() == 1 && !fake::security_calls && !fake::persisted);
        assert(!fake::status().count && !fake::saved_device(0));
    } else if (scenario == "connect-error") {
        fake::connect_error = BLE_HS_EBUSY;
        fake::run_steps(1);
        assert(fake::connects.size() == 1 && fake::remote().last_error == BLE_HS_EBUSY);
        assert(!fake::remote().waiting && !fake::remote().connecting);
        // The first failure is retried on the worker's next turn, the second
        // after a tenth of a second.
        fake::run_steps(2);
        assert(fake::connects.size() == 3 && fake::connects[1].at - fake::connects[0].at == 500000);
        assert(fake::connects[2].at - fake::connects[1].at == 100000);
        fake::connect_error = 0;
        fake::run_steps(1);
        assert(fake::connects.size() == 4 && fake::remote().waiting && !fake::remote().last_error);
    } else if (scenario == "async-error") {
        fake::run_steps(1);
        fake::complete_connect(BLE_HS_EAUTHEN);
        fake::run_steps(1); // The first failure is retried at once.
        assert(fake::connects.size() == 2 && fake::remote().waiting);
        assert(!fake::security_calls && !fake::discovery_calls);
        fake::complete_connect(BLE_HS_EAUTHEN);
        fake::run_steps(1);
        assert(fake::connects.size() == 2 && fake::remote().last_error == BLE_HS_EAUTHEN && !fake::remote().waiting);
        fake::run_steps(1);
        assert(fake::connects.size() == 3 && fake::remote().waiting);
    } else if (scenario == "reconnect-backoff") {
        fake::connect_error = BLE_HS_EBUSY;
        fake::run_steps(80); // Eighty worker turns of refused attempts.
        // The first retry waits for the worker's next half-second turn; later
        // ones wait 0.1, 0.2, 0.4, 0.8, 1.6 and 3.2 s, then 5 s.
        const std::vector<int64_t> expected{500000, 100000, 200000, 400000, 800000, 1600000, 3200000, 5000000};
        assert(fake::connects.size() > expected.size());
        for (size_t i = 1; i < fake::connects.size(); ++i) {
            const auto gap = fake::connects[i].at - fake::connects[i - 1].at;
            assert(gap == (i <= expected.size() ? expected[i - 1] : 5000000));
        }
        // A link resets the backoff, so its next failure is retried at once.
        fake::connect_error = 0;
        fake::run_steps(12);
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::remote().connected);
        const auto attempts = fake::connects.size();
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_MIC));
        fake::run_steps(1);
        assert(fake::connects.size() == attempts + 1 && fake::remote().waiting);
    } else if (scenario == "discovery-error") {
        fake::discovery_error = BLE_HS_ENOTSUP;
        fake::run_steps(1);
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::security_calls == 1 && fake::discovery_calls == 1);
        assert(fake::remote().last_error == BLE_HS_ENOTSUP && !fake::remote().connected);
        assert(fake::terminations.size() == 1 && fake::warnings.size() == 1);
        fake::disconnect();
        assert(fake::remote().last_error == BLE_HS_ENOTSUP); // Cleanup must preserve setup error.
        fake::discovery_error = 0;
        fake::run_steps(1); // The first failure is retried once the link is gone.
        assert(fake::remote().waiting && fake::connects.size() == 2);
    } else if (scenario == "disconnect-before-setup") {
        fake::run_steps(1);
        fake::complete_connect();
        fake::disconnect();
        fake::run_steps(1);
        assert(!fake::security_calls && !fake::discovery_calls);
        assert(fake::remote().waiting && fake::connects.size() == 2);
    } else if (scenario == "unreported-link-lost") {
        fake::run_steps(1);
        fake::lose_unreported_link(BLE_HS_HCI_ERR(BLE_ERR_CONN_ESTABLISHMENT));
        assert(!fake::warnings.empty() && fake::warnings[0].find("failed to establish") != std::string::npos);
        fake::run_steps(1);
        // The ended attempt does not leave the remote unattended: it is retried at once.
        assert(fake::connects.size() == 2 && fake::remote().waiting && !fake::security_calls);
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::remote().connected);
    } else if (scenario == "host-reset") {
        fake::run_steps(1);
        fake::synced = false;
        fake::connecting = false; // Host reset discards controller procedures.
        fake::run_steps(1);
        assert(!fake::status().ready && !fake::remote().waiting);
        fake::synced = true;
        fake::run_steps(1);
        assert(fake::status().ready && fake::remote().waiting && fake::connects.size() == 2);
    } else if (scenario == "stop-pairing-search") {
        fake::run_steps(1);
        assert(ble_remote_start_pairing(20) == ESP_OK);
        fake::run_steps(1);
        assert(fake::scans == 1 && fake::scanning && fake::status().pairing && fake::status().scanning);
        assert(ble_remote_stop_pairing() == ESP_OK);
        assert(!fake::scanning && !fake::status().pairing && !fake::status().scanning && !fake::status().last_error);
        fake::run_steps(60); // The search deadline passes without a timeout error or another scan.
        assert(fake::scans == 1 && !fake::status().pairing && !fake::status().last_error && fake::connects.empty());
        assert(ble_remote_stop_pairing() == ESP_OK); // Nothing left to stop.
        assert(ble_remote_start_pairing(20) == ESP_OK);
        fake::run_steps(1);
        assert(fake::scans == 2 && fake::status().pairing && fake::status().scanning);
    } else if (scenario == "pairing-while-paused") {
        // Another setup has only just returned the radio. Pair is refused
        // rather than accepted without a search.
        assert(ble_remote_pause_background(true) == ESP_OK);
        assert(ble_remote_start_pairing(20) == ESP_ERR_INVALID_STATE);
        fake::run_steps(1);
        assert(!fake::scans && !fake::status().pairing && !fake::status().scanning);
        assert(ble_remote_pause_background(false) == ESP_OK);
        fake::start_search();
    } else if (scenario == "stop-pairing-unstarted") {
        // Stop comes while the worker is still busy and has not begun the
        // search. It never begins, and the next Pair is a search of its own.
        assert(ble_remote_start_pairing(20) == ESP_OK);
        assert(ble_remote_stop_pairing() == ESP_OK);
        assert(ble_remote_pause_background(false) == ESP_OK); // Radio control resumes once idle.
        fake::run_steps(60);
        assert(!fake::scans && !fake::status().scanning && !fake::status().pairing && !fake::status().last_error);
        fake::immediate_connect = true;
        fake::start_search();
        fake::advertise();
        fake::run_steps(1);
        assert(fake::scans == 1 && fake::remote().connected && !fake::status().pairing);
    } else if (scenario == "stop-pairing-pair-again") {
        // Pair, Stop and Pair, all before the worker is free again. One search
        // begins then, and lasts its full time.
        assert(ble_remote_start_pairing(20) == ESP_OK);
        assert(ble_remote_stop_pairing() == ESP_OK);
        assert(ble_remote_pause_background(false) == ESP_OK); // Radio control resumes once idle.
        assert(ble_remote_start_pairing(20) == ESP_OK);
        fake::now += 25000000;
        const auto free = fake::now;
        fake::run_steps(38);
        assert(fake::scans == 1 && fake::scanning && fake::status().pairing && !fake::status().last_error);
        fake::immediate_connect = true;
        fake::advertise();
        fake::run_steps(1);
        assert(fake::now - free >= 18000000 && fake::remote().connected && !fake::status().pairing);
    } else if (scenario == "pairing-mid-turn") {
        // Pair arrives after the worker received for this turn. Neither an
        // unset end of the search nor the previous search's end applies to it.
        fake::immediate_connect = true;
        for (const int device : {0, 1}) {
            fake::pair_mid_turn = true;
            fake::run_steps(1);
            assert(!fake::pair_mid_turn && fake::status().pairing && fake::status().scanning && !fake::status().last_error);
            fake::run_steps(1);
            assert(fake::scanning);
            fake::advertise(device);
            fake::run_steps(1);
            assert(fake::remote(device).connected && !fake::status().pairing && !fake::status().last_error);
            fake::now += 60000000;
        }
    } else if (scenario == "stop-pairing-connect") {
        fake::stop_during_connect = true;
        open_peer(fake::peer);
        assert(fake::connects.size() == 1 && fake::cancellations >= 1);
        assert(!fake::status().connecting && !fake::status().count && !fake::status().last_error);
        assert(!fake::security_calls && !fake::persisted);
        fake::complete_connect(BLE_HS_EPREEMPTED);
        fake::run_steps(10);
        assert(fake::connects.size() == 1 && !fake::status().connecting && !fake::status().count);
        assert(!fake::status().last_error && !fake::persisted);
    } else if (scenario == "stop-pairing-security") {
        fake::immediate_connect = true;
        fake::stop_during_security = true;
        open_peer(fake::peer);
        assert(fake::security_calls == 1 && !fake::discovery_calls && !fake::persisted);
        assert(!fake::status().connecting && !fake::status().count);
        assert(!fake::status().last_error); // A stopped setup is not reported as a failure.
        assert(!fake::host_bond && fake::removed_bonds == 1); // The half-made bond is not kept.
        fake::disconnect();
        fake::run_steps(10);
        assert(fake::connects.size() == 1 && !fake::status().count && !fake::status().last_error && !fake::persisted);
    } else if (scenario == "stop-pairing-closing-reasons") {
        // The remote ends the link of a stopped pairing itself, or the link
        // fails, before Amity's own disconnect. The page reports no failure.
        fake::immediate_connect = fake::stop_before_keys = true;
        for (const int reason : {BLE_ERR_AUTH_FAIL, BLE_ERR_RD_CONN_TERM_PWROFF, BLE_ERR_CONN_TERM_MIC}) {
            fake::start_search();
            fake::advertise();
            fake::run_steps(1);
            assert(!fake::status().pairing && !fake::status().connecting && !fake::status().last_error);
            fake::disconnect(BLE_HS_HCI_ERR(reason));
            fake::run_steps(2);
            assert(!fake::status().last_error && !fake::status().link_failed && !fake::status().scanning);
        }
        // Without Stop, the same end of the link is a failure, and its reason is reported.
        fake::lost_links = {{fake::Loss::AfterReport, BLE_HS_HCI_ERR(BLE_ERR_AUTH_FAIL)}};
        fake::start_search();
        fake::advertise();
        fake::run_steps(1);
        assert(fake::conns.empty() && fake::status().last_error == BLE_HS_HCI_ERR(BLE_ERR_AUTH_FAIL));
    } else if (scenario == "saved-list-open-error" || scenario == "saved-list-read-error") {
        // The list of saved remotes could not be read. That is not an empty
        // list: nothing may be saved over it or removed for it.
        const auto list = fake::nvs["remotes"];
        const auto unchanged = [&] {
            return fake::nvs["remotes"] == list && fake::host_bond && fake::controller_irk && !fake::removed_bonds && !fake::persisted;
        };
        assert(!fake::status().count && fake::warnings.size() == 1);
        assert(fake::warnings[0].find("Reading the saved remotes failed") != std::string::npos);
        fake::run_steps(60);
        assert(unchanged() && fake::connects.empty());
        assert(ble_remote_start_pairing(20) == ESP_ERR_INVALID_STATE);
        assert(fake::unpair() == ESP_ERR_NOT_FOUND);
        fake::run_steps(60);
        assert(unchanged() && !fake::scans && !fake::status().pairing && !fake::status().scanning);
        // Another Pair reads it again. The remote is back, and another is paired beside it.
        fake::nvs_open_error = fake::remotes_read_error = 0;
        fake::immediate_connect = true;
        fake::start_search();
        assert(fake::status().count == 1 && fake::is(fake::remote(), 0) && unchanged());
        fake::advertise(1);
        fake::run_steps(1);
        assert(fake::saved().size() == 2 && fake::saved_device(0) && fake::saved_device(1) && fake::remote(1).connected);
        fake::complete_connect(0, 0);
        fake::run_steps(1);
        assert(fake::remote(0).connected && !fake::remote(0).last_error && !fake::removed_bonds);
    } else if (scenario == "saved-list-unknown-format") {
        // The list was read, but this firmware can never use it. It stays as it
        // is, with the remotes' keys, until a remote has been paired.
        const auto list = fake::nvs["remotes"];
        assert(!fake::status().count && fake::warnings.size() == 1);
        assert(fake::warnings[0].find("The saved remotes have an unknown format") != std::string::npos);
        fake::run_steps(60);
        assert(fake::nvs["remotes"] == list && fake::host_bond && !fake::removed_bonds && fake::connects.empty());
        fake::immediate_connect = true;
        fake::start_search();
        assert(fake::nvs["remotes"] == list);
        fake::advertise();
        fake::run_steps(1);
        assert(fake::remote().connected && fake::saved().size() == 1 && fake::saved_device(0) && fake::stored_keys == 1);
    } else if (scenario == "unsaved-bond" || scenario == "unsaved-bond-alone" || scenario == "unsaved-bond-advertising") {
        // Such bonds go before Amity listens for its remotes, once nothing
        // advertises. A saved remote keeps its own.
        const bool alone = scenario == "unsaved-bond-alone";
        if (fake::advertising) {
            fake::run_steps(60);
            assert(fake::devices[1].host_bond && !fake::leftovers.empty() && fake::privacy_removals.empty());
            fake::advertising = false;
        }
        fake::run_steps(1);
        assert(!fake::devices[1].host_bond && !fake::devices[1].controller_irk && fake::leftovers.empty());
        assert(fake::removed_bonds == 2 && !fake::persisted && !fake::status().last_error);
        assert(fake::host_bond == !alone && fake::controller_irk == !alone && fake::connects.size() == !alone);
        fake::run_steps(60);
        assert(fake::removed_bonds == 2 && fake::status().count == !alone);
        if (!alone) {
            fake::complete_connect();
            fake::run_steps(1);
            assert(fake::remote().connected && !fake::remote().last_error && !fake::stored_keys);
        }
    } else if (scenario == "saved-bonds-at-start") {
        // Saved remotes keep their bonds, whatever kind of address they have.
        fake::run_steps(60);
        assert(!fake::removed_bonds && fake::privacy_removals.empty() && fake::devices[0].host_bond && fake::devices[1].host_bond);
        assert(fake::connects.size() == 1 && fake::connects[0].listed.size() == 2);
        fake::complete_connect(0, 1);
        fake::run_steps(1);
        assert(fake::remote(1).connected && !fake::remote(1).last_error && !fake::stored_keys);
    } else if (scenario == "saved-layout") {
        fake::database_hash = true;
        fake::record_keys();
        fake::run_steps(1);
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::remote().connected && fake::discovery_calls == 1 && fake::layouts_saved == 1);
        const auto layout = fake::saved_layout();
        assert(layout.validators.size() == 1 && layout.validators[0].handle == 13);
        assert(layout.validators[0].value == std::vector<uint8_t>(fake::hash, fake::hash + sizeof(fake::hash)));
        assert(layout.maps.size() == 1 && layout.reports.size() == 1 && layout.reports[0].ccc == 6);
        const auto hash_reads = fake::hash_reads, ccc_writes = fake::ccc_writes;
        // A dropped link is a warning with its remote, its reason and the last signal strength.
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_SPVN_TMO));
        assert(fake::warnings.size() == 1 && fake::warnings[0].find("supervision timeout") != std::string::npos);
        assert(fake::warnings[0].find("-61 dBm") != std::string::npos);
        assert(fake::warnings[0].find("Remote 0 (06:05:04:03:02:01)") == 0);
        fake::run_steps(1);
        assert(fake::connects.size() == 2 && fake::remote().waiting);
        fake::complete_connect();
        fake::run_steps(1);
        // The reconnect reads only the hash, then repeats the subscription.
        assert(fake::remote().connected && fake::security_calls == 2 && fake::discovery_calls == 1);
        assert(fake::hash_reads == hash_reads + 1 && fake::ccc_writes == ccc_writes + 1 && fake::layouts_saved == 1);
        fake::notify(5, {0x01});
        fake::notify(5, {0x00});
        assert(fake::positive_keys == 1 && fake::key_releases == 1 && fake::warnings.size() == 1);
        // Unpair forgets the layout together with the remote.
        assert(fake::unpair() == ESP_OK);
        fake::run_steps(1);
        assert(fake::layout().empty() && !fake::saved_device(0));
    } else if (scenario == "disconnect-held-key") {
        fake::record_keys();
        fake::run_steps(1);
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::remote().connected);
        fake::notify(5, {0x01});
        assert(fake::positive_keys == 1);
        // Link loss cancels the held key through the disconnect callback alone.
        fake::disconnect();
        assert(fake::disconnects == 1 && fake::key_releases == 0);
        assert(fake::events.back() == std::make_tuple(uint8_t(0), uint16_t(0xffff), false));
        fake::run_steps(1);
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::remote().connected);
        fake::notify(5, {0x01}); // Still held after reconnecting: a new press.
        assert(fake::positive_keys == 2 && fake::key_releases == 0);
    } else if (scenario.rfind("idle-link", 0) == 0) {
        // Amity asks a connected remote for something at least every 28 s, so
        // that the remote's controller never has to, which delays its reports.
        if (scenario == "idle-link-battery-read") fake::battery = fake::Battery::ReadOnly;
        else if (scenario == "idle-link-battery-notified") fake::battery = fake::Battery::Notified;
        fake::record_keys();
        fake::run_steps(1);
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::remote().connected && fake::positive_keys == 0);
        assert(fake::remote().battery_percent == (fake::battery == fake::Battery::None ? -1 : 100));
        if (fake::battery == fake::Battery::Notified) fake::notify(17, {80});
        fake::battery_level = 60;
        const auto start = fake::now;
        const auto lines = fake::log_lines();
        fake::key_during_read = true;
        fake::run_steps(400);
        assert(fake::now >= start + 180000000);
        const auto *link = fake::conn_of(0);
        assert(link && std::max(link->longest_silence, fake::now - link->requested_at) <= 28000000);
        assert(fake::positive_keys && fake::key_releases == fake::positive_keys);
        // The reads stay out of the small log, and a level that the remote
        // reports itself is never replaced.
        assert(fake::log_lines() == lines && fake::host_log_level == ESP_LOG_INFO);
        assert(fake::remote().battery_percent == (fake::battery == fake::Battery::None ? -1 :
                                                 fake::battery == fake::Battery::ReadOnly ? 60 : 80));
    } else if (scenario == "short-reports" || scenario.rfind("long-reports", 0) == 0) {
        // Only a keyboard with a report that does not fit is asked for a larger
        // MTU, before Amity subscribes to that report: when it is paired and when
        // it comes back with its saved layout.
        const bool raised = scenario == "long-reports-raised";
        fake::long_reports = scenario != "short-reports";
        fake::remotes_raise_mtu = raised;
        const unsigned reports = fake::long_reports ? 2 : 1, asked = fake::long_reports && !raised;
        const uint16_t mtu = fake::long_reports ? 247 : 23;
        const auto press = [] {
            fake::notify(5, {0x01});
            fake::notify(5, {0x00});
            if (!fake::long_reports) return;
            fake::notify(25, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0});
            fake::notify(25, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
        };
        fake::database_hash = fake::immediate_connect = true;
        fake::record_keys();
        open_peer(fake::peer);
        press();
        assert(fake::remote().connected && fake::mtu_requests == asked);
        assert(fake::positive_keys == reports && fake::key_releases == reports);
        assert(fake::subscribed_mtus.size() == reports && fake::subscribed_mtus.back() == mtu);
        fake::disconnect();
        fake::run_steps(1);
        fake::complete_connect();
        fake::run_steps(1);
        press();
        assert(fake::remote().connected && fake::discovery_calls == 1 && fake::mtu_requests == 2 * asked);
        assert(fake::positive_keys == 2 * reports && fake::key_releases == 2 * reports && fake::warnings.empty());
        assert(fake::subscribed_mtus.size() == 2 * reports && fake::subscribed_mtus[reports] == mtu);
    } else if (scenario == "mtu-refused") {
        // The keyboard keeps its link and its short reports. The first long one
        // of each link is logged.
        fake::mtu_answer = fake::MtuAnswer::Refused;
        fake::long_reports = fake::database_hash = true;
        fake::record_keys();
        for (unsigned link = 1; link <= 3; ++link) {
            fake::run_steps(1);
            fake::complete_connect();
            fake::run_steps(1);
            fake::notify(5, {0x01});
            fake::notify(5, {0x00});
            assert(fake::warnings.size() == link - 1);
            for (unsigned report = 0; report < 5; ++report)
                fake::notify(25, {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
            assert(fake::remote().connected && fake::mtu_requests == link && fake::positive_keys == link);
            assert(fake::warnings.size() == link && fake::warnings.back().find("20 bytes") != std::string::npos);
            assert(fake::warnings.back().find("28") != std::string::npos);
            fake::disconnect();
        }
        assert(fake::discovery_calls == 1 && fake::terminations.empty());
    } else if (scenario == "mtu-unanswered") {
        // The returning keyboard's short reports work before any answer, and
        // without one.
        fake::long_reports = fake::database_hash = true;
        fake::record_keys();
        fake::run_steps(1);
        fake::complete_connect();
        fake::run_steps(1);
        fake::disconnect();
        fake::run_steps(1);
        fake::mtu_answer = fake::MtuAnswer::None;
        fake::key_during_mtu_request = true;
        auto returned = fake::now;
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::mtu_requests == 2 && fake::positive_keys == 1 && fake::now <= returned + 10000000);
        fake::notify(5, {0x00});
        assert(fake::remote().connected && fake::key_releases == 1);
        assert(fake::ccc_writes == 4 && fake::terminations.empty() && fake::warnings.empty() && fake::layouts_saved == 1);
        // So do those of a keyboard that is discovered again.
        fake::disconnect();
        fake::run_steps(1);
        fake::key_during_mtu_request = false;
        fake::hash[0] ^= 0xff;
        returned = fake::now;
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::mtu_requests == 3 && fake::now <= returned + 10000000);
        fake::notify(5, {0x01});
        assert(fake::remote().connected && fake::discovery_calls == 2 && fake::positive_keys == 2);
    } else if (scenario == "changed-layout") {
        fake::database_hash = true;
        fake::run_steps(1);
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::discovery_calls == 1 && fake::layouts_saved == 1);
        fake::disconnect();
        fake::run_steps(1);
        fake::hash[0] ^= 0xff; // The remote's database changed while it was away.
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::remote().connected && fake::discovery_calls == 2 && fake::layouts_saved == 2);
        assert(fake::saved_layout().validators[0].value[0] == fake::hash[0]);
    } else if (scenario == "lost-layout-validation") {
        fake::database_hash = true;
        fake::run_steps(1);
        fake::complete_connect();
        fake::run_steps(1);
        const auto layout = fake::layout();
        fake::disconnect();
        fake::run_steps(1);
        fake::disconnect_on_hash_read = true;
        fake::complete_connect();
        fake::run_steps(1);
        // Losing the link says nothing about the layout, so it is kept.
        assert(!fake::remote().connected && fake::layout() == layout && fake::layouts_saved == 1);
    } else if (scenario == "layout-without-hash") {
        fake::run_steps(1);
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::remote().connected && fake::layout().empty());
        fake::disconnect();
        fake::run_steps(1);
        fake::complete_connect();
        fake::run_steps(1);
        // Without a way to check a saved layout, every connection discovers.
        assert(fake::remote().connected && fake::discovery_calls == 2 && fake::layout().empty() && !fake::layouts_saved);
    } else if (scenario == "pairing-cleanup-retry") {
        // The remote bonds but fails setup, and removing that bond fails too.
        fake::immediate_connect = true;
        fake::discovery_error = BLE_HS_ENOTSUP;
        fake::privacy_remove_error = 77;
        assert(ble_remote_start_pairing(20) == ESP_OK);
        fake::run_steps(1);
        fake::advertise();
        fake::run_steps(1);
        assert(fake::connects.size() == 1 && fake::discovery_calls == 1 && fake::terminations.size() == 1);
        assert(fake::host_bond && fake::controller_irk && fake::privacy_removals.size() == 1);
        fake::disconnect();
        fake::run_steps(1);
        // The search ends rather than trying other remotes with a bond left behind.
        auto status = fake::status();
        assert(!status.pairing && !status.scanning && !status.count && status.last_error == BLE_HS_ENOTSUP);
        assert(fake::scans == 1);
        // With the link closed, the removal was tried once more.
        assert(fake::privacy_removals.size() == 2 && fake::host_bond);
        fake::run_steps(60);
        assert(fake::privacy_removals.size() == 2 && fake::status().last_error == BLE_HS_ENOTSUP);
        // Pair retries the removal before any search, and reports a repeated
        // failure without starting one.
        assert(ble_remote_start_pairing(20) == ESP_OK);
        fake::run_steps(1);
        status = fake::status();
        assert(!status.pairing && !status.scanning && status.last_error == 77 && fake::scans == 1);
        assert(fake::privacy_removals.size() == 3 && fake::host_bond);
        fake::privacy_remove_error = 0;
        fake::discovery_error = 0;
        assert(ble_remote_start_pairing(20) == ESP_OK);
        fake::run_steps(1);
        assert(!fake::controller_irk && !fake::host_bond && fake::removed_bonds == 1);
        status = fake::status();
        assert(status.pairing && status.scanning && !status.last_error && fake::scans == 2);
        // The same remote pairs again without a restart.
        fake::advertise();
        fake::run_steps(1);
        assert(fake::remote().connected && fake::saved_device(0));
    } else if (scenario == "pairing-retry-establishment" || scenario == "pairing-retry-supervision") {
        // The search's only remote: its link ends before NimBLE reports it.
        const int reason = BLE_HS_HCI_ERR(scenario == "pairing-retry-establishment" ? BLE_ERR_CONN_ESTABLISHMENT
                                                                                 : BLE_ERR_CONN_SPVN_TMO);
        fake::immediate_connect = true;
        fake::lost_links = {{fake::Loss::BeforeReport, reason}};
        fake::start_search();
        fake::advertise();
        fake::run_steps(1);
        auto status = fake::status();
        assert(fake::connects.size() == 1 && !fake::security_calls && status.last_error == reason);
        assert(status.pairing && !status.connecting && fake::warnings[0].find("never reported up") != std::string::npos);
        assert(status.link_failed);
        // The search tries the remote again on its next turn, without a scan.
        fake::run_steps(1);
        status = fake::status();
        assert(fake::connects.size() == 2 && fake::connects[1].at - fake::connects[0].at == 500000);
        assert(status.count == 1 && status.remotes[0].connected && !status.pairing && !status.last_error);
        assert(fake::scans == 1 && fake::saved_device(0));
        assert(!status.link_failed);
    } else if (scenario == "pairing-retry-unencrypted") {
        // Links lost before encryption: one just after NimBLE reports it, one
        // while pairing. Neither leaves a bond.
        fake::immediate_connect = true;
        fake::lost_links = {{fake::Loss::AfterReport, BLE_HS_HCI_ERR(BLE_ERR_CONN_SPVN_TMO)},
                            {fake::Loss::DuringSecurity, BLE_HS_HCI_ERR(BLE_ERR_REM_USER_CONN_TERM)}};
        fake::start_search();
        fake::advertise();
        fake::run_steps(1);
        assert(fake::connects.size() == 1 && !fake::security_calls);
        assert(fake::status().last_error == BLE_HS_ENOTCONN && fake::status().pairing);
        assert(fake::status().link_failed);
        fake::run_steps(1);
        assert(fake::connects.size() == 2 && fake::security_calls == 1 && !fake::host_bond);
        assert(fake::status().last_error == BLE_HS_ENOTCONN && fake::status().pairing);
        assert(fake::status().link_failed);
        fake::run_steps(1);
        const auto status = fake::status();
        assert(fake::connects.size() == 3 && fake::security_calls == 2);
        assert(status.count == 1 && status.remotes[0].connected && !status.pairing && !status.last_error);
        assert(fake::saved_device(0) && !status.link_failed);
    } else if (scenario == "pairing-retry-exhausted") {
        // Three attempts in all. The last link error stands, and the remote is
        // not tried again while it keeps advertising.
        const int last = BLE_HS_HCI_ERR(BLE_ERR_CONN_SPVN_TMO);
        fake::immediate_connect = true;
        fake::lost_links = {{fake::Loss::BeforeReport, BLE_HS_HCI_ERR(BLE_ERR_CONN_ESTABLISHMENT)},
                            {fake::Loss::BeforeReport, BLE_HS_HCI_ERR(BLE_ERR_CONN_ESTABLISHMENT)},
                            {fake::Loss::BeforeReport, last},
                            {fake::Loss::BeforeReport, BLE_HS_HCI_ERR(BLE_ERR_CONN_ESTABLISHMENT)}};
        const auto deadline = fake::start_search();
        fake::advertise();
        fake::run_steps(3);
        assert(fake::connects.size() == 3 && fake::status().last_error == last && fake::retries_logged() == 2);
        fake::run_steps(1);
        assert(fake::scanning && fake::status().pairing && fake::status().last_error == last);
        fake::advertise();
        fake::run_steps(40);
        const auto status = fake::status();
        assert(fake::connects.size() == 3 && fake::now > deadline);
        assert(!status.pairing && !status.scanning && !status.count && status.last_error == last);
        assert(status.link_failed);
        // The next Pair starts without the old failure.
        assert(ble_remote_start_pairing(20) == ESP_OK);
        assert(!fake::status().last_error && !fake::status().link_failed);
    } else if (scenario == "pairing-retry-refusal") {
        // A remote that answers and refuses the bond is not tried again.
        const int refused = BLE_HS_SM_PEER_ERR(BLE_SM_ERR_PAIR_NOT_SUPP);
        fake::immediate_connect = true;
        fake::security_error = refused;
        const auto deadline = fake::start_search();
        fake::advertise();
        fake::run_steps(1);
        assert(fake::connects.size() == 1 && fake::security_calls == 1 && fake::terminations.size() == 1);
        assert(fake::status().last_error == refused && !fake::host_bond);
        assert(!fake::status().link_failed);
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL));
        fake::run_steps(1);
        assert(fake::scanning && fake::status().pairing);
        fake::advertise();
        fake::run_steps(40);
        const auto status = fake::status();
        assert(fake::connects.size() == 1 && fake::now > deadline);
        assert(!status.pairing && !status.count && status.last_error == refused);
        assert(!status.link_failed);
    } else if (scenario == "pairing-retry-deadline") {
        // A remote first seen 3 s before the search ends. Its first attempt
        // takes the full connection time; a retry ends by the deadline, and
        // none starts with less than 2 s left. The last link error stands.
        const int last = BLE_HS_HCI_ERR(BLE_ERR_CONN_SPVN_TMO);
        fake::immediate_connect = true;
        fake::lost_links = {{fake::Loss::BeforeReport, BLE_HS_HCI_ERR(BLE_ERR_CONN_ESTABLISHMENT)},
                            {fake::Loss::BeforeReport, last},
                            {fake::Loss::BeforeReport, BLE_HS_HCI_ERR(BLE_ERR_CONN_ESTABLISHMENT)}};
        const auto deadline = fake::start_search();
        fake::run_steps(34);
        assert(fake::connects.empty() && fake::status().pairing && deadline - fake::now == 3000000);
        fake::advertise();
        fake::run_steps(10);
        const auto status = fake::status();
        assert(fake::connects.size() == 2 && fake::lost_links.size() == 1 && fake::retries_logged() == 1);
        assert(deadline - fake::connects[0].at == 2500000 && fake::connects[0].duration == 10000);
        assert(deadline - fake::connects[1].at == 2000000 && fake::connects[1].duration == 2000);
        assert(fake::now > deadline && !status.pairing && !status.count && status.last_error == last);
        assert(status.link_failed);
    } else if (scenario == "pairing-retry-search-end") {
        // A link that fails 0.6 s before the search ends is not retried: the
        // remote needs 0.2 s to connect, so a retry in the 0.1 s left would
        // time out, and that timeout would replace the link error.
        const int failed = BLE_HS_HCI_ERR(BLE_ERR_CONN_ESTABLISHMENT);
        fake::immediate_connect = true;
        fake::connect_latency_ms = 200;
        fake::lost_links = {{fake::Loss::BeforeReport, failed}};
        const auto deadline = fake::start_search();
        fake::run_steps(37);
        fake::now += 400000;
        fake::advertise();
        fake::run_steps(1);
        assert(fake::connects.size() == 1 && deadline - fake::connects[0].at == 600000);
        assert(fake::status().pairing && fake::status().last_error == failed && fake::status().link_failed);
        fake::run_steps(4);
        const auto status = fake::status();
        assert(fake::connects.size() == 1 && !fake::retries_logged() && fake::now > deadline);
        assert(!status.pairing && !status.count && status.last_error == failed && status.link_failed);
    } else if (scenario == "pairing-retry-late-remote") {
        // A remote first seen 0.3 s before the search ends, which needs 0.4 s
        // to connect: its first attempt takes the full connection time.
        fake::immediate_connect = true;
        fake::connect_latency_ms = 400;
        const auto deadline = fake::start_search();
        fake::run_steps(38);
        fake::now += 200000;
        fake::advertise();
        fake::run_steps(1);
        const auto status = fake::status();
        assert(fake::connects.size() == 1 && deadline - fake::connects[0].at == 300000);
        assert(fake::connects[0].duration == 10000);
        assert(status.count == 1 && status.remotes[0].connected && !status.pairing && !status.last_error);
        assert(fake::saved_device(0));
    } else if (scenario == "pairing-retry-connect-timeout") {
        // A remote that never answers: the attempt times out without a link,
        // and the remote is not tried again.
        fake::immediate_connect = true;
        fake::connect_latency_ms = 20000;
        const auto deadline = fake::start_search();
        fake::advertise();
        fake::run_steps(1);
        assert(fake::connects.size() == 1 && fake::connects[0].duration == 10000);
        assert(fake::status().pairing && fake::status().last_error == BLE_HS_ETIMEOUT);
        fake::run_steps(1);
        assert(fake::scanning && fake::status().pairing);
        fake::advertise();
        fake::run_steps(40);
        const auto status = fake::status();
        assert(fake::connects.size() == 1 && !fake::retries_logged() && fake::now > deadline);
        assert(!status.pairing && !status.count && status.last_error == BLE_HS_ETIMEOUT && !status.link_failed);
    } else if (scenario == "pairing-retry-setup-failure") {
        // A link lost after encryption, during discovery, is a failed setup:
        // the remote is not tried again.
        fake::immediate_connect = true;
        fake::disconnect_during_discovery = true;
        const auto deadline = fake::start_search();
        fake::advertise();
        fake::run_steps(1);
        assert(fake::connects.size() == 1 && fake::security_calls == 1 && fake::discovery_calls == 1);
        assert(fake::status().last_error == BLE_HS_ENOTCONN && !fake::status().link_failed && !fake::host_bond);
        fake::disconnect_during_discovery = false;
        fake::run_steps(1);
        assert(fake::scanning && fake::status().pairing);
        fake::advertise();
        fake::run_steps(40);
        const auto status = fake::status();
        assert(fake::connects.size() == 1 && !fake::retries_logged() && fake::now > deadline);
        assert(!status.pairing && !status.count && status.last_error == BLE_HS_ENOTCONN && !status.link_failed);
    } else if (scenario == "pairing-retry-cleanup-failure") {
        // The link fails before security and removing the remote's bond fails
        // too: the search ends without a retry, and the next Pair removes the
        // bond before it searches.
        const int failed = BLE_HS_HCI_ERR(BLE_ERR_CONN_ESTABLISHMENT);
        fake::immediate_connect = true;
        fake::bond_delete_error = 77;
        fake::lost_links = {{fake::Loss::BeforeReport, failed}};
        fake::start_search();
        fake::advertise();
        fake::run_steps(1);
        assert(fake::connects.size() == 1 && fake::removed_bonds == 1 && fake::status().last_error == failed);
        fake::run_steps(1);
        auto status = fake::status();
        assert(!status.pairing && !status.scanning && !status.count && status.last_error == failed);
        assert(status.link_failed && fake::connects.size() == 1 && !fake::retries_logged() && fake::scans == 1);
        fake::bond_delete_error = 0;
        assert(ble_remote_start_pairing(20) == ESP_OK);
        fake::run_steps(1);
        status = fake::status();
        assert(fake::removed_bonds == 2 && status.pairing && status.scanning && !status.last_error && fake::scans == 2);
        fake::advertise();
        fake::run_steps(1);
        assert(fake::remote().connected && fake::saved_device(0));
    } else if (scenario == "pairing") {
        fake::immediate_connect = true;
        open_peer(fake::peer);
        assert(fake::connects.size() == 1 && fake::connects[0].duration == 10000);
        assert(fake::remote().connected && fake::saved_device(0));
        assert(fake::security_calls == 1 && fake::discovery_calls == 1);
    } else if (scenario == "two-remotes") {
        // One background connection lists both sleeping remotes.
        using E = std::tuple<uint8_t, uint16_t, bool>;
        fake::record_keys();
        fake::run_steps(1);
        assert(fake::connects.size() == 1 && fake::connects[0].accept_list && fake::connects[0].listed.size() == 2);
        assert(fake::same(fake::connects[0].listed[0], fake::peer) &&
               fake::same(fake::connects[0].listed[1], fake::devices[1].address));
        assert(fake::is(fake::remote(0), 0) && fake::is(fake::remote(1), 1));
        assert(fake::remote(0).waiting && fake::remote(1).waiting);
        // The second remote wakes first and takes the first link. The first is
        // still listened for, alone.
        fake::complete_connect(0, 1);
        fake::run_steps(1);
        assert(fake::remote(1).connected && !fake::remote(0).connected && fake::remote(0).waiting);
        assert(fake::connects.size() == 2 && fake::connects[1].accept_list && fake::connects[1].listed.size() == 1);
        assert(fake::same(fake::connects[1].listed[0], fake::peer));
        fake::complete_connect(0, 0);
        fake::run_steps(1);
        assert(fake::remote(0).connected && fake::remote(1).connected && !fake::remote(0).waiting);
        assert(fake::connects.size() == 2 && fake::accept_list_sets == 2);
        // Each remote's input carries its own link.
        fake::notify(5, {0x01}, 0);
        fake::notify(5, {0x01}, 1);
        fake::notify(5, {0x00}, 0);
        assert((fake::events == std::vector<E>{{1, 0, true}, {0, 0, true}, {1, 0, false}}));
        assert(fake::remote(0).rssi == -61 && fake::remote(1).rssi == -70);
        // Losing one link reports that link alone; the other remote keeps working.
        fake::events.clear();
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_SPVN_TMO), 1);
        fake::notify(5, {0x01}, 0);
        assert((fake::events == std::vector<E>{{0, 0xffff, false}, {1, 0, true}}));
        assert(fake::warnings.size() == 1 && fake::warnings[0].find("Remote 0 (Second remote) link down") == 0);
        fake::run_steps(1);
        assert(fake::remote(0).connected && fake::remote(1).waiting && !fake::remote(1).last_error);
        assert(fake::connects.size() == 3 && fake::connects[2].listed.size() == 1);
        assert(fake::same(fake::connects[2].listed[0], fake::devices[1].address));
    } else if (scenario == "remote-keeps-index") {
        // The input code keeps a remote's held Siri buttons under its link
        // index, so a remote returns to its own index in whatever order they
        // wake. Only the first link of another remote starts without them.
        using E = std::tuple<uint8_t, uint16_t, bool>;
        static std::vector<int> fresh; // The index of each announced new remote.
        siri_callback = [](uint8_t remote, ble_remote_siri_event_t event, const uint8_t *, size_t, void *) {
            if (event == BLE_REMOTE_SIRI_NEW) fresh.push_back(remote);
        };
        fake::record_keys();
        const auto wake = [](int device) {
            fake::run_steps(1);
            fake::complete_connect(0, device);
            fake::run_steps(1);
        };
        const auto index = [](int device) {
            fake::events.clear();
            fake::notify(5, {0x01}, device);
            fake::notify(5, {0x00}, device);
            assert(fake::events.size() == 2 && fake::events[0] == E(std::get<0>(fake::events[1]), 0, true));
            return int(std::get<0>(fake::events[0]));
        };
        wake(0);
        wake(1);
        assert(index(0) == 0 && index(1) == 1 && (fresh == std::vector<int>{0, 1}));
        for (int round = 0; round < 2; ++round) {
            fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_REM_USER_CONN_TERM), 0);
            fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_REM_USER_CONN_TERM), 1);
            wake(1);
            assert(index(1) == 1);
            wake(0);
            assert(index(0) == 0 && fresh.size() == 2);
        }
        // Unpaired and paired again, the second remote is a new one. It does not
        // take the index of the first one, which is asleep.
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_REM_USER_CONN_TERM), 0);
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_REM_USER_CONN_TERM), 1);
        fake::run_steps(1);
        assert(fake::unpair(1) == ESP_OK);
        fake::run_steps(1);
        fake::complete_connect(BLE_HS_EPREEMPTED);
        fake::run_steps(1);
        assert(fake::status().count == 1 && ble_remote_start_pairing(20) == ESP_OK);
        fake::run_steps(1);
        fake::complete_connect(BLE_HS_EAPP);
        fake::run_steps(1);
        fake::immediate_connect = true;
        fake::advertise(1);
        fake::run_steps(1);
        assert(index(1) == 1 && (fresh == std::vector<int>{0, 1, 1}));
        wake(0);
        assert(index(0) == 0 && fresh.size() == 3);
    } else if (scenario == "unpair-one-keeps-other") {
        using E = std::tuple<uint8_t, uint16_t, bool>;
        fake::record_keys();
        fake::run_steps(1);
        fake::complete_connect(0, 0);
        fake::run_steps(1);
        fake::complete_connect(0, 1);
        fake::run_steps(1);
        assert(fake::remote(0).connected && fake::remote(1).connected);
        fake::notify(5, {0x01}, 0); // Both remotes hold a key.
        fake::notify(5, {0x01}, 1);
        fake::events.clear();
        assert(fake::unpair(1) == ESP_OK);
        assert(fake::terminations == std::vector<uint16_t>{44});
        fake::notify(5, {0x00}, 1); // The unpaired remote's input stops at once.
        fake::run_steps(1);
        assert((fake::events == std::vector<E>{{1, 0xffff, false}}));
        assert(fake::privacy_removals.size() == 1 && fake::same(fake::privacy_removals[0], fake::devices[1].address));
        assert(!fake::devices[1].host_bond && fake::host_bond && fake::controller_irk);
        assert(fake::saved().size() == 1 && fake::saved_device(0));
        assert(fake::status().count == 2 && fake::remote(1).unpairing && !fake::remote(0).unpairing);
        assert(ble_remote_start_pairing(20) == ESP_ERR_INVALID_STATE); // Until its link is down.
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL), 1);
        fake::run_steps(1);
        assert(fake::status().count == 1 && fake::is(fake::remote(0), 0) && fake::remote(0).connected);
        // The other remote still holds its key, and releases it.
        fake::notify(5, {0x00}, 0);
        assert((fake::events == std::vector<E>{{1, 0xffff, false}, {0, 0, false}}));
        assert(fake::disconnects == 1 && fake::connects.size() == 2 && fake::terminations.size() == 1);
    } else if (scenario == "unpair-beside-sleeping") {
        fake::run_steps(1);
        fake::complete_connect(0, 1);
        fake::run_steps(1);
        // The second remote is connected; the first sleeps behind a background connection.
        assert(fake::remote(1).connected && fake::remote(0).waiting && fake::connects.size() == 2);
        assert(fake::unpair(1) == ESP_OK);
        assert(fake::terminations == std::vector<uint16_t>{44});
        fake::run_steps(1);
        // Bond removal waits for the controller to cancel the background connection.
        assert(fake::cancellations == 1 && fake::privacy_removals.empty() && fake::remote(1).unpairing);
        fake::complete_connect(BLE_HS_EAPP);
        fake::run_steps(1);
        assert(fake::privacy_removals.size() == 1 && fake::same(fake::privacy_removals[0], fake::devices[1].address));
        assert(fake::saved().size() == 1 && fake::saved_device(0));
        // With the bond gone, listening for the sleeping remote resumes before
        // the unpaired remote's link is down, and never ends.
        assert(fake::connects.size() == 3 && fake::connecting && fake::connects[2].listed.size() == 1);
        assert(fake::same(fake::connects[2].listed[0], fake::peer));
        assert(fake::status().count == 2 && fake::remote(1).unpairing);
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL), 1);
        fake::run_steps(1);
        // Its link is down, so the unpaired remote is gone at once.
        auto status = fake::status();
        assert(status.count == 1 && fake::is(status.remotes[0], 0) && status.remotes[0].waiting);
        assert(fake::connecting && fake::connects.size() == 3 && fake::cancellations == 1);
        assert(ble_remote_start_pairing(20) == ESP_OK);
    } else if (scenario == "unpair-first-order") {
        fake::run_steps(1);
        assert(fake::unpair(0) == ESP_OK);
        fake::run_steps(1);
        // Bond removal waits for the controller to cancel the background connection.
        assert(fake::privacy_removals.empty() && fake::remote(0).unpairing && !fake::remote(1).waiting);
        fake::complete_connect(BLE_HS_EAPP);
        fake::run_steps(1);
        auto status = fake::status();
        assert(status.count == 1 && fake::is(status.remotes[0], 1) && !strcmp(status.remotes[0].peer.name, "Second remote"));
        assert(status.remotes[0].waiting && fake::connects.size() == 2 && fake::connects[1].listed.size() == 1);
        assert(fake::saved().size() == 1 && fake::saved()[0].name == "Second remote");
        assert(!fake::host_bond && fake::devices[1].host_bond);
        // Pairing the first remote again puts it after the second.
        assert(ble_remote_start_pairing(20) == ESP_OK);
        fake::run_steps(1);
        assert(!fake::scans && fake::cancellations == 2 && !fake::remote(0).waiting);
        fake::complete_connect(BLE_HS_EAPP);
        fake::run_steps(1);
        assert(fake::scans == 1);
        fake::immediate_connect = true;
        fake::advertise(0);
        fake::run_steps(1);
        status = fake::status();
        assert(status.count == 2 && fake::is(status.remotes[0], 1) && fake::is(status.remotes[1], 0));
        assert(status.remotes[1].connected && status.remotes[0].waiting);
        const auto list = fake::saved();
        assert(list.size() == 2 && list[0].name == "Second remote" && list[1].address[0] == 1 && list[1].type == 0);
    } else if (scenario == "pairing-full") {
        static unsigned admitted, released;
        ble_remote_set_radio_hooks([](uint32_t, void *) { ++admitted; return true; }, [](void *) { ++released; }, nullptr);
        assert(ble_remote_start_pairing(20) == ESP_ERR_INVALID_STATE);
        assert(admitted == 1 && released == 1); // The radio is released at once.
        fake::run_steps(1);
        assert(!fake::scans && !fake::status().pairing && fake::status().count == 2);
        const uint8_t unknown[6] = {9, 9, 9, 9, 9, 9};
        assert(ble_remote_unpair(unknown) == ESP_ERR_NOT_FOUND);
    } else if (scenario == "pairing-while-connected") {
        using E = std::tuple<uint8_t, uint16_t, bool>;
        fake::record_keys();
        fake::run_steps(1);
        fake::complete_connect(0, 0);
        fake::run_steps(1);
        assert(fake::remote().connected);
        fake::notify(5, {0x01}, 0); // Held during the search.
        fake::immediate_connect = true;
        fake::start_search();
        // A paired remote is never a candidate, even as the identity the
        // controller resolves its private address to.
        fake::advertise(0, BLE_ADDR_PUBLIC + 2);
        fake::run_steps(1);
        assert(fake::connects.size() == 1 && fake::status().pairing && !fake::status().too_far);
        fake::advertise(1);
        fake::run_steps(1);
        const auto status = fake::status();
        assert(status.count == 2 && fake::is(status.remotes[0], 0) && fake::is(status.remotes[1], 1));
        assert(status.remotes[0].connected && status.remotes[1].connected && !status.pairing && !status.last_error);
        assert(fake::terminations.empty() && fake::saved().size() == 2 && fake::saved_device(1));
        fake::notify(5, {0x00}, 0);
        fake::notify(5, {0x01}, 1);
        assert((fake::events == std::vector<E>{{0, 0, true}, {0, 0, false}, {1, 0, true}}));
    } else if (scenario == "pairing-resumes-background") {
        fake::run_steps(1);
        assert(fake::remote().waiting && fake::connects.size() == 1);
        // The host cannot scan while initiating: the search waits for the cancellation.
        assert(ble_remote_start_pairing(20) == ESP_OK);
        fake::run_steps(1);
        assert(fake::cancellations == 1 && !fake::scans && !fake::remote().waiting && fake::status().scanning);
        fake::complete_connect(BLE_HS_EAPP);
        fake::run_steps(1);
        assert(fake::scans == 1 && fake::scanning && !fake::remote().last_error);
        // A search that finds nothing ends, and the paired remote is listened for again.
        for (int i = 0; i < 45 && fake::status().pairing; ++i) fake::run_steps(1);
        assert(!fake::status().pairing && fake::status().last_error == BLE_HS_ETIMEOUT);
        assert(fake::connects.size() == 2 && fake::connects[1].accept_list && fake::remote().waiting);
        // So does a search that pairs another remote.
        assert(ble_remote_start_pairing(20) == ESP_OK);
        fake::run_steps(1);
        fake::complete_connect(BLE_HS_EAPP);
        fake::run_steps(1);
        fake::immediate_connect = true;
        fake::advertise(1);
        fake::run_steps(1);
        const auto status = fake::status();
        assert(status.count == 2 && status.remotes[1].connected && status.remotes[0].waiting);
        assert(fake::connects.size() == 4 && fake::connects[3].accept_list && fake::connects[3].listed.size() == 1);
        assert(fake::same(fake::connects[3].listed[0], fake::peer));
    } else if (scenario == "restart-order") {
        // Saved remotes return in pairing order, named while they sleep.
        const auto status = fake::status();
        assert(status.count == 2 && fake::is(status.remotes[0], 1) && fake::is(status.remotes[1], 0));
        assert(!strcmp(status.remotes[0].peer.name, "Second remote") && !strcmp(status.remotes[1].peer.name, "First remote"));
        assert(status.remotes[0].peer.address_type == 1 && status.remotes[1].peer.address_type == 0);
        assert(status.remotes[0].battery_percent == -1 && status.remotes[0].charging == -1 && status.remotes[0].rssi == 127);
        fake::run_steps(1);
        assert(fake::connects.size() == 1 && fake::connects[0].listed.size() == 2);
        assert(fake::remote(0).waiting && fake::remote(1).waiting);
        // Events from several links share one queued wake, leaving room for a Pair.
        fake::complete_connect(0, 0);
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_SPVN_TMO), 0);
        assert(fake::queue->items.size() == 1);
        fake::run_steps(1);
        assert(fake::queue->items.empty() && fake::connects.size() == 2 && fake::connects[1].listed.size() == 2);
    } else if (scenario == "earlier-firmware-bond") {
        // Earlier firmware's saved peer is not a paired remote, and its bond
        // does not stop that remote from pairing again.
        assert(!fake::status().count);
        fake::run_steps(1);
        assert(fake::connects.empty());
        fake::immediate_connect = true;
        fake::start_search();
        fake::advertise();
        fake::run_steps(1);
        // The bond went before the search, so the remote pairs afresh.
        assert(fake::privacy_removals.size() == 1 && fake::bond_removals.size() == 1 && fake::security_calls == 1);
        assert(fake::remote().connected && fake::saved_device(0) && fake::host_bond && !fake::status().pairing);
    } else if (scenario == "remote-backoff") {
        // A remote whose setup fails waits out its backoff outside the accept list.
        fake::run_steps(1);
        fake::discovery_error = BLE_HS_ENOTSUP;
        fake::complete_connect(0, 0);
        fake::run_steps(1);
        assert(fake::connects.size() == 2 && fake::connects[1].listed.size() == 1);
        assert(fake::same(fake::connects[1].listed[0], fake::devices[1].address));
        assert(fake::remote(0).last_error == BLE_HS_ENOTSUP && fake::remote(1).waiting);
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL), 0);
        fake::run_steps(1);
        // Its first failure is retried at once: the list changes, so the connection restarts.
        assert(fake::cancellations == 1);
        fake::complete_connect(BLE_HS_EAPP);
        fake::run_steps(1);
        assert(fake::connects.size() == 3 && fake::connects[2].listed.size() == 2 && fake::remote(0).waiting);
        fake::complete_connect(0, 0);
        fake::run_steps(1);
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL), 0);
        const auto failed = fake::now;
        fake::run_steps(1);
        // The second failure leaves it out for a tenth of a second.
        assert(fake::connects.size() == 4 && fake::connects[3].listed.size() == 1 && !fake::remote(0).waiting);
        assert(fake::remote(1).waiting && fake::remote(0).last_error == BLE_HS_ENOTSUP);
        fake::run_steps(1);
        assert(fake::now == failed + 100000 && fake::cancellations == 2);
        fake::complete_connect(BLE_HS_EAPP);
        fake::run_steps(1);
        assert(fake::connects.size() == 5 && fake::connects[4].listed.size() == 2 && fake::remote(0).waiting);
    } else if (scenario == "unpair-while-searching") {
        fake::record_keys();
        fake::run_steps(1);
        fake::complete_connect(0, 0);
        fake::run_steps(1);
        fake::start_search();
        assert(fake::unpair(0) == ESP_OK);
        fake::run_steps(1);
        // The link closes at once; bond removal waits until nothing scans.
        assert(fake::terminations == std::vector<uint16_t>{42} && fake::disconnects == 1);
        assert(fake::privacy_removals.empty() && fake::remote().unpairing && fake::status().pairing);
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL), 0);
        fake::run_steps(1);
        assert(fake::status().count == 1 && fake::privacy_removals.empty() && fake::saved_device(0));
        for (int i = 0; i < 45 && fake::status().pairing; ++i) fake::run_steps(1);
        fake::run_steps(1);
        const auto status = fake::status();
        assert(!status.count && !fake::saved_device(0) && fake::privacy_removals.size() == 1 && !fake::host_bond);
        assert(status.last_error == BLE_HS_ETIMEOUT && fake::disconnects == 1); // The search's result stands.
        assert(fake::connects.size() == 1);
    } else if (scenario == "key-refused") {
        // A device with the sleeping remote's address says it has no key.
        // Nothing pairs again, and the stored key stays as it was.
        fake::record_keys();
        fake::run_steps(1);
        fake::devices[0].forgot_bond = true;
        fake::complete_connect();
        fake::run_steps(1);
        auto remote = fake::remote();
        assert(fake::security_calls == 1 && !fake::discovery_calls && !remote.connected);
        assert(remote.last_error == BLE_REMOTE_KEY_MISSING && !remote.link_failed);
        assert(!fake::stored_keys && !fake::removed_bonds && fake::privacy_removals.empty() && fake::host_bond);
        assert(fake::saved_device(0) && !fake::persisted && fake::terminations.size() == 1);
        fake::notify(5, {0x01}); // Its input counts for nothing.
        assert(!fake::positive_keys);
        assert(fake::warnings.size() == 1 && fake::warnings[0].find("setup failed: 518 (pairing key missing)") != std::string::npos);
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL));
        fake::run_steps(1);
        // The remote is listened for again, and the page keeps the reason.
        assert(fake::remote().waiting && fake::remote().last_error == BLE_REMOTE_KEY_MISSING);
        // It stays in range for ten minutes. Its attempts soon come at most
        // every five seconds and add nothing to the log.
        const auto lines = fake::log_lines();
        const auto began = fake::now;
        const auto attempts = fake::connects.size();
        while (fake::now < began + 600000000) {
            if (fake::connecting) fake::refused_link();
            else fake::run_steps(1);
        }
        assert(fake::connects.size() - attempts > 100 && fake::connects.size() - attempts < 130);
        assert(fake::log_lines() == lines && fake::host_log_level == ESP_LOG_INFO);
        assert(!fake::stored_keys && !fake::removed_bonds && fake::host_bond && !fake::positive_keys);
        // The real remote connects at its first press after that, with its old key.
        while (!fake::connecting) fake::run_steps(1);
        fake::devices[0].forgot_bond = false;
        fake::complete_connect();
        fake::run_steps(1);
        remote = fake::remote();
        assert(remote.connected && !remote.last_error && !fake::stored_keys && !fake::removed_bonds);
        fake::notify(5, {0x01});
        assert(fake::positive_keys == 1);
        // It is a healthy remote again: its next link loss is logged, and it
        // is listened for at once.
        const auto warned = fake::warnings.size();
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_SPVN_TMO));
        const auto lost = fake::now;
        const auto host_lines = fake::host_log_calls;
        fake::run_steps(1);
        assert(fake::warnings.size() == warned + 1 && fake::host_log_calls > host_lines);
        assert(fake::connects.back().at == lost && fake::remote().waiting && !fake::remote().last_error);
    } else if (scenario == "key-refused-then-other-error") {
        // Other failures of a remote whose key was refused still reach the log.
        fake::run_steps(1);
        fake::devices[0].forgot_bond = true;
        fake::refused_link();
        fake::run_steps(1);
        assert(fake::warnings.size() == 1 && fake::remote().waiting);
        fake::devices[0].forgot_bond = false;
        fake::discovery_error = BLE_HS_ENOTSUP;
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::warnings.size() == 2 && fake::warnings[1].find("setup failed: 8") != std::string::npos);
        assert(!fake::remote().connected && fake::remote().last_error == BLE_REMOTE_KEY_MISSING);
    } else if (scenario == "key-refused-beside-other") {
        // While one remote's address is refused again and again, the other
        // remote is still listened for, connects and works.
        fake::record_keys();
        fake::run_steps(1);
        fake::devices[0].forgot_bond = true;
        for (int i = 0; i < 6; ++i) {
            while (!fake::connecting || !fake::remote(0).waiting) {
                // The list changes when its wait ends: the cancellation completes.
                if (fake::connecting && !background_pending) fake::complete_connect(BLE_HS_EAPP);
                fake::run_steps(1);
            }
            fake::refused_link();
        }
        fake::run_steps(1);
        assert(fake::connecting && fake::connects.back().listed.size() == 1);
        assert(fake::same(fake::connects.back().listed[0], fake::devices[1].address) && fake::remote(1).waiting);
        fake::complete_connect(0, 1);
        fake::run_steps(1);
        assert(fake::remote(1).connected && !fake::remote(1).last_error);
        assert(fake::remote(0).last_error == BLE_REMOTE_KEY_MISSING && !fake::stored_keys && !fake::removed_bonds);
        fake::notify(5, {0x01}, 1);
        assert(fake::positive_keys == 1);
    } else if (scenario == "key-refused-asks-first") {
        // The device asks for security itself and then says it has no key. The
        // worker's request hides that answer, so it waits and asks again.
        fake::remotes_ask_first = true;
        fake::run_steps(1);
        fake::devices[0].forgot_bond = true;
        fake::complete_connect();
        auto connected = fake::now;
        fake::run_steps(1);
        assert(fake::security_calls == 2 && fake::now >= connected + 5000000 && fake::now < connected + 5100000);
        assert(!fake::remote().connected && fake::remote().last_error == BLE_REMOTE_KEY_MISSING && !fake::remote().link_failed);
        assert(fake::warnings.size() == 1 && fake::warnings[0].find("setup failed: 518 (pairing key missing)") != std::string::npos);
        assert(!fake::stored_keys && !fake::removed_bonds && fake::host_bond && fake::terminations.size() == 1);
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL));
        fake::run_steps(1);
        // An answer from before the worker's request costs no wait.
        fake::encryption_us = 0;
        fake::complete_connect();
        connected = fake::now;
        fake::run_steps(1);
        assert(fake::security_calls == 3 && fake::now == connected && fake::terminations.size() == 2);
        assert(!fake::remote().connected && fake::remote().last_error == BLE_REMOTE_KEY_MISSING);
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL));
        // Its later attempts add nothing to the log.
        fake::encryption_us = 300000;
        const auto lines = fake::log_lines();
        for (int i = 0; i < 20; ++i) {
            while (!fake::connecting) fake::run_steps(1);
            fake::refused_link();
        }
        assert(fake::log_lines() == lines && fake::host_log_level == ESP_LOG_INFO);
        // The real remote asks first as well, and connects with its old key.
        while (!fake::connecting) fake::run_steps(1);
        fake::devices[0].forgot_bond = false;
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::remote().connected && !fake::remote().last_error && !fake::stored_keys && !fake::removed_bonds);
    } else if (scenario == "key-refused-beside-other-asks-first") {
        // Each attempt of a refused device that asks first keeps the worker
        // for five seconds. The other remote is listened for right after it.
        fake::remotes_ask_first = true;
        fake::run_steps(1);
        fake::devices[0].forgot_bond = true;
        for (int i = 0; i < 20; ++i) {
            while (!fake::connecting || !fake::remote(0).waiting) {
                if (fake::connecting && !background_pending) fake::complete_connect(BLE_HS_EAPP);
                fake::run_steps(1);
            }
            const auto connected = fake::now;
            fake::complete_connect();
            fake::run_steps(1);
            assert(fake::now >= connected + 5000000 && fake::now < connected + 5100000);
            assert(fake::remote(0).last_error == BLE_REMOTE_KEY_MISSING && fake::connecting && fake::remote(1).waiting);
            fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL));
        }
        // A link that Unpair closes ends the wait at once.
        while (!fake::remote(0).waiting) {
            if (fake::connecting && !background_pending) fake::complete_connect(BLE_HS_EAPP);
            fake::run_steps(1);
        }
        fake::complete_connect();
        const auto unpaired = fake::lose_link_at = fake::now + 100000;
        fake::run_steps(1);
        assert(fake::now >= unpaired && fake::now < unpaired + 100000);
        assert(fake::remote(0).last_error == BLE_REMOTE_KEY_MISSING && !fake::stored_keys && !fake::removed_bonds);
    } else if (scenario == "pairing-key-refused-early" || scenario == "pairing-key-refused-late") {
        // The remote being paired asks for security itself, and NimBLE offers
        // it a stale key that it no longer has.
        const bool early = scenario == "pairing-key-refused-early";
        fake::now = 1000000;
        fake::remotes_ask_first = fake::immediate_connect = fake::host_bond = fake::controller_irk = true;
        fake::devices[0].forgot_bond = true;
        if (early) fake::encryption_us = 0;
        open_peer(fake::peer);
        if (!early) {
            // The worker cannot pair while NimBLE awaits that answer.
            assert(!fake::status().count && !fake::saved_device(0) && !fake::stored_keys && !fake::host_bond);
            assert(fake::status().last_error == BLE_HS_EALREADY && fake::terminations.size() == 1);
            fake::end_encryption(fake::now + fake::encryption_us); // It means nothing by now.
            assert(!fake::stored_keys && !fake::status().count);
            fake::disconnect();
            open_peer(fake::peer);
        }
        // Without the stale bond, the remote pairs afresh.
        assert(fake::remote().connected && fake::saved_device(0) && fake::host_bond && !fake::status().last_error);
        assert(fake::stored_keys == 1 && !fake::remote().last_error);
    } else if (scenario == "pairing-stale-result-late") {
        // The end of an encryption with the stale key is taken for the pairing
        // that fails. The remote has no stored key, so it is not saved.
        fake::stale_result_late = fake::immediate_connect = fake::host_bond = fake::controller_irk = true;
        open_peer(fake::peer);
        assert(!fake::status().count && !fake::saved_device(0) && !fake::persisted && !fake::host_bond);
        assert(fake::status().last_error == BLE_HS_EAUTHEN && fake::terminations.size() == 1);
        fake::disconnect();
        open_peer(fake::peer);
        assert(fake::remote().connected && fake::saved_device(0) && fake::stored_keys == 1 && !fake::status().last_error);
    } else if (scenario == "key-refused-unpair-pair") {
        // A remote that was reset: only Unpair and Pair bring it back.
        fake::run_steps(1);
        fake::devices[0].forgot_bond = true;
        fake::refused_link();
        fake::run_steps(1);
        // Pair alone never takes over a remote that is still in the list.
        assert(ble_remote_start_pairing(20) == ESP_OK);
        fake::run_steps(1);
        fake::complete_connect(BLE_HS_EAPP);
        fake::run_steps(1);
        fake::immediate_connect = true;
        const auto attempts = fake::connects.size();
        fake::advertise();
        fake::run_steps(1);
        assert(fake::scanning && fake::connects.size() == attempts && !fake::stored_keys);
        assert(fake::remote().last_error == BLE_REMOTE_KEY_MISSING);
        assert(ble_remote_stop_pairing() == ESP_OK);
        assert(fake::unpair() == ESP_OK);
        fake::run_steps(1);
        assert(!fake::status().count && !fake::host_bond && !fake::saved_device(0) && fake::removed_bonds == 1);
        fake::start_search();
        fake::advertise();
        fake::run_steps(1);
        const auto remote = fake::remote();
        assert(remote.connected && !remote.last_error && fake::stored_keys == 1 && fake::saved_device(0));
        // It then sleeps and reconnects with the new key.
        fake::disconnect();
        fake::run_steps(1);
        assert(fake::remote().waiting && !fake::remote().last_error);
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::remote().connected && fake::stored_keys == 1);
    } else if (scenario == "key-gone") {
        // The host has no key for the first saved remote. NimBLE would pair
        // with any device that connected as that remote, so it is not listened for.
        fake::host_bond = fake::controller_irk = false;
        fake::run_steps(1);
        assert(fake::connects.size() == 1 && fake::connects[0].listed.size() == 1);
        assert(fake::same(fake::connects[0].listed[0], fake::devices[1].address));
        assert(fake::remote(0).last_error == BLE_REMOTE_KEY_MISSING && !fake::remote(0).waiting);
        assert(fake::remote(1).waiting && !fake::remote(1).last_error);
        assert(fake::unpair(1) == ESP_OK);
        fake::run_steps(1);
        fake::complete_connect(BLE_HS_EAPP);
        fake::run_steps(1200);
        // Alone, it costs no radio time and one log line in ten minutes.
        assert(fake::status().count == 1 && fake::connects.size() == 1 && !fake::security_calls && !fake::stored_keys);
        assert(fake::warnings.size() == 1 && fake::warnings[0].find("has no stored pairing key") != std::string::npos);
        assert(fake::saved_device(0) && fake::remote().last_error == BLE_REMOTE_KEY_MISSING);
        // Unpair and Pair bring it back.
        assert(fake::unpair() == ESP_OK);
        fake::run_steps(1);
        assert(!fake::status().count && !fake::status().last_error);
        fake::immediate_connect = true;
        fake::start_search();
        fake::advertise();
        fake::run_steps(1);
        assert(fake::remote().connected && !fake::remote().last_error && fake::stored_keys == 1);
    } else if (scenario == "pairing-claims-saved-remote") {
        // While another remote is paired, a device pairs and sends the saved
        // remote's identity as its own. The saved remote keeps its key.
        fake::immediate_connect = true;
        fake::claimed = &fake::devices[0].address;
        const auto deadline = fake::start_search();
        fake::advertise(1);
        fake::run_steps(1);
        assert(fake::security_calls == 1 && fake::terminations == std::vector<uint16_t>{fake::handle_of(1)});
        assert(fake::writes.empty() && fake::host_bond && !fake::devices[0].forgot_bond && !fake::removed_bonds);
        assert(fake::status().count == 1 && fake::status().last_error == BLE_HS_EALREADY && fake::status().pairing);
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL), 1);
        // The search goes on to its end.
        fake::run_steps(1);
        assert(fake::scanning && fake::scans == 2);
        fake::now = deadline;
        fake::run_steps(2);
        assert(!fake::status().pairing && fake::connects.back().accept_list);
        // It may have been that remote after a reset, so the page tells how to
        // pair it again. The saved remote connects as before and clears that.
        assert(fake::remote().last_error == BLE_REMOTE_KEY_MISSING && fake::remote().waiting);
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::remote().connected && !fake::remote().last_error && fake::writes.empty() && !fake::stored_keys);
    } else if (scenario == "pairing-claims-any-remote") {
        // The device sends an all-zero identity, which NimBLE's key store takes
        // as any peer. It is not paired, and the saved remote keeps its key.
        fake::immediate_connect = true;
        ble_addr_t zero{};
        fake::claimed = &zero;
        fake::start_search();
        fake::advertise(1);
        fake::run_steps(1);
        assert(fake::security_calls == 1 && fake::terminations == std::vector<uint16_t>{fake::handle_of(1)});
        assert(fake::writes.empty() && fake::host_bond && !fake::devices[0].forgot_bond && !fake::removed_bonds);
        assert(fake::status().count == 1 && fake::status().last_error == BLE_HS_EAUTHEN && !fake::remote().last_error);
    } else if (scenario == "pairing-claims-connected-remote") {
        // The same while the saved remote is in use. It is evidently not the one that pairs.
        fake::run_steps(1);
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::remote().connected);
        fake::immediate_connect = true;
        fake::claimed = &fake::devices[0].address;
        fake::start_search();
        fake::advertise(1);
        fake::run_steps(1);
        assert(fake::writes.empty() && fake::host_bond && !fake::devices[0].forgot_bond && !fake::removed_bonds);
        assert(fake::terminations == std::vector<uint16_t>{fake::handle_of(1)});
        assert(fake::remote().connected && !fake::remote().last_error && fake::status().last_error == BLE_HS_EALREADY);
    } else if (scenario == "pair-again-after-reset") {
        // A reset saved remote asks to be paired from a new private address and
        // sends its old identity. Unpair and Pair bring it back.
        fake::immediate_connect = true;
        fake::claimed = &fake::devices[0].address;
        fake::start_search();
        fake::advertise(1);
        fake::run_steps(1);
        assert(fake::remote().last_error == BLE_REMOTE_KEY_MISSING && fake::writes.empty());
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL), 1);
        assert(ble_remote_stop_pairing() == ESP_OK);
        assert(fake::unpair() == ESP_OK);
        fake::run_steps(1);
        assert(!fake::status().count && !fake::host_bond);
        fake::start_search();
        fake::advertise(1);
        fake::run_steps(1);
        assert(fake::status().count == 1 && fake::is(fake::remote(), 0) && fake::remote().connected);
        assert(!fake::remote().last_error && fake::host_bond && fake::saved_device(0) && fake::stored_keys == 1);
    } else if (scenario == "other-link-pairs") {
        // Matter setup and Add Amity have links of their own. A device can make
        // NimBLE pair there, but no key is stored, whatever identity it sends.
        const auto unchanged = [] {
            return fake::writes.empty() && fake::host_bond && !fake::devices[0].forgot_bond && !fake::devices[1].host_bond;
        };
        for (const bool claims : {false, true}) {
            fake::claimed = claims ? &fake::peer : nullptr;
            fake::pair_on_other_link(1);
            assert(unchanged());
        }
        // A pairing search and a link that is being set up do not change that.
        fake::start_search();
        fake::pair_on_other_link(1);
        assert(unchanged());
        fake::claimed = nullptr;
        fake::advertise(1);
        fake::immediate_connect = true;
        fake::run_steps(1);
        assert(fake::status().count == 2 && fake::writes.size() == 3 && fake::devices[1].host_bond);
        fake::claimed = &fake::peer;
        fake::pair_on_other_link(1);
        assert(fake::writes.size() == 3 && !fake::devices[0].forgot_bond);
    } else if (scenario == "remote-renews-key") {
        // A saved remote may pair again on its own encrypted link. Refusing the
        // new key would leave it with one that Amity does not have.
        fake::run_steps(1);
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::remote(0).connected && fake::writes.empty());
        auto &link = *fake::conn_of(0);
        const auto renew = [&] { fake::complete_pairing(link); fake::report_encryption(link); };
        renew();
        assert(fake::writes.size() == 3 && fake::stored_keys == 1 && fake::remote(0).connected);
        for (const auto &[type, identity] : fake::writes) assert(fake::same(identity, fake::devices[0].address));
        // It cannot take the other remote's identity.
        fake::claimed = &fake::devices[1].address;
        renew();
        assert(fake::writes.size() == 3 && fake::devices[1].host_bond && !fake::devices[1].forgot_bond);
        // Once it is being unpaired, it stores nothing more.
        fake::claimed = nullptr;
        link.descriptor.peer_id_addr = fake::devices[0].address;
        assert(fake::unpair(0) == ESP_OK);
        renew();
        assert(fake::writes.size() == 3);
    } else if (scenario == "remote-renews-gone-key") {
        // Without its stored key, NimBLE would pair with any device on that link.
        fake::run_steps(1);
        fake::complete_connect();
        fake::host_bond = false;
        fake::complete_pairing(*fake::conn_of(0));
        assert(fake::writes.empty() && !fake::host_bond);
    } else if (scenario == "stop-pairing-late-keys") {
        // After Stop, the pairing still completes before its link closes. The
        // worker has cleaned up by then, so a key stored now would stay for good.
        fake::immediate_connect = fake::stop_before_keys = true;
        open_peer(fake::peer);
        assert(fake::security_calls == 1 && fake::removed_bonds == 1 && !fake::status().last_error);
        fake::complete_pairing(fake::conns.front());
        fake::report_encryption(fake::conns.front());
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL));
        fake::run_steps(10);
        assert(fake::writes.empty() && !fake::host_bond && !fake::status().count && !fake::status().last_error);
    } else if (scenario == "stop-pairing-storing-keys" || scenario == "stop-pairing-storing-keys-matter") {
        // Stop, or Matter setup, comes while NimBLE is already storing the
        // keys. The worker cleans up before they are all there. They are
        // removed once the link has closed, without another Pair.
        const bool matter = scenario == "stop-pairing-storing-keys-matter";
        const auto interrupted = [&] {
            fake::immediate_connect = true;
            fake::interrupt_before_storing = matter ? fake::Interrupt::MatterSetup : fake::Interrupt::Stop;
            assert(ble_remote_pause_background(false) == ESP_OK);
            fake::start_search();
            fake::advertise();
            fake::run_steps(1);
            assert(fake::status().last_error == (matter ? BLE_HS_EAPP : 0) && !fake::status().pairing);
            fake::store_keys(fake::conns.front());
            fake::report_encryption(fake::conns.front());
            assert(fake::host_bond && fake::controller_irk);
            fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL));
        };
        interrupted();
        if (matter) {
            // Setup advertises before the worker's turn. The controller would refuse meanwhile.
            fake::advertising = true;
            fake::run_steps(60);
            assert(fake::warnings.size() == 1); // The abandoned attempt.
            fake::advertising = false;
        }
        fake::run_steps(1);
        assert(!fake::host_bond && !fake::controller_irk && !fake::status().count);
        fake::run_steps(60);
        assert(!fake::persisted && fake::status().last_error == (matter ? BLE_HS_EAPP : 0));
        // When the same remote is paired before that turn, it keeps its new key.
        interrupted();
        assert(ble_remote_pause_background(false) == ESP_OK);
        fake::start_search();
        fake::advertise();
        fake::run_steps(1);
        assert(fake::remote().connected && fake::saved_device(0) && fake::host_bond && fake::controller_irk);
        fake::run_steps(60);
        fake::disconnect();
        fake::run_steps(1);
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::remote().connected && !fake::remote().last_error && fake::host_bond && fake::controller_irk);
    } else if (scenario == "storing-keys-beside-sleeping") {
        // The same while another remote is paired and sleeps. The host listens
        // for it again before the link has closed, which keeps the radio busy.
        fake::run_steps(1);
        assert(ble_remote_start_pairing(20) == ESP_OK);
        fake::run_steps(1);
        fake::complete_connect(BLE_HS_EAPP);
        fake::run_steps(1);
        fake::immediate_connect = true;
        fake::interrupt_before_storing = fake::Interrupt::Stop;
        fake::advertise(1);
        fake::run_steps(1);
        assert(fake::connecting && fake::connects.back().accept_list && fake::remote().waiting);
        fake::store_keys(*fake::conn_of(1));
        fake::report_encryption(*fake::conn_of(1));
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL), 1);
        assert(fake::devices[1].host_bond);
        fake::run_steps(1);
        fake::complete_connect(BLE_HS_EAPP); // Listening stops for the clean-up.
        fake::run_steps(1);
        assert(!fake::devices[1].host_bond && !fake::devices[1].controller_irk);
        assert(fake::host_bond && fake::controller_irk && fake::saved().size() == 1 && !fake::persisted);
        assert(fake::connecting && fake::connects.back().accept_list && fake::remote().waiting);
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::remote().connected && !fake::remote().last_error && !fake::status().last_error);
    } else if (scenario == "stop-pairing-saved") {
        // Stop comes just after the remote was saved. It stays paired.
        fake::immediate_connect = fake::database_hash = fake::stop_after_saving = true;
        fake::start_search();
        fake::advertise();
        fake::run_steps(60);
        assert(!fake::stop_after_saving && fake::remote().connected && fake::saved_device(0) && fake::host_bond);
        assert(fake::controller_irk && !fake::status().pairing && !fake::status().last_error && !fake::removed_bonds);
        fake::disconnect();
        fake::run_steps(1);
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::remote().connected && !fake::remote().last_error);
    } else if (scenario == "pairing-failure-late-keys") {
        // The same after the remote paired but its setup failed.
        fake::immediate_connect = true;
        fake::discovery_error = BLE_HS_ENOTSUP;
        open_peer(fake::peer);
        assert(fake::writes.size() == 3 && fake::removed_bonds == 1 && !fake::host_bond);
        fake::complete_pairing(fake::conns.front());
        fake::report_encryption(fake::conns.front());
        assert(fake::writes.size() == 3 && !fake::host_bond && !fake::status().count);
    } else if (scenario == "key-store-full" || scenario == "key-store-full-half-keys") {
        // Another remote is paired while the key store is full. The keys that no
        // saved remote needs are removed, and the saved remote keeps its own.
        const bool ours = scenario == "key-store-full";
        fake::run_steps(1);
        for (uint8_t i = 1; i <= 3; ++i) fake::leftovers.push_back({{1, {i, 9, 9, 9, 9, 0xc9}}, ours});
        fake::immediate_connect = true;
        assert(ble_remote_start_pairing(20) == ESP_OK);
        fake::run_steps(1);
        assert(!fake::removed_bonds); // Not while the host still listens for the saved remote.
        fake::complete_connect(BLE_HS_EAPP);
        fake::run_steps(1);
        assert(fake::scanning && fake::removed_bonds == 3 && fake::leftovers.empty() && fake::host_bond);
        fake::advertise(1);
        fake::run_steps(1);
        assert(fake::status().count == 2 && fake::is(fake::remote(1), 1) && fake::remote(1).connected);
        assert(fake::saved_device(0) && fake::saved_device(1) && fake::stored_keys == 1);
        assert(fake::host_bond && fake::controller_irk && fake::devices[1].host_bond && fake::removed_bonds == 3);
        fake::complete_connect(0, 0);
        fake::run_steps(1);
        assert(fake::remote(0).connected && !fake::remote(0).last_error && fake::stored_keys == 1);
    } else if (scenario == "key-store-full-pair-again") {
        // One of two saved remotes lost its key. Unpair and Pair bring it back,
        // even if other keys fill the store.
        fake::devices[1].host_bond = fake::devices[1].controller_irk = false;
        fake::run_steps(1);
        for (uint8_t i = 1; i <= 3; ++i) fake::leftovers.push_back({{1, {i, 9, 9, 9, 9, 0xc9}}, true});
        assert(fake::remote(1).last_error == BLE_REMOTE_KEY_MISSING && fake::store_full());
        assert(fake::unpair(1) == ESP_OK);
        fake::run_steps(1);
        fake::complete_connect(BLE_HS_EAPP);
        fake::run_steps(2);
        assert(fake::status().count == 1 && !fake::status().last_error && fake::leftovers.size() == 3);
        fake::immediate_connect = true;
        assert(ble_remote_start_pairing(20) == ESP_OK);
        fake::run_steps(1);
        fake::complete_connect(BLE_HS_EAPP);
        fake::run_steps(1);
        assert(fake::scanning);
        fake::advertise(1);
        fake::run_steps(1);
        assert(fake::status().count == 2 && fake::remote(1).connected && !fake::remote(1).last_error);
        assert(fake::host_bond && fake::devices[1].host_bond && fake::stored_keys == 1 && fake::leftovers.empty());
    } else if (scenario == "key-store-full-error") {
        // The places could not be freed. Pair says so and leaves every key; the next one tries again.
        for (uint8_t i = 1; i <= 3; ++i) fake::leftovers.push_back({{1, {i, 9, 9, 9, 9, 0xc9}}, true});
        fake::bond_delete_error = BLE_HS_ENOENT + 1;
        assert(ble_remote_start_pairing(20) == ESP_OK);
        fake::run_steps(1);
        assert(!fake::scans && !fake::status().pairing && fake::status().last_error == fake::bond_delete_error);
        assert(fake::store_full() && fake::host_bond);
        fake::bond_delete_error = 0;
        assert(ble_remote_start_pairing(20) == ESP_OK);
        fake::run_steps(1);
        fake::complete_connect(BLE_HS_EAPP);
        fake::run_steps(1);
        assert(fake::scanning && fake::leftovers.empty() && fake::host_bond);
    } else if (scenario == "key-store-fills") {
        // If the store has no place left after all when the new remote pairs,
        // that remote is refused and the saved one stays.
        fake::immediate_connect = true;
        fake::start_search();
        for (uint8_t i = 1; i <= 3; ++i) fake::leftovers.push_back({{1, {i, 9, 9, 9, 9, 0xc9}}, true});
        fake::advertise(1);
        fake::run_steps(1);
        assert(fake::security_calls == 1 && fake::status().last_error == BLE_HS_EAUTHEN && !fake::stored_keys);
        assert(fake::host_bond && fake::leftovers.size() == 3 && !fake::devices[1].host_bond);
        assert(fake::status().count == 1 && fake::saved_device(0) && !fake::saved_device(1));
    } else if (scenario == "key-gone-while-listening") {
        // The key goes while the remote is already listened for.
        fake::run_steps(1);
        fake::host_bond = false;
        fake::complete_connect();
        fake::run_steps(1);
        assert(!fake::security_calls && !fake::stored_keys && !fake::host_bond && fake::terminations.size() == 1);
        assert(!fake::remote().connected && fake::remote().last_error == BLE_REMOTE_KEY_MISSING);
        fake::disconnect(BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL));
        fake::run_steps(60);
        assert(fake::connects.size() == 1 && !fake::remote().waiting);
    } else if (scenario == "reconnect-setup-loss") {
        // A paired remote's link lost during setup counts as a failure, like
        // a ready link lost with an error, and reports why it ended.
        fake::run_steps(1);
        fake::security_loss = BLE_HS_HCI_ERR(BLE_ERR_REM_USER_CONN_TERM);
        fake::complete_connect();
        fake::run_steps(1);
        auto remote = fake::remote();
        assert(fake::security_calls == 1 && !remote.connected && remote.last_error == BLE_HS_ENOTCONN && remote.link_failed);
        fake::run_steps(1); // The first failure is retried at once.
        assert(fake::connects.size() == 2 && fake::remote().waiting);
        fake::disconnect_during_discovery = true;
        fake::complete_connect();
        fake::run_steps(1);
        remote = fake::remote();
        assert(fake::discovery_calls == 1 && remote.last_error == BLE_HS_ENOTCONN && !remote.link_failed);
        const auto lost = fake::now;
        fake::run_steps(2); // The second waits a tenth of a second.
        assert(fake::connects.size() == 3 && fake::connects[2].at == lost + 100000);
        fake::disconnect_during_discovery = false;
        // A remote that closes the link itself: its disconnect reason is the error.
        fake::security_loss = BLE_HS_HCI_ERR(BLE_ERR_AUTH_FAIL);
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::security_calls == 3 && fake::remote().last_error == BLE_HS_HCI_ERR(BLE_ERR_AUTH_FAIL));
        const auto refused = fake::now;
        fake::run_steps(2);
        assert(fake::connects.size() == 4 && fake::connects[3].at == refused + 200000);
    } else if (scenario == "reconnect-remote-asks-first") {
        // A paired remote that asks for security first is as welcome as any other.
        fake::remotes_ask_first = true;
        fake::run_steps(1);
        fake::complete_connect();
        const auto connected = fake::now;
        fake::run_steps(1);
        const auto remote = fake::remote();
        assert(remote.connected && !remote.last_error && fake::terminations.empty() && fake::warnings.empty());
        assert(fake::security_calls == 2 && fake::discovery_calls == 1);
        // The worker waits for the running encryption, and no longer.
        assert(fake::now >= connected + fake::encryption_us && fake::now < connected + fake::encryption_us + 100000);
        // A link that ends meanwhile is a lost link, not an endless wait.
        fake::disconnect();
        fake::run_steps(1);
        fake::complete_connect();
        const auto lost_at = fake::lose_link_at = fake::now + 100000;
        fake::run_steps(1);
        assert(!fake::remote().connected && fake::remote().last_error == BLE_HS_ENOTCONN);
        assert(fake::now >= lost_at && fake::now < lost_at + 100000 && fake::terminations.empty());
    } else if (scenario == "reconnect-encryption-fails") {
        // The encryption that the remote asked for fails without an event. The
        // worker gives it five seconds and then encrypts the link itself.
        fake::remotes_ask_first = fake::encryption_fails = true;
        fake::run_steps(1);
        fake::complete_connect();
        const auto connected = fake::now;
        fake::run_steps(1);
        assert(fake::remote().connected && !fake::remote().last_error && fake::terminations.empty());
        assert(fake::security_calls == 2 && fake::now >= connected + 5000000 && fake::now < connected + 5100000);
    } else if (scenario == "reconnect-encryption-stuck") {
        // It never ends: the link is closed after five seconds and tried again.
        fake::remotes_ask_first = true;
        fake::encryption_us = INT64_MAX / 2;
        fake::run_steps(1);
        fake::complete_connect();
        const auto connected = fake::now;
        fake::run_steps(1);
        assert(!fake::remote().connected && fake::remote().last_error == BLE_HS_HCI_ERR(BLE_ERR_CMD_DISALLOWED));
        assert(fake::security_calls == 2 && fake::terminations.size() == 1 && !fake::discovery_calls);
        assert(fake::now >= connected + 5000000 && fake::now < connected + 5100000);
        fake::disconnect();
        fake::remotes_ask_first = false;
        fake::run_steps(2);
        fake::complete_connect();
        fake::run_steps(1);
        assert(fake::remote().connected && !fake::remote().last_error);
    } else if (scenario == "pairing-remote-asks-first") {
        // NimBLE is pairing at the new remote's request; its result counts.
        fake::remotes_ask_first = fake::immediate_connect = true;
        const auto started = fake::now;
        open_peer(fake::peer);
        assert(fake::remote().connected && fake::saved_device(0) && fake::host_bond && !fake::status().last_error);
        assert(fake::security_calls == 1 && fake::terminations.empty() && fake::warnings.empty());
        assert(fake::now >= started + fake::encryption_us && fake::now < started + fake::encryption_us + 600000);
    } else if (scenario == "pairing-remote-asks-first-fails") {
        fake::remotes_ask_first = fake::immediate_connect = fake::encryption_fails = true;
        open_peer(fake::peer);
        assert(!fake::status().count && !fake::saved_device(0) && fake::status().last_error == BLE_HS_EAUTHEN);
        assert(fake::security_calls == 1 && fake::terminations.size() == 1 && !fake::host_bond);
    } else if (scenario == "pairing-remote-asks-first-stale-bond") {
        // NimBLE encrypts the link with the stale key, not a new one that it
        // would store. That is no pairing. The next attempt, without the
        // bond, is one.
        fake::remotes_ask_first = fake::immediate_connect = fake::host_bond = fake::controller_irk = true;
        open_peer(fake::peer);
        assert(!fake::status().count && !fake::saved_device(0) && fake::terminations.size() == 1 && !fake::host_bond);
        fake::disconnect();
        open_peer(fake::peer);
        assert(fake::remote().connected && fake::saved_device(0) && fake::host_bond && !fake::status().last_error);
    } else if (scenario == "late-due") {
        // A due time that passes while the worker computes its wait costs one
        // tick, never a wrapped wait of hours.
        remotes[0].retry_at = fake::now + 1000;
        fake::clock_jump = 10000000;
        fake::run_steps(1);
        assert(fake::connects.size() == 1 && fake::remote().waiting);
    } else assert(false);

    std::cout << "BLE transport " << scenario << " passed\n";
}
