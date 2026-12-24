/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

// Matter setup taking the shared radio from its other users. The real radio
// owner, BLE remote, Add Amity transport and controller run on one fake NimBLE
// host and a scripted clock. The host ends a cancelled connection attempt only
// when its event is delivered, later. The remote and radio owner tasks take
// turns on a timer, so they run whenever another task waits or works.
#include "sdkconfig.h"
#include "../components/radio_control/radio_control.cpp"
#include "../components/consortium/gatt_transport.cpp"
#include "../components/amity_matter/controller.hpp"
#include "app/server/Server.h"
#include "amity_matter_fakes.hpp"
#include "consortium_gatt_fixture.hpp"
#include "radio_sharing_remote.hpp"

namespace amity::radio {
namespace test {

using radio_sharing::remote_listening;

int64_t clock_ms() { return amity_fake::now_us() / 1000; }

// When each task runs next, unless a command wakes the remote first, and
// whether it is inside a turn. A turn that waits lets the others run.
int64_t remote_due = 0, radio_due = 0;
bool remote_running = false, radio_running = false;

void run_due_tasks() {
    if (!remote_running && (radio_sharing::remote_woken() || clock_ms() >= remote_due)) {
        remote_running = true;
        const int64_t wait = radio_sharing::remote_turn();
        remote_due = clock_ms() + wait;
        remote_running = false;
    }
    if (!radio_running && clock_ms() >= radio_due) {
        radio_running = true;
        try {
            worker(nullptr);
        } catch (const amity_fake::LeaveTask &) {
        }
        radio_running = false;
    }
    if (gatt::work_queue && uxQueueMessagesWaiting(gatt::work_queue)) run_worker();
}

// CHIP's advertiser and commissioning window. An attempt to open one first
// derives its verifier, holding the stack lock, and starts BLE advertising only
// then. That takes an ESP32-S3 0.8 to 1.4 s, while every other task runs on.
// The SDK turns advertising off again when the attempt fails.
bool window_open = false, chip_working = false;
// The fail-safe: armed from the moment the SDK accepts a phone's setup code
// until that phone's setup has finished or failed.
bool fail_safe = false;
int prepare_ms = 1000;
unsigned window = 0, attempts = 0, delays = 0;
// What an attempt meets instead: an armed fail-safe, a controller disabled
// meanwhile, or a window another controller opened meanwhile for the network
// only. The last two do not reach the SDK. network_window: one is open already.
enum class Meets { nothing, fail_safe, disabled, window } meets = Meets::nothing;
bool network_window = false;
// When the task adding an Amity ends, once cancelled.
int64_t adding_ends = 0;

CHIP_ERROR advertise(bool enabled) {
    CHECK(amity_fake::chip_stack_locked());
    return chip::DeviceLayer::ConnectivityMgr().SetBLEAdvertisingEnabled(enabled);
}
void close_window() {
    esp_matter::lock::ScopedChipStackLock lock(portMAX_DELAY);
    CHECK(window_open);
    window_open = false;
    ++window;
    CHECK(advertise(false) == CHIP_NO_ERROR);
}
esp_err_t open_window(uint16_t seconds) {
    esp_matter::lock::ScopedChipStackLock lock(portMAX_DELAY);
    ++attempts;
    if (meets == Meets::disabled) return ESP_ERR_INVALID_STATE;
    if (window_open || meets == Meets::window) return ESP_OK;
    if (meets == Meets::nothing) {
        CHECK(gatt::gatt_quiescent() && clock_ms() >= adding_ends);
        chip_working = true;
        amity_fake::advance_ms(prepare_ms);
        chip_working = false;
    }
    if (meets == Meets::fail_safe || advertise(true) != CHIP_NO_ERROR) {
        CHECK(advertise(false) == CHIP_NO_ERROR);
        return ESP_FAIL;
    }
    window_open = true;
    ble::after(int64_t(seconds) * 1000, [opened = window] {
        if (window_open && window == opened) close_window();
    });
    return ESP_OK;
}

// How long a setup link takes to close once terminated.
int link_close_ms = 0;

// A phone, or any other device in range, connected to the open window.
constexpr uint16_t device = 41;
// The controller reports each link to the wrapped HCI entry.
int on_matter_link(ble_gap_event *event, void *) {
    uint8_t connected[2 + 19] = {BLE_HCI_EVCODE_LE_META, 19, BLE_HCI_LE_SUBEV_CONN_COMPLETE, 0, device, 0,
                                 BLE_HCI_LE_CONN_COMPLETE_ROLE_SLAVE};
    uint8_t disconnected[2 + 4] = {BLE_HCI_EVCODE_DISCONN_CMP, 4, 0, device, 0, 0x13};
    if (event->type == BLE_GAP_EVENT_CONNECT) __wrap_ble_hs_hci_rx_evt(connected, nullptr);
    if (event->type == BLE_GAP_EVENT_DISCONNECT) __wrap_ble_hs_hci_rx_evt(disconnected, nullptr);
    return 0;
}

RadioReservation reservation() {
    Lock lock;
    return arbiter.reservation();
}
bool matter_owns() { return reservation().owner == RadioMode::matter_induction; }

void begin(std::size_t remotes) {
    install_platform();
    amity_seam::install<&chip::DeviceLayer::ConnectivityManager::SetBLEAdvertisingEnabled>(
        [](chip::DeviceLayer::ConnectivityManager &, bool enabled) {
            return __wrap__ZN4chip11DeviceLayer8Internal14BLEManagerImpl22_SetAdvertisingEnabledEb(nullptr, enabled);
        });
    amity_seam::install<&chip::CommissioningWindowManager::CloseCommissioningWindow>([](chip::CommissioningWindowManager &) {
        CHECK(amity_fake::chip_stack_locked());
        if (window_open) close_window();
    });
    amity_seam::install<&chip::CommissioningWindowManager::IsCommissioningWindowOpen>(
        [](const chip::CommissioningWindowManager &) {
            CHECK(amity_fake::chip_stack_locked());
            return window_open;
        });
    amity_seam::install<&chip::app::FailSafeContext::IsFailSafeFullyDisarmed>([](const chip::app::FailSafeContext &) {
        CHECK(amity_fake::chip_stack_locked());
        return !fail_safe;
    });
    amity_seam::install<&runtime_radio_hooks>([](RuntimeRadioHooks) {});
    // As in runtime.cpp: true once adding has ended and no owner's GAP
    // procedure runs.
    amity_seam::install<&runtime_cancel_radio_workflows>([] {
        gatt::gatt_server_close();
        gatt::gatt_client_disconnect();
        return clock_ms() >= adding_ends && gatt::gatt_quiescent();
    });
    // No task waits holding the stack lock or the radio mutex. While CHIP
    // works, the lock is its own and the waiting task another one.
    amity_fake::on_delay([](TickType_t ticks) {
        CHECK((chip_working || !amity_fake::chip_stack_locked()) && xSemaphoreGetMutexHolder(mutex) == nullptr);
        if (radio_running) {
            radio_due = clock_ms() + pdTICKS_TO_MS(ticks);
            throw amity_fake::LeaveTask{};
        }
        ++delays;
    });
    CHECK(gatt::gatt_register() == ESP_OK);
    CHECK(start() == ESP_OK);
    radio_sharing::start_remote(remotes);
    amity_matter::controller_enabled.store(true);
    amity_matter::started.store(true);
    static esp_timer_handle_t timer;
    esp_timer_create_args_t arguments{};
    arguments.callback = [](void *) { run_due_tasks(); };
    arguments.name = "tasks";
    CHECK(esp_timer_create(&arguments, &timer) == ESP_OK && esp_timer_start_periodic(timer, 1000) == ESP_OK);
    amity_fake::advance_ms(200);
    CHECK(remote_listening() == (remotes != 0) && reservation().owner == RadioMode::operational);
}

// "Start pairing" in the admin page. Checks the result, how long the request
// waits for the radio, and what holds the radio then. The SDK asks once.
void start_pairing(int64_t wait_ms) {
    const int64_t pressed = clock_ms();
    attempts = 0;
    CHECK(amity_matter_open_commissioning(300) == ESP_OK);
    CHECK(attempts == 1 && clock_ms() - pressed <= wait_ms + prepare_ms);
    CHECK(window_open && ble::advertising() && matter_owns() && !remote_listening());
}
// The remotes are listened for again soon after Matter gives the radio back.
void listens_again() {
    amity_fake::advance_ms(800);
    CHECK(!window_open && !ble::advertising() && reservation().owner == RadioMode::operational && remote_listening());
}

// Setup opens while paired remotes sleep, whatever the two tasks are about to
// do, however long the controller takes to end the pending connection and
// however long the SDK then takes to ask for the radio.
void sleeping_remotes() {
    begin(2);
    for (const int cancel_ms : {1, 40, 99, 100, 101, 350}) {
        ble::connect_cancel_delay(cancel_ms);
        // Steps prime to both periods spread the two phases against each other.
        for (int step = 0; step < 25; ++step) {
            remote_due = clock_ms() + step * 83 % 500;
            radio_due = clock_ms() + step * 37 % 100;
            prepare_ms = 800 + step * 25;
            start_pairing(cancel_ms + 100);
            close_window();
            listens_again();
        }
    }
}

// Without a paired remote nothing holds the radio.
void no_remote() {
    begin(0);
    start_pairing(0);
    CHECK(delays == 0);
}

// "Stop" and at once "Start pairing" again, before Matter has given the radio
// back or while remotes are about to be listened for.
void start_again() {
    begin(1);
    start_pairing(100);
    for (int gap = 0; gap < 700; gap += 13) {
        close_window();
        amity_fake::advance_ms(gap);
        start_pairing(300);
    }
    close_window();
    listens_again();
}

// A second request changes nothing about the open window.
void already_open() {
    begin(1);
    start_pairing(100);
    CHECK(amity_matter_open_commissioning(300) == ESP_OK && attempts == 1);
    amity_fake::advance_ms(10000);
    CHECK(window_open && ble::advertising() && matter_owns() && !remote_listening());
}

// Neither does it take the radio when a controller has opened a window, which
// uses the network only.
void network_window_open() {
    begin(1);
    network_window = true;
    CHECK(amity_matter_open_commissioning(300) == ESP_OK && attempts == 0);
    CHECK(remote_listening() && ble::count("ble_gap_conn_cancel") == 0);
}

// The remotes are listened for again when the attempt does not use the radio.
template <Meets what, esp_err_t result> void radio_unused() {
    begin(1);
    meets = what;
    CHECK(amity_matter_open_commissioning(300) == result && attempts == 1);
    listens_again();
    meets = Meets::nothing;
    start_pairing(100);
}

// The remotes are not listened for while the window is open, and are again
// once it expires.
void window_expires() {
    begin(1);
    start_pairing(200);
    for (int second = 0; second < 299; ++second) {
        amity_fake::advance_ms(1000);
        CHECK(window_open && matter_owns() && !remote_listening());
    }
    amity_fake::advance_ms(1000);
    listens_again();
}

// A phone commissions over BLE. It can take most of the window until the SDK
// accepts its setup code, which disables advertising, and then continues after
// the window has expired. The SDK closes its link when setup has finished or
// failed, and only then are the remotes listened for.
void phone_connects() {
    begin(1);
    start_pairing(200);
    ble::accept(device);
    amity_fake::advance_ms(290000);
    CHECK(window_open && ble::linked(device));
    {
        esp_matter::lock::ScopedChipStackLock lock(portMAX_DELAY);
        CHECK(advertise(false) == CHIP_NO_ERROR);
        fail_safe = true;
    }
    amity_fake::advance_ms(5000);
    CHECK(window_open && ble::linked(device) && matter_owns() && !remote_listening());
    amity_fake::advance_ms(60000);
    CHECK(!window_open && ble::linked(device) && matter_owns() && !remote_listening());
    {
        esp_matter::lock::ScopedChipStackLock lock(portMAX_DELAY);
        fail_safe = false;
        CHECK(ble_gap_terminate(device, BLE_ERR_REM_USER_CONN_TERM) == 0);
    }
    listens_again();
}

// A device that starts no setup connects and stays. The SDK leaves its link
// open when the window closes, by "Stop" or because it expires. The remotes
// are listened for again all the same, and the radio is free for adding an
// Amity or pairing a remote.
template <bool expires> void silent_device() {
    begin(1);
    start_pairing(200);
    ble::accept(device);
    amity_fake::advance_ms(299000);
    CHECK(window_open && ble::linked(device) && matter_owns() && !remote_listening());
    if (expires) amity_fake::advance_ms(1000);
    else close_window();
    listens_again();
    CHECK(!ble::linked(device));
    uint64_t generation = 0;
    if (expires) CHECK(reserve_consortium(false, generation) == ESP_OK);
    else CHECK(ble_remote_start_pairing(20) == ESP_OK);
}

// A pending connection that does not end is given up on after three seconds,
// without asking the SDK. Matter keeps nothing, and the remotes are listened
// for once it has ended.
void cancel_stuck() {
    begin(1);
    ble::connect_cancel_delay(8000);
    const int64_t pressed = clock_ms();
    CHECK(amity_matter_open_commissioning(300) == ESP_ERR_TIMEOUT);
    CHECK(clock_ms() - pressed == 3000 && attempts == 0);
    CHECK(amity_fake::logged("Bluetooth stayed busy"));
    amity_fake::advance_ms(pressed + 7990 - clock_ms());
    CHECK(ble_gap_conn_active() && !remote_listening() && ble::count("ble_gap_connect") == 1);
    ble::connect_cancel_delay(0);
    amity_fake::advance_ms(20);
    listens_again();
    start_pairing(100);
}

// Unpair while setup is open forgets the remote at once. The controller, which
// refuses its part meanwhile, follows as soon as setup has ended.
void unpair_during_setup() {
    begin(2);
    start_pairing(200);
    radio_sharing::unpair_remote();
    amity_fake::advance_ms(10);
    CHECK(radio_sharing::remotes_paired() == 1 && radio_sharing::controller_has_unpaired_key());
    amity_fake::advance_ms(290000);
    CHECK(window_open && radio_sharing::controller_has_unpaired_key());
    close_window();
    listens_again();
    CHECK(!radio_sharing::controller_has_unpaired_key() && radio_sharing::remotes_paired() == 1);
}

// Setup takes the radio from a remote's pairing search.
void pairing_search() {
    begin(1);
    CHECK(ble_remote_start_pairing(20) == ESP_OK);
    amity_fake::advance_ms(600);
    CHECK(ble::scanning() && reservation().owner == RadioMode::remote_pairing);
    start_pairing(200);
    CHECK(!ble::scanning());
    amity_fake::advance_ms(30000);
    CHECK(window_open && matter_owns() && !ble::scanning() && radio_sharing::remotes_paired() == 1);
    close_window();
    listens_again();
}

// Setup takes the radio from a remote that is being connected, or secured on a
// link that takes its supervision timeout to close because the remote has gone.
template <bool secured> void pairing_link() {
    begin(1);
    ble::connect_cancel_delay(30);
    CHECK(ble_remote_start_pairing(20) == ESP_OK);
    amity_fake::advance_ms(600);
    if (secured) {
        link_close_ms = 2560;
        ble::connect_outcome({});
    } else {
        ble::connect_outcome({5000, 0, 31, -1, -1, {}});
    }
    radio_sharing::remote_advertises();
    bool opened = false;
    ble::after(700, [&] {
        CHECK(remote_running && radio_sharing::linked(31) == secured && ble_gap_conn_active() != secured);
        start_pairing(secured ? 2800 : 200);
        opened = true;
    });
    amity_fake::advance_ms(5000);
    CHECK(opened && window_open && matter_owns() && radio_sharing::remotes_paired() == 1);
    close_window();
    listens_again();
}

// Setup takes the radio from this Amity waiting to be added. When it is then
// refused before it uses the radio, the remotes are listened for again.
template <bool refused> void adding_window() {
    begin(1);
    ble::connect_cancel_delay(30);
    uint64_t generation = 0;
    CHECK(reserve_consortium(false, generation) == ESP_OK && !remote_listening());
    CHECK(gatt::gatt_server_open(generation, model::OctopusId::parse("0123456789abcdef0123456789abcdef").value(),
                                 [](std::string_view, std::string &) { return ESP_OK; }) == ESP_OK);
    CHECK(ble::advertising());
    if (refused) {
        meets = Meets::disabled;
        CHECK(amity_matter_open_commissioning(300) == ESP_ERR_INVALID_STATE && attempts == 1);
    } else {
        start_pairing(200);
        close_window();
    }
    listens_again();
}

// Another hold of the button starts the window for adding this Amity again,
// although a device that is not an Amity is connected to it and keeps it from
// being found. The remotes are not listened for in between.
void adding_window_again() {
    begin(1);
    ble::connect_cancel_delay(30);
    const auto hold = [](uint64_t &generation) {
        CHECK(reserve_consortium(false, generation) == ESP_OK && !remote_listening());
        CHECK(gatt::gatt_server_open(generation, model::OctopusId::parse("0123456789abcdef0123456789abcdef").value(),
                                     [](std::string_view, std::string &) { return ESP_OK; }) == ESP_OK);
        CHECK(ble::advertising() && reservation().owner == RadioMode::consortium_candidate);
    };
    uint64_t first = 0, second = 0;
    hold(first);
    ble::accept(41);
    amity_fake::advance_ms(5000);
    CHECK(!ble::advertising() && ble::linked(41));
    // As in runtime.cpp: the window closes at once, and its radio is returned
    // once no owner's GAP procedure runs.
    static uint64_t returned = 0;
    amity_seam::install<&runtime_end_enrollment>([] {
        gatt::gatt_server_close();
        returned = reservation().generation;
        return true;
    });
    const int64_t pressed = clock_ms();
    ble::after(100, [] {
        CHECK(gatt::gatt_quiescent());
        release(returned);
    });
    hold(second);
    CHECK(returned == first && second > first && !ble::linked(41) && clock_ms() - pressed <= 500);
    // The first window's end no longer closes anything.
    release(first);
    CHECK(reservation().generation == second && ble::advertising());
}

// Setup takes the radio from this Amity searching for or connecting to another
// one, which fails that step. Adding keeps the radio until its procedures and
// its task have ended.
template <bool connecting> void adding_client() {
    begin(1);
    ble::connect_cancel_delay(250);
    uint64_t generation = 0;
    CHECK(reserve_consortium(true, generation) == ESP_OK);
    const auto found = discover_one(generation, advert("A-abcdef", 42));
    CHECK(ble::scanning());
    if (connecting) {
        ble::connect_outcome({5000, 0, 31, -1, -1, {}});
        unsigned reached = 0;
        ble::after(700, [&] {
            CHECK(ble_gap_conn_active());
            start_pairing(300);
            ++reached;
        });
        ble::after(900, [&] {
            CHECK(ble_gap_conn_active() && reservation().owner == RadioMode::consortium_inviter);
            ++reached;
        });
        CHECK(gatt::gatt_client_connect_candidate(found.front().token, generation) == ESP_FAIL && reached == 2);
    } else {
        adding_ends = clock_ms() + 150;
        start_pairing(250);
        CHECK(!ble::scanning());
    }
    close_window();
    listens_again();
}

// Adding was cancelled and has returned the radio, but its task still ends.
void adding_ending() {
    begin(0);
    adding_ends = clock_ms() + 150;
    start_pairing(250);
}

// Adding has ended this moment, and the radio owner has yet to resume remotes.
void adding_released() {
    begin(1);
    uint64_t generation = 0;
    CHECK(reserve_consortium(true, generation) == ESP_OK);
    release(generation);
    CHECK(reservation().owner == RadioMode::transition && !remote_listening());
    start_pairing(200);
    close_window();
    listens_again();
}

// Adding an Amity takes the radio from an open window, which ends with its
// advertising. It opens again only when asked: once adding has been cancelled,
// or while it still holds the radio.
template <bool inviter, bool cancelled> void adding_ends_window() {
    begin(1);
    start_pairing(200);
    uint64_t generation = 0;
    CHECK(reserve_consortium(inviter, generation) == ESP_OK);
    CHECK(!window_open && !ble::advertising() && !remote_listening() && reservation().generation == generation);
    if (cancelled) {
        release(generation);
        listens_again();
    }
    start_pairing(200);
    close_window();
    listens_again();
}

}  // namespace test
}  // namespace amity::radio

