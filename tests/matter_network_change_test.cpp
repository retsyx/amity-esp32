/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

// A home app gives a board that is out of reach of its stored Wi-Fi network
// another one. The pinned SDK's own Wi-Fi driver runs here, with Amity's
// controller.cpp and consortium_network.cpp, on a flash that keeps its content
// over a restart and can lose power before any write. The scenarios check
// which network the board joins, and that the old one is given up only for a
// home that completed.
#include "matter_wifi_driver_sdk.h"
#include "../components/amity_matter/consortium_network.cpp"
#include "amity_matter_fakes.hpp"
#include "core_fakes.hpp"
#include "scenario_main.hpp"
#include "seams.hpp"
#include <exception>
#include <functional>
#include <map>
#include <string>

namespace change_test {

using Driver = chip::DeviceLayer::NetworkCommissioning::ESPWiFiDriver;

struct PowerLoss {};

// Everything that survives a restart. The write numbered power_fails_at, from
// 1, does not happen: the power goes just before it.
struct Flash {
    std::map<std::string, std::string> store;
    wifi_config_t station{};
    bool paired = false;
    unsigned writes = 0, power_fails_at = 0;
    bool store_broken = false;

    void write() {
        if (++writes == power_fails_at) throw PowerLoss{};
    }
} flash;

// Networks in range and their passwords, and the station.
std::map<std::string, std::string> air;
std::string joined;
bool fail_safe_armed = false;
// DHCP has not answered yet.
bool address_pending = false;

std::string stored_name() {
    const auto *name = reinterpret_cast<const char *>(flash.station.sta.ssid);
    return {name, strnlen(name, sizeof(flash.station.sta.ssid))};
}
std::string stored_password() {
    const auto *password = reinterpret_cast<const char *>(flash.station.sta.password);
    return {password, strnlen(password, sizeof(flash.station.sta.password))};
}
void store_network(const std::string &name, const std::string &password) {
    flash.station = {};
    std::memcpy(flash.station.sta.ssid, name.data(), name.size());
    std::memcpy(flash.station.sta.password, password.data(), password.size());
}

// Runs fn as the CHIP task. A power loss there leaves the task first.
void chip(const std::function<void()> &fn) {
    std::exception_ptr lost;
    amity_fake::run_as_chip_task([&] {
        try {
            fn();
        } catch (const PowerLoss &) {
            lost = std::current_exception();
        }
    });
    if (lost) std::rethrow_exception(lost);
}

// The station joins its stored network when that is in range.
void settle() {
    const auto network = air.find(stored_name());
    if (!joined.empty() && !air.count(joined)) joined.clear();
    if (!joined.empty() || network == air.end() || network->second != stored_password()) return;
    joined = network->first;
    chip([] { Driver::GetInstance().OnConnectWiFiNetwork(); });
}

void boot() {
    joined.clear();
    fail_safe_armed = false;
    chip([] {
        while (!amity_fake::chip_timers().empty()) {
            const auto timer = amity_fake::chip_timers().front();
            chip::DeviceLayer::SystemLayer().CancelTimer(timer.callback, timer.context);
        }
        Driver::GetInstance() = Driver();
        CHECK(Driver::GetInstance().Init(nullptr) == CHIP_NO_ERROR);
    });
    settle();
}

// A board that starts with a stored network.
void begin(const std::string &name = "old", const std::string &password = "old-password") {
    amity_seam::install<&esp_wifi_get_config>([](wifi_interface_t, wifi_config_t *config) {
        *config = flash.station;
        return ESP_OK;
    });
    amity_seam::install<&esp_netif_get_handle_from_ifkey>([](const char *) { return reinterpret_cast<esp_netif_t *>(1); });
    amity_seam::install<&esp_netif_is_netif_up>([](esp_netif_t *) { return true; });
    amity_seam::install<&esp_netif_get_ip_info>([](esp_netif_t *, esp_netif_ip_info_t *info) {
        info->ip.addr = joined.empty() || address_pending ? 0 : 0x0201a8c0;
        return ESP_OK;
    });
    amity_matter::started.store(true);
    flash = Flash();
    store_network(name, password);
    boot();
    flash.writes = 0;
}

// What a home app does over Bluetooth, once it has proven the setup code.
void session() {
    fail_safe_armed = true;
    chip([] { amity_matter::commissioning_session_started(); });
}
chip::ByteSpan bytes(const std::string &text) { return {reinterpret_cast<const uint8_t *>(text.data()), text.size()}; }
Status add(const std::string &name, const std::string &password) {
    Status status{};
    chip([&] {
        char debug[8];
        chip::MutableCharSpan text(debug);
        uint8_t index = 0;
        status = Driver::GetInstance().AddOrUpdateNetwork(bytes(name), bytes(password), text, index);
    });
    return status;
}
struct Result final : Driver::ConnectCallback {
    bool called = false;
    Status status{};
    void OnResult(Status result, chip::CharSpan, int32_t) override {
        CHECK(!called);
        called = true;
        status = result;
    }
} result;
void connect(const std::string &name) {
    result = Result();
    chip([&] { Driver::GetInstance().ConnectNetwork(bytes(name), &result); });
    settle();
}
// The connect timeout passes, if one is running.
bool time_out() {
    const auto timers = amity_fake::chip_timers();
    CHECK(timers.size() <= 1);
    if (timers.empty()) return false;
    chip([&] {
        chip::DeviceLayer::SystemLayer().CancelTimer(timers[0].callback, timers[0].context);
        timers[0].callback(nullptr, timers[0].context);
    });
    return true;
}
Status join(const std::string &name) {
    connect(name);
    if (!result.called) CHECK(time_out());
    CHECK(result.called);
    return result.status;
}
void complete() {
    flash.write();
    flash.paired = true;
    chip([] { CHECK(Driver::GetInstance().CommitConfiguration() == CHIP_NO_ERROR); });
    fail_safe_armed = false;
}
// The fail-safe's expiry reaches the SDK's network cluster, which goes back to
// the old network, and Amity, in either order.
bool amity_first = false;
void expire() {
    chip([] {
        if (amity_first) amity_matter::chip_port::end_connect_attempt();
        CHECK(Driver::GetInstance().RevertConfiguration() == CHIP_NO_ERROR);
        if (!amity_first) amity_matter::chip_port::end_connect_attempt();
    });
    fail_safe_armed = false;
    settle();
}

// The board keeps this network, and no backup of another one. A password left
// from a backup that lost power halfway is no backup: the next one replaces it.
bool stores(const std::string &name, const std::string &password) {
    return !flash.store.count("wifi-ssid") && stored_name() == name && stored_password() == password;
}

// The board moved: its network is gone. The home app's network replaces it.
void another_network() {
    air = {{"new", "new-password"}};
    begin();
    CHECK(joined.empty() && flash.writes == 0);
    session();
    CHECK(add("new", "new-password") == Status::kSuccess);
    CHECK(join("new") == Status::kSuccess && joined == "new");
    complete();
    CHECK(stores("new", "new-password"));
    // Another home's session that fails later changes nothing.
    session();
    expire();
    CHECK(joined == "new" && stores("new", "new-password"));
    air["old"] = "old-password";
    boot();
    CHECK(joined == "new" && stores("new", "new-password"));
}

// Every way to give up returns to the old network, without a restart. The same
// window then accepts another attempt.
void abandoned() {
    const std::vector<std::function<void()>> attempts{
        [] {},
        [] { CHECK(add("new", "new-password") == Status::kSuccess); },
        [] {
            CHECK(add("new", "mistyped") == Status::kSuccess);
            CHECK(join("new") == Status::kOtherConnectionFailure && stored_name().empty());
        },
        [] {
            CHECK(add("new", "new-password") == Status::kSuccess);
            CHECK(join("new") == Status::kSuccess && joined == "new");
        }};
    for (const auto &attempt : attempts) {
        air = {{"new", "new-password"}};
        begin();
        session();
        attempt();
        expire();
        CHECK(stores("old", "old-password") && joined != "new");
        air["old"] = "old-password";
        settle();
        CHECK(joined == "old");
        air.erase("old");
        settle();
        session();
        CHECK(add("new", "new-password") == Status::kSuccess && join("new") == Status::kSuccess);
        complete();
        CHECK(stores("new", "new-password") && joined == "new");
    }
}

// The home app gives up while the board still tries its network. The driver's
// connect timeout must not take the old network, which has no backup by then,
// and another attempt works at once. The name may be the old network's own.
void abandoned_connecting() {
    for (const std::string name : {"new", "old"}) {
        for (const bool first : {false, true}) {
            const auto give_up = [&] {
                amity_first = first;
                air = {{name, "new-password"}};
                begin();
                session();
                CHECK(add(name, "mistyped") == Status::kSuccess);
                connect(name);
                CHECK(!result.called && stored_password() == "mistyped");
                expire();
                CHECK(stores("old", "old-password") && joined.empty());
            };
            give_up();
            time_out();
            CHECK(stores("old", "old-password"));
            air["old"] = "old-password";
            settle();
            CHECK(joined == "old");
            boot();
            CHECK(joined == "old" && stores("old", "old-password"));

            give_up();
            session();
            CHECK(add(name, "new-password") == Status::kSuccess && join(name) == Status::kSuccess);
            complete();
            CHECK(!time_out());
            boot();
            CHECK(joined == name && stores(name, "new-password"));
        }
    }
}

// An Add joins the main's network while a home app's session still runs. When
// that session ends, the driver goes back to the old network, which is in range
// again and gives an address. The Add must not keep it as the main's.
void session_ends_during_add() {
    amity::consortium::RuntimeNetworkHooks hooks;
    amity_seam::install<&amity::consortium::runtime_network_hooks>(
        [&](amity::consortium::RuntimeNetworkHooks captured) { hooks = std::move(captured); });
    amity_seam::install<&esp_ptr_internal>([](const void *) { return true; });
    amity_fake::chip_work(amity_fake::ChipWork::immediate);
    CHECK(install_consortium_network_hooks() == ESP_OK);
    const auto at = [](uint64_t seconds, void (*event)(void *)) {
        esp_timer_handle_t timer = nullptr;
        const esp_timer_create_args_t args{event, nullptr, ESP_TIMER_TASK, "event", false};
        CHECK(esp_timer_create(&args, &timer) == ESP_OK && esp_timer_start_once(timer, seconds * 1000000) == ESP_OK);
    };
    const auto session_ends = [](void *) {
        air["old"] = "old-password";
        expire();
        CHECK(joined == "old");
        address_pending = false;
    };
    for (const bool first : {false, true}) {
        amity_first = first;
        for (const bool before_address : {true, false}) {
            air.clear();
            begin();
            session();
            address_pending = before_address;
            at(2, [](void *) {
                air["main"] = "main-password";
                settle();
                CHECK(joined == "main");
            });
            if (before_address) at(3, session_ends);
            CHECK(hooks.stage_connect("main", "main-password") == (before_address ? ESP_ERR_TIMEOUT : ESP_OK));
            if (!before_address) {
                CHECK(joined == "main");
                session_ends(nullptr);
                CHECK(hooks.commit() == ESP_ERR_INVALID_STATE);
                CHECK(hooks.rollback() == ESP_OK);
            }
            CHECK(joined == "old" && stores("old", "old-password"));
            boot();
            CHECK(joined == "old");
        }
    }
    // A session that ended before the Add, and one that ends after it, change
    // nothing.
    air.clear();
    begin();
    session();
    expire();
    at(2, [](void *) {
        air["main"] = "main-password";
        settle();
    });
    CHECK(hooks.stage_connect("main", "main-password") == ESP_OK && hooks.commit() == ESP_OK);
    session();
    expire();
    CHECK(joined == "main" && stores("main", "main-password"));
}

// Power fails before any one write of a session, and again during the restart
// after it. Until a home completes, the board goes back to the old network.
// Once the home is paired, it keeps the old or the new one.
void power_loss() {
    struct Story {
        const char *password;
        void (*ending)();
        unsigned losses;
    } stories[]{{"new-password", complete, 0}, {"new-password", expire, 0}, {"mistyped", expire, 0}};
    // Runs the story until the power fails before the given write. False: the
    // story ended first.
    const auto loses_power = [](const Story &story, unsigned write) {
        air = {{"new", "new-password"}};
        begin();
        flash.power_fails_at = write;
        try {
            session();
            CHECK(add("new", story.password) == Status::kSuccess);
            join("new");
            story.ending();
        } catch (const PowerLoss &) {
            return true;
        }
        return false;
    };
    for (auto &story : stories) {
        for (unsigned write = 1; loses_power(story, write); ++write) {
            ++story.losses;
            for (unsigned next = 1;; ++next) {
                if (next > 1) CHECK(loses_power(story, write));
                air["old"] = "old-password";
                flash.writes = 0;
                flash.power_fails_at = next;
                bool again = false;
                try {
                    boot();
                } catch (const PowerLoss &) {
                    again = true;
                }
                flash.power_fails_at = 0;
                if (again) boot();
                CHECK(stores("old", "old-password") || (flash.paired && stores("new", "new-password")));
                CHECK(joined == stored_name());
                if (!again) break;
            }
        }
        // The backup, the driver's changes to the station and the ending.
        CHECK(story.losses >= 6);
    }
}

// A connected board keeps its network and refuses another one, as before, also
// while it waits for its address. Nothing is written until the home app adds a
// network.
void connected() {
    for (const bool pending : {false, true}) {
        air = {{"old", "old-password"}, {"new", "new-password"}};
        begin();
        CHECK(joined == "old");
        address_pending = pending;
        session();
        address_pending = false;
        CHECK(flash.writes == 0 && add("new", "new-password") == Status::kBoundsExceeded);
        CHECK(flash.writes == 0 && add("old", "old-password") == Status::kSuccess && join("old") == Status::kSuccess);
        complete();
        CHECK(stores("old", "old-password") && joined == "old");
    }
}

// Wi-Fi was away only for a moment. The home app's same network is accepted
// without another connection, and a session without a network changes nothing.
void briefly_away() {
    for (const bool adds : {true, false}) {
        air = {{"new", "new-password"}};
        begin();
        session();
        air["old"] = "old-password";
        settle();
        CHECK(joined == "old");
        if (adds) CHECK(add("old", "old-password") == Status::kSuccess && join("old") == Status::kSuccess);
        if (adds) complete();
        else expire();
        CHECK(joined == "old" && stores("old", "old-password"));
        boot();
        CHECK(joined == "old");
    }
}

// The network has a new password: the home app's one replaces the old one.
void new_password() {
    air = {{"old", "changed"}};
    begin();
    CHECK(joined.empty());
    session();
    CHECK(add("old", "changed") == Status::kSuccess && join("old") == Status::kSuccess);
    complete();
    boot();
    CHECK(joined == "old" && stores("old", "changed"));
}

// A paired home manages the network itself, so a session for another home
// changes nothing.
void paired_home() {
    air = {{"new", "new-password"}};
    begin();
    flash.paired = true;
    session();
    CHECK(flash.writes == 0 && add("new", "new-password") == Status::kBoundsExceeded);
    expire();
    CHECK(flash.writes == 0 && stores("old", "old-password"));
}

// A board without a network needs no room made.
void first_network() {
    air = {{"new", "new-password"}};
    begin("", "");
    session();
    CHECK(flash.writes == 0 && add("new", "new-password") == Status::kSuccess && join("new") == Status::kSuccess);
    complete();
    CHECK(stores("new", "new-password"));
}

// Without a backup the old network stays, and the log says so.
void no_backup() {
    air = {{"new", "new-password"}};
    begin();
    flash.store_broken = true;
    session();
    CHECK(amity_fake::logged("Stored Wi-Fi network could not be released"));
    CHECK(add("new", "new-password") == Status::kBoundsExceeded);
    flash.store_broken = false;
    expire();
    CHECK(stored_name() == "old" && stored_password() == "old-password");
}

}  // namespace change_test