namespace radio_sharing {

using namespace amity::radio::test;

// The remote's connection attempts on the shared host. A sleeping remote never
// answers; the accept list attempt waits for it until cancelled.
int connect(bool accept_list, int32_t duration_ms, ConnectEvents events) {
    static ConnectEvents current;
    if (accept_list) ble::connect_outcome({-1, 0, 31, -1, -1, {}});
    const ble_addr_t peer = ble::address(7);
    ble_gap_conn_params params{};
    params.itvl_max = 40;
    params.supervision_timeout = 256;
    const ConnectEvents previous = current;
    current = events;
    const int rc = ble_gap_connect(BLE_OWN_ADDR_PUBLIC, &peer, duration_ms, &params, [](ble_gap_event *event, void *) {
        const ConnectEvents target = current;
        if (event->type == BLE_GAP_EVENT_CONNECT)
            target.connected(event->connect.status, event->connect.conn_handle, target.context);
        else if (event->type == BLE_GAP_EVENT_DISCONNECT)
            target.disconnected(event->disconnect.reason, event->disconnect.conn.conn_handle, target.context);
        return 0;
    }, nullptr);
    if (rc) current = previous;
    return rc;
}
int scan(int32_t duration_ms) {
    ble_gap_disc_params params{};
    return ble_gap_disc(BLE_OWN_ADDR_PUBLIC, duration_ms, &params, [](ble_gap_event *, void *) { return 0; }, nullptr);
}
int terminate(uint16_t handle) {
    static bool closing = false;
    CHECK(ble::linked(handle));
    if (closing) return BLE_HS_EALREADY;
    closing = true;
    ble::after(link_close_ms, [handle] {
        closing = false;
        ble::disconnect(handle, BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL));
    });
    return 0;
}
bool linked(uint16_t handle) { return ble::linked(handle); }

}  // namespace radio_sharing

namespace amity_matter::chip_port {

// Stands in for amity_matter.cpp, holding the stack lock.
bool commissioning_open() {
    using namespace amity::radio::test;
    esp_matter::lock::ScopedChipStackLock lock(portMAX_DELAY);
    return window_open || network_window;
}
esp_err_t open_commissioning(uint16_t seconds) { return amity::radio::test::open_window(seconds); }

bool schedule(void (*)(intptr_t)) { amity_test::fail(__FILE__, __LINE__, "schedule"); }
void report(Attribute) { amity_test::fail(__FILE__, __LINE__, "report"); }
void with_stack_lock(void (*)()) { amity_test::fail(__FILE__, __LINE__, "with_stack_lock"); }
bool fail_safe_disarmed() { amity_test::fail(__FILE__, __LINE__, "fail_safe_disarmed"); }
bool has_fabric() { amity_test::fail(__FILE__, __LINE__, "has_fabric"); }
bool station_provisioned() { amity_test::fail(__FILE__, __LINE__, "station_provisioned"); }
bool station_connected() { amity_test::fail(__FILE__, __LINE__, "station_connected"); }
bool commit_wifi() { amity_test::fail(__FILE__, __LINE__, "commit_wifi"); }
bool station_has_address() { amity_test::fail(__FILE__, __LINE__, "station_has_address"); }
bool release_stored_network() { amity_test::fail(__FILE__, __LINE__, "release_stored_network"); }
void stop_dns_sd() { amity_test::fail(__FILE__, __LINE__, "stop_dns_sd"); }
void unregister_attribute_access() { amity_test::fail(__FILE__, __LINE__, "unregister_attribute_access"); }
void shutdown_server() { amity_test::fail(__FILE__, __LINE__, "shutdown_server"); }

}  // namespace amity_matter::chip_port