// The controller's port, for the calls a new session makes. The network calls
// are consortium_network.cpp's.
namespace amity_matter {
namespace chip_port {
bool fail_safe_disarmed() { return !change_test::fail_safe_armed; }
bool has_fabric() { return change_test::flash.paired; }
bool station_connected() { return !change_test::joined.empty(); }
bool commissioning_open() { amity_test::fail(__FILE__, __LINE__, "commissioning_open"); }
esp_err_t open_commissioning(uint16_t) { amity_test::fail(__FILE__, __LINE__, "open_commissioning"); }
bool schedule(void (*)(intptr_t)) { amity_test::fail(__FILE__, __LINE__, "schedule"); }
void report(Attribute) { amity_test::fail(__FILE__, __LINE__, "report"); }
void with_stack_lock(void (*)()) { amity_test::fail(__FILE__, __LINE__, "with_stack_lock"); }
bool station_provisioned() { amity_test::fail(__FILE__, __LINE__, "station_provisioned"); }
bool commit_wifi() { amity_test::fail(__FILE__, __LINE__, "commit_wifi"); }
void stop_dns_sd() { amity_test::fail(__FILE__, __LINE__, "stop_dns_sd"); }
void unregister_attribute_access() { amity_test::fail(__FILE__, __LINE__, "unregister_attribute_access"); }
void shutdown_server() { amity_test::fail(__FILE__, __LINE__, "shutdown_server"); }
}  // namespace chip_port
void stop_apple_fabric_cleanup() { amity_test::fail(__FILE__, __LINE__, "stop_apple_fabric_cleanup"); }
}  // namespace amity_matter
namespace amity::radio {
esp_err_t reserve_matter() { amity_test::fail(__FILE__, __LINE__, "reserve_matter"); }
void release_matter() { amity_test::fail(__FILE__, __LINE__, "release_matter"); }
}  // namespace amity::radio
extern "C" void __real__ZN4chip3app11DnssdServer11StartServerEv(void *) {
    amity_test::fail(__FILE__, __LINE__, "DnssdServer::StartServer");
}