namespace amity_matter {
void stop_apple_fabric_cleanup() { amity_test::fail(__FILE__, __LINE__, "stop_apple_fabric_cleanup"); }
}  // namespace amity_matter
extern "C" void __real__ZN4chip3app11DnssdServer11StartServerEv(void *) {
    amity_test::fail(__FILE__, __LINE__, "DnssdServer::StartServer");
}

// The CHIP BLE manager's advertising switch, which the firmware wraps.
extern "C" CHIP_ERROR __real__ZN4chip11DeviceLayer8Internal14BLEManagerImpl22_SetAdvertisingEnabledEb(void *, bool enabled) {
    if (!enabled) {
        ble_gap_adv_stop();
        return CHIP_NO_ERROR;
    }
    if (ble::advertising()) return CHIP_NO_ERROR;
    ble_gap_adv_params params{};
    const int rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, nullptr, BLE_HS_FOREVER, &params,
                                     amity::radio::test::on_matter_link, nullptr);
    CHECK(rc == 0);
    return CHIP_NO_ERROR;
}
extern "C" int __real_ble_hs_hci_rx_evt(uint8_t *, void *) { return 0; }

int main(int argc, char **argv) {
    using namespace amity::radio::test;
    return finish(amity_test::run(argc, argv,
                                  {{"sleeping-remotes", sleeping_remotes},
                                   {"no-remote", no_remote},
                                   {"start-again", start_again},
                                   {"already-open", already_open},
                                   {"network-window", network_window_open},
                                   {"fail-safe-armed", radio_unused<Meets::fail_safe, ESP_FAIL>},
                                   {"disabled-meanwhile", radio_unused<Meets::disabled, ESP_ERR_INVALID_STATE>},
                                   {"opened-meanwhile", radio_unused<Meets::window, ESP_OK>},
                                   {"window-expires", window_expires},
                                   {"phone-connects", phone_connects},
                                   {"silent-device-stop", silent_device<false>},
                                   {"silent-device-expiry", silent_device<true>},
                                   {"cancel-stuck", cancel_stuck},
                                   {"unpair-during-setup", unpair_during_setup},
                                   {"pairing-search", pairing_search},
                                   {"pairing-connect", pairing_link<false>},
                                   {"pairing-security", pairing_link<true>},
                                   {"adding-window", adding_window<false>},
                                   {"adding-window-refused", adding_window<true>},
                                   {"adding-window-again", adding_window_again},
                                   {"adding-scan", adding_client<false>},
                                   {"adding-connect", adding_client<true>},
                                   {"adding-ending", adding_ending},
                                   {"adding-released", adding_released},
                                   {"adding-cancelled-candidate", adding_ends_window<false, true>},
                                   {"adding-cancelled-inviter", adding_ends_window<true, true>},
                                   {"adding-reopened-candidate", adding_ends_window<false, false>},
                                   {"adding-reopened-inviter", adding_ends_window<true, false>}}));
}