// What the SDK driver runs on.
esp_err_t esp_wifi_set_config(wifi_interface_t interface, wifi_config_t *config) {
    CHECK(interface == WIFI_IF_STA && amity_fake::on_chip_task());
    change_test::flash.write();
    change_test::flash.station = *config;
    return ESP_OK;
}
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *record) {
    if (change_test::joined.empty()) return ESP_FAIL;
    *record = {};
    std::memcpy(record->ssid, change_test::joined.data(), change_test::joined.size());
    return ESP_OK;
}
esp_err_t esp_wifi_disconnect() {
    change_test::joined.clear();
    return ESP_OK;
}

namespace chip::DeviceLayer {
namespace PersistedStorage {
KeyValueStore &KeyValueStoreMgr() {
    static KeyValueStore store;
    return store;
}
CHIP_ERROR KeyValueStore::Get(const char *key, void *value, size_t size, size_t *read) {
    const auto entry = change_test::flash.store.find(key);
    if (entry == change_test::flash.store.end()) return CHIP_ERROR_PERSISTED_STORAGE_VALUE_NOT_FOUND;
    if (read) *read = entry->second.size();
    if (!value) return CHIP_NO_ERROR;
    if (size < entry->second.size()) return CHIP_ERROR_BUFFER_TOO_SMALL;
    std::memcpy(value, entry->second.data(), entry->second.size());
    return CHIP_NO_ERROR;
}
CHIP_ERROR KeyValueStore::Put(const char *key, const void *value, size_t size) {
    if (change_test::flash.store_broken) return CHIP_ERROR_INTERNAL;
    change_test::flash.write();
    change_test::flash.store[key].assign(static_cast<const char *>(value), size);
    return CHIP_NO_ERROR;
}
CHIP_ERROR KeyValueStore::Delete(const char *key) {
    if (!change_test::flash.store.count(key)) return CHIP_ERROR_PERSISTED_STORAGE_VALUE_NOT_FOUND;
    change_test::flash.write();
    change_test::flash.store.erase(key);
    return CHIP_NO_ERROR;
}
}  // namespace PersistedStorage

SdkConnectivityManager &SdkConnectivityMgr() {
    static SdkConnectivityManager manager;
    return manager;
}
CHIP_ERROR SdkConnectivityManager::SetWiFiStationMode(WiFiStationMode) { return CHIP_NO_ERROR; }

namespace NetworkCommissioning {
SdkWiFiDriver &SdkWiFiDriver::GetInstance() {
    static SdkWiFiDriver driver;
    return driver;
}
}  // namespace NetworkCommissioning
}  // namespace chip::DeviceLayer

int main(int argc, char **argv) {
    using namespace change_test;
    return amity_test::run(argc, argv,
                           {{"another-network", another_network},
                            {"abandoned", abandoned},
                            {"abandoned-connecting", abandoned_connecting},
                            {"session-ends-during-add", session_ends_during_add},
                            {"power-loss", power_loss},
                            {"connected", connected},
                            {"briefly-away", briefly_away},
                            {"new-password", new_password},
                            {"paired-home", paired_home},
                            {"first-network", first_network},
                            {"no-backup", no_backup}});
}
