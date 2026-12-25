/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

// The firmware's startup and main task, main/main.cpp, built whole. The test
// includes the file, so its helpers and globals stay reachable, and boots it
// through app_main() against the core fakes, the SDK fakes of tests/main_fakes
// and strict seams for every other firmware file it calls. The hub is a real
// SystemControl over HubService seams. Each scenario runs in its own process.
#include "core_fakes.hpp"
#include "seams.hpp"
// Declares vTaskDelete before the hook below redefines its calls.
#include "freertos/task.h"
#include "driver/gpio.h"

namespace {
// Runs as a task deletes itself, before the deletion.
void deleting_task();
}  // namespace
// vTaskDelete never returns on the target, so the locals of the frame that
// calls it are never destroyed. The hook observes them at that point.
#define vTaskDelete(task) (deleting_task(), vTaskDelete(task))
// A GPIO of the fixed test wiring that a scenario makes unusable.
static int unusable_gpio = -1;
static bool usable_output(int gpio) { return gpio != unusable_gpio && GPIO_IS_VALID_OUTPUT_GPIO(gpio); }
#undef GPIO_IS_VALID_OUTPUT_GPIO
#define GPIO_IS_VALID_OUTPUT_GPIO(gpio) usable_output(gpio)
#include "main.cpp"
#undef vTaskDelete

#include "scenario_main.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <thread>
#include <vector>

// Heap blocks allocated on a thread while it tracks allocations, until they
// are freed. A runtime_status() answer owns one, so a live copy is visible.
// Frees run until the process ends, so the lock is never destroyed.
namespace allocations {
thread_local bool tracking = false;
std::atomic_flag busy = ATOMIC_FLAG_INIT;
void *blocks[64];
std::size_t count = 0;

struct Lock {
    Lock() {
        while (busy.test_and_set(std::memory_order_acquire)) std::this_thread::yield();
    }
    ~Lock() { busy.clear(std::memory_order_release); }
};
void track(void *block) {
    if (!tracking) return;
    Lock lock;
    if (count == sizeof(blocks) / sizeof(blocks[0])) amity_test::fail(__FILE__, __LINE__, "too many tracked blocks");
    blocks[count++] = block;
}
void release(void *block) {
    if (!block) return;
    Lock lock;
    for (std::size_t i = 0; i < count; ++i) {
        if (blocks[i] == block) {
            blocks[i] = blocks[--count];
            break;
        }
    }
}
std::size_t live() {
    Lock lock;
    return count;
}
void *allocate(std::size_t size) {
    void *block = std::malloc(size ? size : 1);
    if (block) track(block);
    return block;
}
}  // namespace allocations

void *operator new(std::size_t size) {
    if (void *block = allocations::allocate(size)) return block;
    throw std::bad_alloc();
}
void *operator new[](std::size_t size) {
    if (void *block = allocations::allocate(size)) return block;
    throw std::bad_alloc();
}
void *operator new(std::size_t size, const std::nothrow_t &) noexcept { return allocations::allocate(size); }
void *operator new[](std::size_t size, const std::nothrow_t &) noexcept { return allocations::allocate(size); }
void operator delete(void *block) noexcept {
    allocations::release(block);
    std::free(block);
}
void operator delete[](void *block) noexcept {
    allocations::release(block);
    std::free(block);
}
void operator delete(void *block, std::size_t) noexcept {
    allocations::release(block);
    std::free(block);
}
void operator delete[](void *block, std::size_t) noexcept {
    allocations::release(block);
    std::free(block);
}
void operator delete(void *block, const std::nothrow_t &) noexcept {
    allocations::release(block);
    std::free(block);
}
void operator delete[](void *block, const std::nothrow_t &) noexcept {
    allocations::release(block);
    std::free(block);
}

namespace {

namespace model = amity::system;
using amity::consortium::RuntimeStartup;
using amity::consortium::RuntimeStatus;
using amity_seam::install;
using amity_seam::uninstall;

template <class Id> Id id(unsigned n) {
    char text[33];
    std::snprintf(text, sizeof(text), "%032x", n);
    return *Id::parse(text);
}

const model::ConsortiumId consortium = id<model::ConsortiumId>(0xc0);
const model::OctopusId octopus = id<model::OctopusId>(0x0c);
const model::BootId boot_identity = id<model::BootId>(0xb0);
const std::string boot_text = boot_identity.str();

// The live role of a board that waits for its first setup. Its certificate
// digest lives on the heap, so each copy of a status owns one heap block.
RuntimeStatus awaiting_setup() {
    RuntimeStatus status;
    status.initialized = true;
    status.phase = "awaiting_setup";
    status.leaf_spki_sha256 = std::string(64, '5');
    return status;
}

// What the seams report about the board.
struct Board {
    // The saved role runtime_read_startup reads, and the live role.
    esp_err_t startup_read = ESP_OK;
    RuntimeStartup startup;
    RuntimeStatus status = awaiting_setup();
    bool setup_eligible = true;
    esp_err_t group_start = ESP_OK;
    esp_err_t claim = ESP_OK;
    // The role a claim leaves behind when it fails, if any.
    std::function<void()> claim_lost;
    bool firmware_ready = true;
    // The arguments of each Matter controller, coordinator authority and
    // configuration load setting.
    std::vector<bool> controller, authority, loads;
    esp_err_t load = ESP_OK;
    esp_err_t activation = ESP_OK;
    // How many HDMI starts fail, the profile of each start, and the adapters
    // the consortium learns.
    unsigned hdmi_failures = 0;
    std::vector<cec::BoardProfile> hdmi_starts;
    uint8_t adapters = 0xf;
    // The saved configuration web_admin::load installs in the hub.
    config_store::ConfigurationSnapshot configuration;
    amity::Snapshot snapshot;
    std::string hostname = "amity-test";
    std::function<std::string()> osd_name;
    // Matter: fabrics, commissioning evidence and the commissioning window.
    esp_err_t matter_start = ESP_OK;
    unsigned fabrics = 0;
    bool enrolled = false;
    bool window_open = false;
    unsigned windows = 0;
    esp_err_t status_result = ESP_OK, open_result = ESP_OK;
    unsigned status_failures = 0, open_failures = 0;
    // Paired remotes, whether the first is connected rather than asleep, and
    // how many reads find them not yet known.
    unsigned remotes = 0, remotes_unknown = 0;
    bool remote_connected = false;
    // Wi-Fi power save, and the errors each call returns.
    wifi_ps_type_t power_save = WIFI_PS_MIN_MODEM;
    bool power_save_ignored = false;
    esp_err_t read_error = ESP_OK, set_error = ESP_OK, verify_error = ESP_OK;
} board;

// The station interface and the mDNS responder Matter shares with the
// administration hostname.
struct Network {
    alignas(8) unsigned char handle[8]{};
    esp_netif_t *station() { return reinterpret_cast<esp_netif_t *>(handle); }
    bool station_exists = true;
    bool up = false;
    uint32_t address = 0;
    std::vector<esp_ip6_addr_t> ipv6;
    // The alias and the addresses of the last alias update, in list order.
    std::string published_for;
    std::vector<esp_ip_addr_t> published;
    std::string hostname = "amity-test";
    bool responder = false;
    std::string responder_hostname = "matter-host";
    std::set<std::string> aliases, services;
    unsigned address_updates = 0;
    // Errors calls return for a hostname instead of acting, and the number of
    // further service registrations the busy responder refuses.
    std::map<std::pair<std::string, std::string>, esp_err_t> errors;
    unsigned busy = 0;
    esp_err_t error(const char *call, const char *name) const {
        const auto found = errors.find({call, name});
        return found == errors.end() ? ESP_OK : found->second;
    }
} network;

// What app_main registered.
struct Registered {
    device_settings::HostnameHandler hostname;
    device_settings::SetupButtonHandler setup = nullptr;
    void *setup_context = nullptr;
    amity::consortium::RuntimeLifecycleHooks lifecycle;
    std::function<esp_err_t()> maintenance_begin;
    std::function<void()> maintenance_end;
    system_services::updates::CohortHooks cohort;
    esp_event_handler_t ip_events = nullptr, wifi_events = nullptr;
    std::function<void(const amity::Snapshot &)> on_change;
    amity_matter_callbacks_t matter{};
} registered;

// The scenario's check as a task deletes itself.
std::function<void()> on_task_delete;
void deleting_task() {
    if (on_task_delete) on_task_delete();
}

// The seam calls made so far, keeping only the named ones, in call order.
std::vector<std::string> calls(std::initializer_list<const char *> names) {
    std::vector<std::string> out;
    for (const auto &call : amity_seam::calls()) {
        for (const char *name : names) {
            if (call == name) out.push_back(call);
        }
    }
    return out;
}
std::size_t count(const char *name) { return amity_seam::count(name); }
// Whether the first call of each named seam follows the first call of the one before.
bool ordered(std::initializer_list<const char *> names) {
    const auto all = amity_seam::calls();
    auto at = all.begin();
    for (const char *name : names) {
        at = std::find(at, all.end(), name);
        if (at == all.end()) return false;
    }
    return true;
}

std::vector<amity_fake::Task> tasks_named(const char *name) {
    std::vector<amity_fake::Task> out;
    for (const auto &task : amity_fake::tasks()) {
        if (task.name == name) out.push_back(task);
    }
    return out;
}
TaskHandle_t task(const char *name) {
    const auto found = tasks_named(name);
    CHECK(found.size() == 1);
    return found.front().handle;
}

// NVS for a ConfigurationStore.
struct Memory final : config_store::ConfigBackend {
    std::map<std::string, std::string> values;
    config_store::ReadResult read(const char *key, std::string &value) override {
        const auto found = values.find(key);
        if (found == values.end()) return config_store::ReadResult::missing;
        value = found->second;
        return config_store::ReadResult::found;
    }
    bool write(const char *key, const std::string &value) override {
        values[key] = value;
        return true;
    }
    bool erase(const char *key) override {
        values.erase(key);
        return true;
    }
};

// A configuration of this board's consortium, which it controls.
config_store::Configuration configuration(std::initializer_list<const char *> labels) {
    config_store::Configuration out;
    out.consortium_id = consortium;
    out.controller_octopus_id = octopus;
    out.octopuses.push_back({octopus, 1});
    unsigned n = 0;
    for (const char *label : labels) {
        config_store::ConfiguredActivity activity;
        activity.activity_id = id<model::ActivityId>(0xa0 + n);
        activity.label = label;
        out.activities.push_back(activity);
        out.activity_order.push_back(activity.activity_id);
        out.external_slots.push_back({static_cast<uint16_t>(n + 1), activity.activity_id, false, false, {}});
        ++n;
    }
    return out;
}

// Saves a configuration through the real ConfigurationStore, the only code
// that makes a ConfigurationSnapshot, with its encoding and digests as seams.
// Each save changes the policy, so revisions count the saves.
config_store::ConfigurationSnapshot saved(const config_store::Configuration &value, uint64_t revision = 1) {
    using namespace config_store;
    static unsigned policies = 0;
    install<&validate_configuration>([](const Configuration &, std::string &) { return true; });
    install<&reconcile_external_slots>([](const Configuration &, Configuration &) {});
    install<&executable_policy_hash>([](const Configuration &) { return "policy " + std::to_string(++policies); });
    install<&presentation_hash>([](const Configuration &) { return std::string("presentation"); });
    install<&serialize_configuration>([](const Configuration &saved, bool) {
        return "configuration " + std::to_string(saved.config_revision);
    });
    install<&sha256_hex>([](std::string_view text) {
        char digest[65];
        std::snprintf(digest, sizeof(digest), "%064zx", std::hash<std::string_view>{}(text));
        return std::string(digest);
    });
    Memory memory;
    ConfigurationStore store(memory);
    ConfigurationSnapshot snapshot;
    std::string error;
    for (uint64_t saves = 0; saves < revision; ++saves) {
        CHECK(store.stage(value, snapshot ? snapshot->configuration.revisions() : RevisionPair{}, error) ==
              ConfigResult::ok);
        CHECK(store.commit(snapshot, error) == ConfigResult::ok);
    }
    CHECK(snapshot && snapshot->configuration.config_revision == revision);
    return snapshot;
}

// The hub's view of the configuration seams it reads.
void install_hub() {
    install<&amity::HubService::snapshot>([](const amity::HubService &) { return board.snapshot; });
    install<&config_store::ordered_activities>([](const config_store::Configuration &saved) {
        return saved.activity_order;
    });
    install<&amity::HubService::configure_scoped>(
        [](amity::HubService &, std::vector<amity::Activity>, std::vector<model::ScopedSelector>,
           amity::HubService::OwnedSender, model::OctopusId controller, uint64_t, std::function<esp_err_t()> commit,
           uint64_t, std::vector<model::OctopusId>, std::function<bool(const amity::Snapshot &)>) {
            CHECK(controller == octopus);
            return commit ? commit() : ESP_OK;
        });
}

// Matter's commissioning window: 300 s, counted each time it opens.
esp_err_t open_window(uint16_t seconds) {
    CHECK(seconds == 300);
    if (board.open_failures) {
        --board.open_failures;
        return ESP_FAIL;
    }
    if (board.open_result != ESP_OK) return board.open_result;
    if (!board.window_open) {
        board.window_open = true;
        ++board.windows;
    }
    return ESP_OK;
}

// Everything app_main calls to boot a board that waits for its first setup.
void install_boot() {
    install_hub();
    install<&config_store::initialize_json_memory>([] {});
    install<&config_store::init>([] { return ESP_OK; });
    install<&device_settings::finish_factory_reset>([] { return ESP_OK; });
    install<&nvs_flash_init>([] { return ESP_OK; });
    install<&device_settings::init>([] { return ESP_OK; });
    install<&device_settings::set_hostname_handler>([](device_settings::HostnameHandler handler) {
        registered.hostname = std::move(handler);
    });
    install<&system_services::start_log_capture>([] {});
    install<&device_settings::set_setup_button_handler>([](device_settings::SetupButtonHandler handler, void *context) {
        registered.setup = handler;
        registered.setup_context = context;
    });
    install<&device_settings::start_reset_button>([](int gpio) {
        CHECK(gpio == amity::board_profile.reset_button);
        return ESP_OK;
    });
    install<&config_store::load_system_identity>([](model::OctopusId &local, model::ConsortiumId &group) {
        local = octopus;
        group = consortium;
        return ESP_OK;
    });
    install<&amity::consortium::runtime_read_startup>([](model::OctopusId local, RuntimeStartup &startup) {
        CHECK(local == octopus);
        startup = board.startup;
        return board.startup_read;
    });
    install<&amity_matter_set_controller_enabled>([](bool enabled) {
        board.controller.push_back(enabled);
        // Disabling the controller frees the responder Matter shares.
        if (!enabled) network.responder = false;
        return ESP_OK;
    });
    install<&amity::HubService::set_system_identity>([](amity::HubService &, model::ConsortiumId group,
                                                        model::OctopusId local) {
        CHECK(group == consortium && local == octopus);
    });
    install<&amity::HubService::set_osd_name>([](amity::HubService &, std::function<std::string()> name) {
        board.osd_name = std::move(name);
    });
    install<&device_settings::hostname_settings>([] { return device_settings::HostnameSettings{1, board.hostname}; });
    install<&amity::HubService::set_coordinator_authority>([](amity::HubService &, bool enabled) {
        board.authority.push_back(enabled);
    });
    install<&system_services::boot_id>([] { return boot_text.c_str(); });
    install<&amity::HubService::set_boot_identity>([](amity::HubService &, model::BootId boot) {
        CHECK(boot == boot_identity);
    });
    install<&amity::HubService::start>([](amity::HubService &, const cec::BoardProfile &profile,
                                          const std::array<uint16_t, amity::max_tentacles> &) {
        CHECK(profile.id == amity::board_profile.id);
        board.hdmi_starts.push_back(profile);
        return board.hdmi_starts.size() > board.hdmi_failures ? ESP_OK : ESP_FAIL;
    });
    install<&device_settings::adapter_defaults>([] { return device_settings::AdapterDefaults{}; });
    install<&system_services::adapter_settings::install>([](amity::SystemControl &control) { CHECK(&control == &hub); });
    install<&amity::consortium::runtime_settings_hooks>([](amity::consortium::RuntimeSettingsHooks) {});
    install<&amity::consortium::runtime_log_hooks>([](amity::consortium::RuntimeLogHooks) {});
    install<&web_admin::load>([](amity::SystemControl &control, bool defer) {
        CHECK(&control == &hub);
        board.loads.push_back(defer);
        if (board.configuration) {
            CHECK((defer ? control.configure_passive_metadata(board.configuration)
                         : control.configure(board.configuration)) == ESP_OK);
        }
        return board.load;
    });
    install<&amity::consortium::runtime_lifecycle_hooks>([](amity::consortium::RuntimeLifecycleHooks hooks) {
        registered.lifecycle = std::move(hooks);
    });
    install<&system_services::updates::maintenance_hooks>([](std::function<esp_err_t()> begin,
                                                             std::function<void()> end) {
        registered.maintenance_begin = std::move(begin);
        registered.maintenance_end = std::move(end);
    });
    install<&heap_caps_get_free_size>([](uint32_t) -> size_t { return 65536; });
    install<&ble_remote_get_status>([](ble_remote_status_t *status) {
        *status = {};
        // The saved remotes are read when the component starts.
        if (!count("ble_remote_start")) return;
        if (board.remotes_unknown) {
            --board.remotes_unknown;
            return;
        }
        status->ready = true;
        status->count = board.remotes;
        for (unsigned i = 0; i < board.remotes; ++i) status->remotes[i].waiting = true;
        if (board.remote_connected) {
            status->remotes[0].waiting = false;
            status->remotes[0].connected = true;
        }
    });
    install<&amity::radio::start>([] { return ESP_OK; });
    install<&amity::consortium::runtime_register_gatt>([] { return ESP_OK; });
    install<&amity_matter_start>([](const amity_matter_callbacks_t *callbacks) {
        registered.matter = *callbacks;
        return board.matter_start;
    });
    install<&esp_wifi_get_ps>([](wifi_ps_type_t *mode) {
        // Power save is readable only after Matter initialized networking.
        CHECK(count("amity_matter_start") == 1);
        const auto error = count("esp_wifi_get_ps") == 1 ? board.read_error : board.verify_error;
        if (error != ESP_OK) return error;
        *mode = board.power_save;
        return ESP_OK;
    });
    install<&esp_wifi_set_ps>([](wifi_ps_type_t mode) {
        CHECK(mode == WIFI_PS_NONE);
        if (board.set_error != ESP_OK) return board.set_error;
        if (!board.power_save_ignored) board.power_save = mode;
        return ESP_OK;
    });
    install<&amity::network_diagnostics::start>([] {});
    install<&amity::consortium::runtime_set_hardware_profile>([](uint8_t supported, uint8_t mask) {
        CHECK(supported == amity::board_profile.tentacle_count && mask == board.adapters);
        return ESP_OK;
    });
    install<&amity::consortium::runtime_start>([](model::ConsortiumId group, model::OctopusId local, model::BootId boot,
                                                  uint64_t) {
        CHECK(group == consortium && local == octopus && boot == boot_identity);
        return board.group_start;
    });
    install<&system_services::updates::start_group_updates>([](model::OctopusId local,
                                                               system_services::updates::CohortHooks hooks) {
        CHECK(local == octopus);
        registered.cohort = std::move(hooks);
    });
    install<&amity::consortium::runtime_configuration_changed>([](uint64_t) {});
    install<&esp_event_handler_register>([](esp_event_base_t base, int32_t event, esp_event_handler_t handler, void *) {
        CHECK(event == ESP_EVENT_ANY_ID);
        if (base == IP_EVENT) registered.ip_events = handler;
        if (base == WIFI_EVENT) registered.wifi_events = handler;
        return ESP_OK;
    });
    install<&amity::HubService::on_change>([](amity::HubService &, std::function<void(const amity::Snapshot &)> callback) {
        registered.on_change = std::move(callback);
    });
    install<&amity::consortium::runtime_status>([] {
        allocations::tracking = true;
        RuntimeStatus status = board.status;
        allocations::tracking = false;
        return status;
    });
    install<&amity_matter_get_status>([](amity_matter_status_t *status) {
        if (board.status_failures) {
            --board.status_failures;
            return ESP_FAIL;
        }
        if (board.status_result != ESP_OK) return board.status_result;
        status->fabric_count = static_cast<uint8_t>(board.fabrics);
        status->commissioning_window = board.window_open;
        std::snprintf(status->manual_code, sizeof(status->manual_code), "34970112332");
        std::snprintf(status->qr_payload, sizeof(status->qr_payload), "MT:Y.K9042C00KA0648G00");
        return ESP_OK;
    });
    install<&system_services::confirm_firmware>([] { return ESP_OK; });
    // The running image is confirmed, or no other image can start.
    install<&system_services::rollback_unconfirmed_firmware>([] {});
    install<&web_admin::finish_configuration_activation>([] { return board.activation; });
    install<&amity::start_configuration_synchronization>([](amity::SystemControl &control) {
        CHECK(&control == &hub);
        return ESP_OK;
    });
    install<&system_services::firmware_ready>([] { return board.firmware_ready; });
    install<&amity::consortium::runtime_original_setup_eligible>([] { return board.setup_eligible; });
    install<&amity_matter_open_commissioning>(open_window);
    install<&device_settings::hostname>([] { return board.hostname.c_str(); });
}

// The station interface and the shared responder, for the original's
// administration hostname.
void install_network() {
    install<&esp_netif_get_handle_from_ifkey>([](const char *key) {
        CHECK(std::string(key) == "WIFI_STA_DEF");
        return network.station_exists ? network.station() : nullptr;
    });
    install<&esp_netif_is_netif_up>([](esp_netif_t *station) {
        CHECK(station == network.station());
        return network.up;
    });
    install<&esp_netif_get_ip_info>([](esp_netif_t *station, esp_netif_ip_info_t *info) {
        CHECK(station == network.station());
        info->ip.addr = network.address;
        return ESP_OK;
    });
    install<&esp_netif_get_all_preferred_ip6>([](esp_netif_t *station, esp_ip6_addr_t *addresses) {
        CHECK(station == network.station() && network.ipv6.size() <= CONFIG_LWIP_IPV6_NUM_ADDRESSES);
        std::copy(network.ipv6.begin(), network.ipv6.end(), addresses);
        return static_cast<int>(network.ipv6.size());
    });
    install<&esp_netif_set_hostname>([](esp_netif_t *station, const char *hostname) {
        CHECK(station == network.station());
        if (const auto error = network.error("esp_netif_set_hostname", hostname)) return error;
        network.hostname = hostname;
        return ESP_OK;
    });
    install<&mdns_init>([] {
        network.responder = true;
        return ESP_OK;
    });
    install<&mdns_hostname_get>([](char *hostname) {
        CHECK(network.responder);
        std::snprintf(hostname, 65, "%s", network.responder_hostname.c_str());
        return ESP_OK;
    });
    install<&mdns_hostname_set>([](const char *hostname) {
        CHECK(network.responder);
        network.responder_hostname = hostname;
        return ESP_OK;
    });
    install<&mdns_delegate_hostname_add>([](const char *hostname, const mdns_ip_addr_t *addresses) {
        CHECK(network.responder && !addresses);
        if (const auto error = network.error("mdns_delegate_hostname_add", hostname)) return error;
        network.aliases.insert(hostname);
        return ESP_OK;
    });
    install<&mdns_delegate_hostname_set_address>([](const char *hostname, const mdns_ip_addr_t *addresses) {
        CHECK(network.responder && network.aliases.count(hostname));
        if (const auto error = network.error("mdns_delegate_hostname_set_address", hostname)) return error;
        network.published_for = hostname;
        network.published.clear();
        for (; addresses; addresses = addresses->next) network.published.push_back(addresses->addr);
        ++network.address_updates;
        return ESP_OK;
    });
    // Removing an alias removes its services too.
    install<&mdns_delegate_hostname_remove>([](const char *hostname) {
        CHECK(network.responder);
        if (const auto error = network.error("mdns_delegate_hostname_remove", hostname)) return error;
        network.aliases.erase(hostname);
        network.services.erase(hostname);
        return ESP_OK;
    });
    install<&mdns_service_add_for_host>([](const char *instance, const char *type, const char *protocol,
                                           const char *hostname, uint16_t port, mdns_txt_item_t *, size_t items) {
        CHECK(network.responder && network.aliases.count(hostname));
        CHECK(std::string(instance) == "Amity Home Theater" && std::string(type) == "_https" &&
              std::string(protocol) == "_tcp" && port == 443 && items == 0);
        if (network.busy) {
            --network.busy;
            return ESP_ERR_INVALID_ARG;
        }
        if (const auto error = network.error("mdns_service_add_for_host", hostname)) return error;
        network.services.insert(hostname);
        return ESP_OK;
    });
    install<&mdns_service_remove_for_host>([](const char *instance, const char *type, const char *protocol,
                                              const char *hostname) {
        CHECK(network.responder);
        CHECK(std::string(instance) == "Amity Home Theater" && std::string(type) == "_https" &&
              std::string(protocol) == "_tcp");
        network.services.erase(hostname);
        return ESP_OK;
    });
}

// The original's user interfaces beside the administration hostname: HTTPS,
// the remote and HomeKit.
void install_interfaces() {
    install_network();
    install<&device_settings::initial_admin_auth>([] { return "private-fixture"; });
    install<&web_admin::start>([](amity::SystemControl &control, const char *hostname, const char *auth) {
        CHECK(&control == &hub && board.hostname == hostname && std::string(auth) == "private-fixture");
        // The remote worker starts after the administration server.
        CHECK(tasks_named("remote_input").empty());
        return ESP_OK;
    });
    install<&ble_remote_set_siri_callback>([](ble_remote_siri_callback_t callback, void *) { CHECK(callback == remote_siri); });
    install<&ble_remote_set_disconnect_callback>([](ble_remote_disconnect_callback_t callback, void *) {
        CHECK(callback == remote_disconnect);
    });
    install<&ble_remote_start>([](ble_remote_key_callback_t callback, void *) {
        CHECK(callback == remote_key);
        CHECK(tasks_named("remote_input").size() == 1);
        return ESP_OK;
    });
    install<&amity_homekit::start>([](amity::SystemControl &control, const amity_matter_callbacks_t &) {
        CHECK(&control == &hub);
        return ESP_OK;
    });
}

// Retirement: the steps after the hub's fence.
void install_retirement() {
    install<&amity::HubService::retire_membership>([](amity::HubService &) {
        CHECK(!original_interfaces_enabled.load());
        return ESP_OK;
    });
    install<&web_admin::stop>([] {
        CHECK(!original_interfaces_enabled.load());
        return ESP_OK;
    });
    install<&amity_homekit::stop>([] {
        CHECK(!original_interfaces_enabled.load());
        return ESP_OK;
    });
}

// Saved and live roles.
void member() {
    board.startup.role = RuntimeStartup::member;
    board.startup.consortium_id = consortium;
    board.status.member = true;
    board.status.phase = "member";
    board.setup_eligible = false;
}
void original() {
    board.startup.role = RuntimeStartup::coordinator;
    board.status.coordinator = board.status.authority_ready = true;
    board.status.phase = "coordinator";
    board.setup_eligible = false;
}

// The two app_main settings this build was compiled with.
constexpr bool external_memory =
#if CONFIG_SPIRAM_USE_MALLOC
    true;
#else
    false;
#endif
constexpr bool production_updates =
#if CONFIG_AMITY_PRODUCTION_UPDATES
    true;
#else
    false;
#endif

// What every boot shares: the settings of this build, the tasks and queues,
// and the handlers app_main registers.
void check_boot() {
    CHECK(amity_fake::extmem_limit() == (external_memory ? 32u : 0u));
    CHECK(count("nvs_flash_init") == (production_updates ? 0u : 1u));
    CHECK(ordered({"config_store::initialize_json_memory", "config_store::init", "device_settings::finish_factory_reset",
                   "device_settings::init", "device_settings::set_hostname_handler", "system_services::start_log_capture",
                   "device_settings::set_setup_button_handler", "device_settings::start_reset_button",
                   "config_store::load_system_identity", "amity::consortium::runtime_read_startup",
                   "amity_matter_set_controller_enabled", "amity::HubService::set_system_identity",
                   "amity::HubService::set_osd_name", "amity::HubService::set_coordinator_authority",
                   "system_services::boot_id",
                   "amity::HubService::set_boot_identity", "amity::HubService::start",
                   "system_services::adapter_settings::install", "amity::consortium::runtime_settings_hooks",
                   "amity::consortium::runtime_log_hooks", "web_admin::load", "amity::consortium::runtime_lifecycle_hooks",
                   "system_services::updates::maintenance_hooks", "amity::radio::start",
                   "amity::consortium::runtime_register_gatt", "amity_matter_start", "esp_wifi_get_ps",
                   "amity::network_diagnostics::start", "amity::consortium::runtime_set_hardware_profile",
                   "amity::consortium::runtime_start", "esp_event_handler_register", "amity::HubService::on_change",
                   "system_services::confirm_firmware", "web_admin::finish_configuration_activation"}));
    CHECK(count("system_services::rollback_unconfirmed_firmware") == 0);
    // The CEC name is the hostname, also after a change of it.
    CHECK(board.osd_name() == board.hostname);
    board.hostname = "den";
    CHECK(board.osd_name() == "den");
    // The hostname handler and the coordinator authority are in place before
    // Matter starts networking.
    CHECK(ordered({"device_settings::set_hostname_handler", "amity_matter_start"}));
    CHECK(ordered({"amity::HubService::set_coordinator_authority", "amity_matter_start"}));
    CHECK(registered.hostname.target<esp_err_t (*)(const std::string &, const std::string &)>() &&
          *registered.hostname.target<esp_err_t (*)(const std::string &, const std::string &)>() == rename_hostname);
    CHECK(registered.lifecycle.retire.target<esp_err_t (*)()>() &&
          *registered.lifecycle.retire.target<esp_err_t (*)()>() == retire_original_interfaces);
    CHECK(registered.setup == setup_button && registered.wifi_events && registered.matter.inputs == matter_inputs);
    CHECK(registered.on_change.target<void (*)(const amity::Snapshot &)>() &&
          *registered.on_change.target<void (*)(const amity::Snapshot &)>() == publish_matter_state);
    CHECK(tasks_named("firmware_update").size() == 1 && tasks_named("remote_battery").size() == 1);
    const auto firmware = tasks_named("firmware_update").front();
    CHECK(firmware.with_caps && firmware.stack_bytes == 12288 && firmware.caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    const auto queues = amity_fake::queues();
    CHECK(queues.size() == 2 && queues[0].length == 32 && queues[0].item_size == sizeof(Input) &&
          queues[1].length == 8 && queues[1].item_size == sizeof(VolumeAdjustment));
}

// A fresh board: a passive startup that waits for its first setup with the
// Matter controller enabled, and no user interface.
void boot_unclaimed() {
    install_boot();
    // The setup task starts after the local boot is confirmed.
    install<&system_services::confirm_firmware>([] {
        CHECK(tasks_named("await_setup").empty());
        return ESP_OK;
    });
    app_main();
    check_boot();
    CHECK(board.controller == std::vector<bool>{true});
    CHECK(board.authority == std::vector<bool>{false} && board.loads == std::vector<bool>{true});
    const auto setup = tasks_named("await_setup");
    CHECK(setup.size() == 1 && !setup.front().with_caps && setup.front().stack_bytes == 12288);
    CHECK(!original_interfaces_enabled.load() && !registered.ip_events && tasks_named("remote_input").empty());
    CHECK(amity_fake::delays() == 0);
    CHECK(amity_fake::logged("Ready for BLE setup; no user interface is running"));
}

// A member: a passive startup with the Matter controller disabled and no task
// waiting for setup.
void boot_member() {
    install_boot();
    member();
    app_main();
    check_boot();
    CHECK(board.controller == std::vector<bool>{false});
    CHECK(board.authority == std::vector<bool>{false} && board.loads == std::vector<bool>{true});
    CHECK(tasks_named("await_setup").empty() && tasks_named("remote_input").empty());
    CHECK(!original_interfaces_enabled.load() && count("amity_matter_get_status") == 0);
    CHECK(amity_fake::logged("Ready as a managed device; administration is on the original Amity"));
}

// A proven original with authority starts its user interfaces at boot, without
// waiting for Matter commissioning evidence: the administration hostname, HTTPS,
// one remote worker, the remote and HomeKit, each once.
void boot_original() {
    install_boot();
    install_interfaces();
    original();
    network.up = true;
    network.address = 0x0a00000a;
    network.ipv6 = {{{0xfe80, 0, 0, 1}, 0}, {{0x20010db8, 0, 0, 2}, 0}};
    app_main();
    check_boot();
    CHECK(board.controller == std::vector<bool>{true});
    CHECK(board.authority == std::vector<bool>{true} && board.loads == std::vector<bool>{false});
    CHECK(original_interfaces_enabled.load());
    CHECK((calls({"mdns_service_add_for_host", "web_admin::start", "ble_remote_start", "amity_homekit::start"}) ==
           std::vector<std::string>{"mdns_service_add_for_host", "web_admin::start", "ble_remote_start",
                                    "amity_homekit::start"}));
    CHECK(tasks_named("remote_input").size() == 1 && tasks_named("await_setup").empty());
    CHECK(registered.ip_events && network.services == std::set<std::string>{"amity-test"});
    // The alias carries the station's IPv4 address, then its IPv6 addresses.
    CHECK(network.address_updates == 1 && network.published.size() == 3);
    CHECK(network.published[0].type == ESP_IPADDR_TYPE_V4 && network.published[0].u_addr.ip4.addr == 0x0a00000a);
    CHECK(network.published[1].type == ESP_IPADDR_TYPE_V6 && network.published[1].u_addr.ip6.addr[0] == 0xfe80);
    CHECK(network.published[2].type == ESP_IPADDR_TYPE_V6 && network.published[2].u_addr.ip6.addr[0] == 0x20010db8);
    CHECK(amity_fake::logged("Ready. Administration: https://amity-test.local (or the DHCP address)"));
}

// Matter has not named the shared responder yet: the original names it after
// its octopus ID before adding the alias.
void boot_original_unnamed_responder() {
    install_boot();
    install_interfaces();
    original();
    network.responder_hostname.clear();
    app_main();
    CHECK(network.responder_hostname == "amity-" + octopus.str().substr(24));
    CHECK(ordered({"mdns_hostname_set", "mdns_delegate_hostname_add", "mdns_service_add_for_host"}));
    CHECK(original_interfaces_enabled.load() && network.services == std::set<std::string>{"amity-test"});
}

// The retained interfaces need a running consortium and the authority.
void boot_original_without_consortium() {
    install_boot();
    original();
    board.group_start = ESP_FAIL;
    app_main();
    CHECK(!original_interfaces_enabled.load() && tasks_named("remote_input").empty() && !registered.ip_events);
    CHECK(count("web_admin::start") == 0 && count("amity_homekit::start") == 0);
    CHECK(count("system_services::rollback_unconfirmed_firmware") == 1 && count("system_services::confirm_firmware") == 1);
}
void boot_original_unreadable() {
    install_boot();
    original();
    board.startup_read = ESP_FAIL;
    app_main();
    CHECK(!original_interfaces_enabled.load() && tasks_named("remote_input").empty() && !registered.ip_events);
    CHECK(board.controller == std::vector<bool>{false} && board.loads == std::vector<bool>{true});
    CHECK(count("system_services::rollback_unconfirmed_firmware") == 1 && count("system_services::confirm_firmware") == 1);
}
void boot_original_without_authority() {
    install_boot();
    original();
    board.status.authority_ready = false;
    app_main();
    CHECK(!original_interfaces_enabled.load() && tasks_named("remote_input").empty() && !registered.ip_events);
}

// HDMI control that cannot start leaves every CEC wire and the button alone,
// says so, and keeps the administration available.
void check_boot_without_hdmi() {
    const auto &profile = board.hdmi_starts.back();
    CHECK(profile.tentacle_count == amity::board_profile.tentacle_count && profile.reset_button == -1);
    for (const auto &wire : profile.ports) CHECK(wire.gpio == -1);
    CHECK(hub.hardware_error().find("HDMI control could not start.") == 0);
    CHECK(original_interfaces_enabled.load() && count("web_admin::start") == 1);
}
void boot_original_invalid_pins() {
    install_boot();
    install_interfaces();
    original();
    unusable_gpio = amity::board_profile.ports[7].gpio;
    board.adapters = 0;
    app_main();
    CHECK(board.hdmi_starts.size() == 1 && count("device_settings::start_reset_button") == 0);
    check_boot_without_hdmi();
}
void boot_original_hdmi_start_fails() {
    install_boot();
    install_interfaces();
    original();
    board.hdmi_failures = 1;
    board.adapters = 0;
    app_main();
    CHECK(board.hdmi_starts.size() == 2 && board.hdmi_starts[0].ports[7].gpio == amity::board_profile.ports[7].gpio);
    check_boot_without_hdmi();
}

// A startup that failed on what the board saved gives way to the previous
// firmware before the page, HomeKit and the remotes start and before the image
// is confirmed.
void rolls_back() {
    install<&system_services::rollback_unconfirmed_firmware>([] { throw amity_fake::Restart{}; });
    bool restarted = false;
    try {
        app_main();
    } catch (const amity_fake::Restart &) {
        restarted = true;
    }
    CHECK(restarted && count("system_services::confirm_firmware") == 0);
    CHECK(!original_interfaces_enabled.load() && tasks_named("remote_input").empty() && !registered.ip_events);
}
void rollback_group() {
    install_boot();
    original();
    board.group_start = ESP_ERR_NO_MEM;
    rolls_back();
}
void rollback_member_group() {
    install_boot();
    member();
    board.group_start = ESP_ERR_INVALID_STATE;
    rolls_back();
}
void rollback_membership() {
    install_boot();
    original();
    board.startup_read = ESP_ERR_INVALID_SIZE;
    rolls_back();
}
void unreadable_configuration() {
    install_boot();
    install_interfaces();
    original();
    install<&amity::HubService::retire_membership>([](amity::HubService &) { return ESP_OK; });
    install<&web_admin::load>([](amity::SystemControl &, bool defer) { return defer ? ESP_OK : ESP_ERR_INVALID_STATE; });
}
void rollback_configuration() {
    unreadable_configuration();
    rolls_back();
}
void rollback_identity() {
    install_boot();
    install<&config_store::load_system_identity>([](model::OctopusId &, model::ConsortiumId &) {
        return ESP_ERR_INVALID_STATE;
    });
    rolls_back();
}
// Without a previous image, startup continues and confirms this one.
void boot_original_unreadable_configuration() {
    unreadable_configuration();
    app_main();
    CHECK(original_interfaces_enabled.load() && count("web_admin::start") == 1);
    CHECK(count("system_services::rollback_unconfirmed_firmware") == 1 && count("system_services::confirm_firmware") == 1);
}

// Retirement: the hub's fence, HTTPS, the administration service, Matter's
// controller and HomeKit, in that order.
const std::vector<std::string> headless_retirement{"amity::HubService::retire_membership", "web_admin::stop",
                                                    "amity_matter_set_controller_enabled", "amity_homekit::stop"};
const std::vector<std::string> published_retirement{"amity::HubService::retire_membership", "web_admin::stop",
                                                     "mdns_service_remove_for_host", "amity_matter_set_controller_enabled",
                                                     "amity_homekit::stop"};
std::vector<std::string> retirement_calls() {
    return calls({"amity::HubService::retire_membership", "web_admin::stop", "mdns_service_remove_for_host",
                  "amity_matter_set_controller_enabled", "amity_homekit::stop"});
}

// A member never published the administration hostname, so neither a refresh,
// a start nor its retirement enters the responder, which it never started.
void retire_headless() {
    install_boot();
    install_retirement();
    member();
    app_main();
    amity_seam::clear_calls();
    refresh_admin_mdns();
    start_admin_mdns();
    CHECK(registered.lifecycle.retire() == ESP_OK);
    CHECK(retirement_calls() == headless_retirement);
    refresh_admin_mdns();
    start_admin_mdns();
    CHECK(amity_seam::calls().size() == headless_retirement.size());
}

// The original's service is removed once, before Matter frees the shared
// responder; nothing publishes it again.
void retire_published() {
    install_boot();
    install_interfaces();
    install_retirement();
    original();
    app_main();
    CHECK(count("mdns_init") == 1 && network.address_updates == 1 && network.services.size() == 1);
    amity_seam::clear_calls();
    CHECK(registered.lifecycle.retire() == ESP_OK);
    CHECK(retirement_calls() == published_retirement && network.services.empty() && !network.responder);
    CHECK(!original_interfaces_enabled.load());
    amity_seam::clear_calls();
    refresh_admin_mdns();
    start_admin_mdns();
    CHECK(registered.lifecycle.retire() == ESP_OK);
    CHECK(retirement_calls() == headless_retirement);
    CHECK(count("mdns_init") == 0 && count("mdns_delegate_hostname_set_address") == 0);
}

// A failed step neither stops the later ones nor hides its error. The first
// error wins.
void retire_with(std::initializer_list<std::pair<const char *, esp_err_t>> failures, esp_err_t expected) {
    install_boot();
    install_interfaces();
    install_retirement();
    original();
    app_main();
    for (const auto &[step, error] : failures) {
        const std::string name = step;
        if (name == "fence") install<&amity::HubService::retire_membership>([error = error](amity::HubService &) { return error; });
        if (name == "web") install<&web_admin::stop>([error = error] { return error; });
        if (name == "matter") {
            install<&amity_matter_set_controller_enabled>([error = error](bool enabled) {
                CHECK(!enabled);
                network.responder = false;
                return error;
            });
        }
        if (name == "homekit") install<&amity_homekit::stop>([error = error] { return error; });
        if (name == "mdns") {
            install<&mdns_service_remove_for_host>([error = error](const char *, const char *, const char *, const char *) {
                CHECK(network.responder);
                return error;
            });
        }
    }
    amity_seam::clear_calls();
    CHECK(registered.lifecycle.retire() == expected);
    CHECK(retirement_calls() == published_retirement);
    // The service is never removed twice.
    amity_seam::clear_calls();
    CHECK(registered.lifecycle.retire() == expected);
    CHECK(count("mdns_service_remove_for_host") == 0);
}
void retire_fence_fails() { retire_with({{"fence", ESP_ERR_TIMEOUT}}, ESP_ERR_TIMEOUT); }
void retire_web_fails() { retire_with({{"web", ESP_ERR_INVALID_STATE}}, ESP_ERR_INVALID_STATE); }
void retire_matter_fails() { retire_with({{"matter", ESP_ERR_NO_MEM}}, ESP_ERR_NO_MEM); }
void retire_homekit_fails() { retire_with({{"homekit", ESP_FAIL}}, ESP_FAIL); }
void retire_errors_ranked() {
    retire_with({{"fence", ESP_ERR_TIMEOUT}, {"web", ESP_ERR_INVALID_STATE}, {"matter", ESP_ERR_NO_MEM},
                 {"homekit", ESP_FAIL}},
                ESP_ERR_TIMEOUT);
}
void retire_later_errors_ranked() {
    retire_with({{"web", ESP_ERR_INVALID_STATE}, {"matter", ESP_ERR_NO_MEM}, {"homekit", ESP_FAIL}}, ESP_ERR_INVALID_STATE);
    install<&amity_matter_set_controller_enabled>([](bool) { return ESP_ERR_NO_MEM; });
    install<&web_admin::stop>([] { return ESP_OK; });
    CHECK(registered.lifecycle.retire() == ESP_ERR_NO_MEM);
}
// A failed removal is reported, not returned.
void retire_mdns_removal_fails() {
    retire_with({{"mdns", ESP_FAIL}}, ESP_OK);
    CHECK(amity_fake::logged("Administration mDNS removal: ESP_FAIL"));
}

// A service that never registered is never removed.
void retire_unregistered() {
    install_boot();
    install_interfaces();
    install_retirement();
    original();
    install<&mdns_service_add_for_host>([](const char *, const char *, const char *, const char *, uint16_t,
                                           mdns_txt_item_t *, size_t) { return ESP_FAIL; });
    app_main();
    CHECK(original_interfaces_enabled.load() && network.services.empty());
    CHECK(amity_fake::logged("Administration discovery is pending; use the DHCP address"));
    amity_seam::clear_calls();
    CHECK(registered.lifecycle.retire() == ESP_OK);
    CHECK(retirement_calls() == headless_retirement);
}

// Retirement waits for a publication in flight, removes what it published, and
// only then lets Matter free the responder.
void retire_in_flight() {
    install_boot();
    install_network();
    install_retirement();
    app_main();
    std::mutex mutex;
    std::condition_variable changed;
    bool adding = false, released = false, at_web = false;
    std::vector<std::string> events;
    const auto event = [&](const char *name) {
        std::lock_guard<std::mutex> lock(mutex);
        events.push_back(name);
        changed.notify_all();
    };
    install<&mdns_service_add_for_host>([&](const char *, const char *, const char *, const char *hostname, uint16_t,
                                            mdns_txt_item_t *, size_t) {
        CHECK(network.responder);
        {
            std::unique_lock<std::mutex> lock(mutex);
            adding = true;
            changed.notify_all();
            CHECK(changed.wait_for(lock, std::chrono::seconds(60), [&] { return released; }));
        }
        network.services.insert(hostname);
        event("mdns");
        return ESP_OK;
    });
    install<&amity::HubService::retire_membership>([&](amity::HubService &) {
        event("retire");
        return ESP_OK;
    });
    install<&web_admin::stop>([&] {
        CHECK(!original_interfaces_enabled.load());
        {
            std::lock_guard<std::mutex> lock(mutex);
            events.push_back("web-stop");
            at_web = true;
        }
        changed.notify_all();
        return ESP_OK;
    });
    install<&mdns_service_remove_for_host>([&](const char *, const char *, const char *, const char *hostname) {
        CHECK(network.responder);
        network.services.erase(hostname);
        event("mdns-remove");
        return ESP_OK;
    });
    install<&amity_matter_set_controller_enabled>([&](bool enabled) {
        CHECK(!enabled);
        network.responder = false;
        event("matter-stop");
        return ESP_OK;
    });
    install<&amity_homekit::stop>([&] {
        event("homekit-stop");
        return ESP_OK;
    });
    // The setup task enabled the interfaces and is publishing them.
    original_interfaces_enabled.store(true);
    std::thread publisher(start_admin_mdns);
    {
        std::unique_lock<std::mutex> lock(mutex);
        CHECK(changed.wait_for(lock, std::chrono::seconds(60), [&] { return adding; }));
    }
    esp_err_t retired = ESP_FAIL;
    std::thread retiring([&] { retired = registered.lifecycle.retire(); });
    {
        std::unique_lock<std::mutex> lock(mutex);
        CHECK(changed.wait_for(lock, std::chrono::seconds(60), [&] { return at_web; }));
        CHECK(!original_interfaces_enabled.load());
        CHECK(std::find(events.begin(), events.end(), "matter-stop") == events.end());
        released = true;
        changed.notify_all();
    }
    publisher.join();
    retiring.join();
    CHECK(retired == ESP_OK && network.services.empty());
    CHECK((events == std::vector<std::string>{"retire", "web-stop", "mdns", "mdns-remove", "matter-stop", "homekit-stop"}));
}

// A short setup press offers Matter setup to a ready, eligible, unconfigured
// board without fabrics; a long one opens the Add Amity window.
void setup_button_matter() {
    install_boot();
    app_main();
    install<&amity::radio::reserve_consortium>([](bool inviter, uint64_t &generation) {
        CHECK(!inviter);
        generation = 77;
        return ESP_OK;
    });
    install<&amity::consortium::runtime_open_enrollment>([](uint64_t generation) {
        CHECK(generation == 77);
        return ESP_OK;
    });
    amity_seam::clear_calls();
    board.firmware_ready = false;
    registered.setup(false, registered.setup_context);
    registered.setup(true, registered.setup_context);
    CHECK((amity_seam::calls() == std::vector<std::string>{"system_services::firmware_ready", "system_services::firmware_ready"}));
    board.firmware_ready = true;
    registered.setup(false, registered.setup_context);
    CHECK(count("amity_matter_open_commissioning") == 1 && count("amity::radio::reserve_consortium") == 0);
    registered.setup(true, registered.setup_context);
    CHECK(count("amity::consortium::runtime_open_enrollment") == 1 && count("amity_matter_open_commissioning") == 1);
    // Another Amity's Add window is open.
    board.setup_eligible = false;
    registered.setup(false, registered.setup_context);
    board.setup_eligible = true;
    // A member, or a board with Matter fabrics.
    board.status.member = true;
    board.status.phase = "member";
    board.setup_eligible = false;
    registered.setup(false, registered.setup_context);
    board.status = awaiting_setup();
    board.setup_eligible = true;
    board.fabrics = 1;
    registered.setup(false, registered.setup_context);
    board.fabrics = 0;
    // A board with activities, running or saved.
    board.snapshot.activities.push_back({});
    registered.setup(false, registered.setup_context);
    board.snapshot.activities.clear();
    CHECK(count("amity_matter_open_commissioning") == 1);
    // A saved configuration without activities or equipment is not configured.
    CHECK(hub.configure_passive_metadata(saved(configuration({}))) == ESP_OK);
    registered.setup(false, registered.setup_context);
    CHECK(count("amity_matter_open_commissioning") == 2);
    CHECK(hub.configure_passive_metadata(saved(configuration({"Watch"}))) == ESP_OK);
    registered.setup(false, registered.setup_context);
    CHECK(count("amity_matter_open_commissioning") == 2);
}

// A short press on a main opens Matter setup only while the main has no network
// address, read at the press, and no Matter fabric. A paired remote does not
// prevent it, and a press while setup is open changes nothing.
void setup_button_main() {
    install_boot();
    install_interfaces();
    original();
    board.configuration = saved(configuration({"Watch"}));
    board.remotes = 1;
    app_main();
    CHECK(original_interfaces_enabled.load() && board.windows == 0 && !network.up);
    // Whether a press opens a new window.
    const auto opens = [] {
        board.window_open = false;
        const auto before = board.windows;
        registered.setup(false, registered.setup_context);
        CHECK(board.windows - before <= 1 && board.window_open == (board.windows != before));
        return board.window_open;
    };
    CHECK(opens());
    registered.setup(false, registered.setup_context);
    CHECK(board.windows == 1 && board.window_open);

    network.up = true;
    CHECK(opens());
    network.address = 0x0201a8c0;
    CHECK(!opens());
    network.up = false;
    CHECK(opens());
    network.station_exists = false;
    CHECK(opens());
    network.station_exists = true;

    board.fabrics = 1;
    CHECK(!opens());
    board.fabrics = 0;
    board.status_failures = 1;
    CHECK(!opens());
    board.firmware_ready = false;
    CHECK(!opens());
    board.firmware_ready = true;
    board.status.authority_ready = false;
    CHECK(!opens());
    board.status = awaiting_setup();
    member();
    CHECK(!opens());
    // The live role decides, whatever else is reported.
    board.status.coordinator = board.status.authority_ready = board.setup_eligible = true;
    CHECK(!opens());
    CHECK(count("amity::radio::reserve_consortium") == 0);
}

// Add Amity reserves the shared radio, then opens the enrollment window; it
// releases only the generation it acquired when the window does not open, and
// never opens Matter.
void setup_button_add() {
    install_boot();
    app_main();
    esp_err_t reserve = ESP_OK, enrollment = ESP_OK;
    install<&amity::radio::reserve_consortium>([&](bool inviter, uint64_t &generation) {
        CHECK(!inviter);
        generation = reserve == ESP_OK ? 77 : 0;
        return reserve;
    });
    install<&amity::consortium::runtime_open_enrollment>([&](uint64_t generation) {
        CHECK(generation == 77);
        return enrollment;
    });
    install<&amity::radio::release>([](uint64_t generation) { CHECK(generation == 77); });
    const auto press = [] {
        amity_seam::clear_calls();
        registered.setup(true, registered.setup_context);
        return calls({"amity::radio::reserve_consortium", "amity::consortium::runtime_open_enrollment",
                      "amity::radio::release", "amity_matter_open_commissioning"});
    };
    board.firmware_ready = false;
    CHECK(press().empty());
    board.firmware_ready = true;
    board.status.initialized = false;
    CHECK(press().empty());
    board.status.initialized = true;
    reserve = ESP_ERR_INVALID_STATE;
    CHECK((press() == std::vector<std::string>{"amity::radio::reserve_consortium"}));
    reserve = ESP_OK;
    enrollment = ESP_ERR_INVALID_STATE;
    CHECK((press() == std::vector<std::string>{"amity::radio::reserve_consortium",
                                               "amity::consortium::runtime_open_enrollment", "amity::radio::release"}));
    enrollment = ESP_OK;
    CHECK((press() ==
           std::vector<std::string>{"amity::radio::reserve_consortium", "amity::consortium::runtime_open_enrollment"}));
}

// The setup task of a fresh board, which polls every 200 ms.
void install_setup_task() {
    install_interfaces();
    install<&amity_matter_controller_enrollment_complete>([] { return board.enrolled; });
    install<&amity::HubService::transition_coordinator_authority>([](amity::HubService &, bool enabled) {
        CHECK(enabled && board.status.coordinator);
        return ESP_OK;
    });
    install<&amity::consortium::runtime_claim_original_controller>([] {
        if (board.claim != ESP_OK) {
            if (board.claim_lost) board.claim_lost();
            return board.claim;
        }
        board.status.coordinator = board.status.authority_ready = true;
        board.status.phase = "coordinator";
        return ESP_OK;
    });
}
// The setup task polls every 200 ms. It may wait at most limit times, and
// then runs at each wait.
void polls(unsigned limit, std::function<void()> then = {}) {
    amity_fake::on_delay([limit, then = std::move(then)](TickType_t ticks) {
        CHECK(ticks == pdMS_TO_TICKS(200));
        if (amity_fake::delays() > limit) amity_test::fail(__FILE__, __LINE__, "the setup task kept waiting");
        if (then) then();
    });
}
// Runs the setup task until it deletes itself, checking its frame is gone by then.
void run_setup_task() {
    bool deleted = false;
    const long holders = board.configuration ? board.configuration.use_count() + 1 : 0;
    on_task_delete = [&] {
        CHECK(allocations::live() == 0);
        CHECK(!board.configuration || board.configuration.use_count() == holders);
        deleted = true;
    };
    amity_fake::run_task(task("await_setup"));
    CHECK(deleted && tasks_named("await_setup").front().state == amity_fake::Task::State::deleted);
}

// Setup waits for a station that is up with an address, then for Matter
// commissioning evidence, and only then claims the original role, promotes the
// hub, loads and activates the configuration, publishes its revision and starts
// the administration hostname, HTTPS, the remote worker, the remote and HomeKit.
void await_claim() {
    install_boot();
    install_setup_task();
    board.enrolled = true;
    app_main();
    board.configuration = saved(configuration({"Watch"}), 3);
    // The station keeps its last address while it is down.
    network.address = 0x0a00000a;
    amity_seam::clear_calls();
    polls(3, [] {
        CHECK(!original_interfaces_enabled.load() && tasks_named("remote_input").empty());
        if (amity_fake::delays() == 1) {
            CHECK(count("amity_matter_controller_enrollment_complete") == 0);
            network.up = true;
            network.address = 0;
        }
        if (amity_fake::delays() == 2) {
            CHECK(count("amity_matter_controller_enrollment_complete") == 0);
            network.address = 0x0a00000a;
            board.enrolled = false;
        }
        if (amity_fake::delays() == 3) {
            CHECK(count("amity_matter_controller_enrollment_complete") == 1);
            CHECK(count("amity::consortium::runtime_claim_original_controller") == 0);
            board.enrolled = true;
        }
    });
    install<&amity::consortium::runtime_configuration_changed>([](uint64_t revision) { CHECK(revision == 3); });
    run_setup_task();
    CHECK(amity_fake::delays() == 3 && original_interfaces_enabled.load());
    CHECK((calls({"amity::consortium::runtime_claim_original_controller", "amity::HubService::transition_coordinator_authority",
                  "web_admin::load", "web_admin::finish_configuration_activation",
                  "amity::consortium::runtime_configuration_changed", "mdns_service_add_for_host", "web_admin::start",
                  "ble_remote_start", "amity_homekit::start"}) ==
           std::vector<std::string>{"amity::consortium::runtime_claim_original_controller",
                                    "amity::HubService::transition_coordinator_authority", "web_admin::load",
                                    "web_admin::finish_configuration_activation",
                                    "amity::consortium::runtime_configuration_changed", "mdns_service_add_for_host",
                                    "web_admin::start", "ble_remote_start", "amity_homekit::start"}));
    CHECK(board.loads == (std::vector<bool>{true, false}) && tasks_named("remote_input").size() == 1);
    CHECK(amity_fake::logged("Original Amity setup complete. Administration: https://amity-test.local"));
}

// A member, a member decision that wins the claim, a prepared candidate and a
// board that needs recovery never claim the original role.
void await_member() {
    install_boot();
    app_main();
    member();
    polls(0);
    run_setup_task();
    CHECK(!original_interfaces_enabled.load() && tasks_named("remote_input").empty());
}
void await_claim_lost() {
    install_boot();
    install_setup_task();
    app_main();
    network.up = true;
    network.address = 0x0a00000a;
    board.enrolled = true;
    board.claim = ESP_ERR_INVALID_STATE;
    board.claim_lost = member;
    polls(1);
    amity_seam::clear_calls();
    run_setup_task();
    CHECK(count("amity::consortium::runtime_claim_original_controller") == 1 && board.status.member);
    CHECK((calls({"amity::consortium::runtime_claim_original_controller",
                  "amity::HubService::transition_coordinator_authority", "web_admin::load"}) ==
           std::vector<std::string>{"amity::consortium::runtime_claim_original_controller"}));
    CHECK(!original_interfaces_enabled.load() && tasks_named("remote_input").empty());
}
void await_prepared() {
    install_boot();
    install_setup_task();
    app_main();
    network.up = true;
    network.address = 0x0a00000a;
    board.enrolled = true;
    board.status.phase = "prepared";
    board.claim = ESP_ERR_INVALID_STATE;
    polls(1, member);
    amity_seam::clear_calls();
    run_setup_task();
    CHECK(count("amity::consortium::runtime_claim_original_controller") == 1 && amity_fake::delays() == 1);
    CHECK(!original_interfaces_enabled.load() && tasks_named("remote_input").empty());
}
void await_recovery() {
    install_boot();
    app_main();
    board.status.phase = "recovery_required";
    polls(0);
    run_setup_task();
    CHECK(!original_interfaces_enabled.load());
}

// The automatic Matter setup at boot. A board's boot opens one 300 s window
// when its firmware is healthy, its runtime is initialized, it is not a member,
// it is eligible for original setup or a proven original with authority and no
// paired remote, and Matter has no fabric. It needs no station address or
// button.

// The seam calls named after the first call of marker.
std::size_t calls_after(const char *marker, const char *name) {
    const auto all = amity_seam::calls();
    auto at = std::find(all.begin(), all.end(), marker);
    return at == all.end() ? 0 : std::size_t(std::count(at, all.end(), name));
}

// Boots and expects one window, opened after the local boot is confirmed and
// the configuration activated, before the setup task, without waiting.
void expect_boot_window() {
    install<&amity_matter_open_commissioning>([](uint16_t seconds) {
        CHECK(count("system_services::confirm_firmware") == 1 && count("web_admin::finish_configuration_activation") == 1);
        CHECK(tasks_named("await_setup").empty());
        return open_window(seconds);
    });
    app_main();
    CHECK(board.windows == 1 && board.window_open && count("amity_matter_open_commissioning") == 1);
    CHECK(amity_fake::delays() == 0);
    CHECK(amity_fake::logged("Matter setup opened automatically; no Matter pairing is saved"));
}
void matter_boot_unclaimed() {
    install_boot();
    expect_boot_window();
    CHECK(tasks_named("await_setup").size() == 1);
}
// Saved activities and running activities do not matter at boot.
void matter_boot_configured() {
    install_boot();
    board.configuration = saved(configuration({"Watch", "Listen"}));
    board.snapshot.activities.push_back({});
    expect_boot_window();
    CHECK(hub.active_configuration() && hub.active_configuration()->activities.size() == 2);
}
void matter_boot_original() {
    install_boot();
    install_interfaces();
    original();
    board.configuration = saved(configuration({"Watch"}));
    expect_boot_window();
    CHECK(original_interfaces_enabled.load());
}

// Each retry waits 100 ms.
void retries_every_100_ms(std::function<void()> then = {}) {
    amity_fake::on_delay([then = std::move(then)](TickType_t ticks) {
        CHECK(ticks == pdMS_TO_TICKS(100));
        if (then) then();
    });
}
// An unclaimed board has no admin page to open setup from, so it opens whatever
// is stored.
void matter_boot_unclaimed_remote() {
    install_boot();
    install<&ble_remote_get_status>([](ble_remote_status_t *status) {
        *status = {};
        status->ready = true;
        status->count = 1;
    });
    expect_boot_window();
}
// A main with a paired remote decides not to open, whether the remote is asleep
// or connected. That is no failure: it is neither retried nor logged as one.
template <bool connected> void matter_boot_original_remote() {
    install_boot();
    install_interfaces();
    original();
    board.remotes = connected ? 2 : 1;
    board.remote_connected = connected;
    app_main();
    CHECK(count("amity_matter_open_commissioning") == 0 && board.windows == 0);
    CHECK(count("ble_remote_get_status") == 1 && amity_fake::delays() == 0);
    CHECK(amity_fake::logged("Matter setup not opened automatically; a remote is paired"));
    CHECK(!amity_fake::logged("Could not open Matter setup automatically"));
}
// Remotes that are not known yet are neither none nor some: it asks again.
template <unsigned remotes> void matter_boot_remotes_unknown() {
    install_boot();
    install_interfaces();
    original();
    board.remotes = remotes;
    board.remotes_unknown = 2;
    retries_every_100_ms();
    app_main();
    CHECK(count("ble_remote_get_status") == 3 && amity_fake::delays() == 2);
    CHECK(board.windows == (remotes ? 0 : 1) && count("amity_matter_open_commissioning") == board.windows);
    CHECK(amity_fake::logged("Matter setup not opened automatically; a remote is paired") == (remotes != 0));
}
void matter_boot_remotes_never_known() {
    install_boot();
    install_interfaces();
    original();
    board.remotes_unknown = 1000;
    retries_every_100_ms();
    app_main();
    CHECK(count("amity_matter_open_commissioning") == 0 && amity_fake::delays() == 49);
    CHECK(amity_fake::logged("Could not open Matter setup automatically: ESP_ERR_NOT_FINISHED"));
}

// Boots and expects no window, and no Matter status read for it.
void expect_no_boot_window() {
    app_main();
    CHECK(count("amity_matter_open_commissioning") == 0 && board.windows == 0);
    CHECK(calls_after("web_admin::finish_configuration_activation", "amity_matter_get_status") == 0);
    CHECK(amity_fake::delays() == 0);
}
void matter_boot_fabric() {
    install_boot();
    board.fabrics = 1;
    app_main();
    CHECK(count("amity_matter_open_commissioning") == 0 && amity_fake::delays() == 0);
}
void matter_boot_original_fabrics() {
    install_boot();
    install_interfaces();
    original();
    board.fabrics = 5;
    app_main();
    CHECK(count("amity_matter_open_commissioning") == 0 && amity_fake::delays() == 0);
}
// The status read for the boot decides, even when the runtime's separate
// eligibility answer disagrees: a member opens no window.
void matter_boot_member() {
    install_boot();
    member();
    board.setup_eligible = true;
    expect_no_boot_window();
}
void matter_boot_prepared() {
    install_boot();
    member();
    board.startup.role = RuntimeStartup::prepared;
    board.status.phase = "prepared";
    expect_no_boot_window();
}
void matter_boot_retired() {
    install_boot();
    board.status.phase = "retired";
    board.setup_eligible = false;
    expect_no_boot_window();
}
void matter_boot_recovery() {
    install_boot();
    board.startup.role = RuntimeStartup::recovery_required;
    board.status.phase = "recovery_required";
    board.setup_eligible = false;
    expect_no_boot_window();
}
// Nor does a runtime that is not initialized.
void matter_boot_uninitialized() {
    install_boot();
    board.status.initialized = false;
    expect_no_boot_window();
}
void matter_boot_without_authority() {
    install_boot();
    original();
    board.status.authority_ready = false;
    expect_no_boot_window();
}
void matter_boot_enrollment_open() {
    install_boot();
    board.status.phase = "enrollment_open";
    board.setup_eligible = false;
    expect_no_boot_window();
}
void matter_boot_firmware_not_ready() {
    install_boot();
    board.firmware_ready = false;
    expect_no_boot_window();
}
void matter_boot_without_consortium() {
    install_boot();
    board.group_start = ESP_FAIL;
    expect_no_boot_window();
}
void matter_boot_without_activation() {
    install_boot();
    board.activation = ESP_FAIL;
    expect_no_boot_window();
}

// Failures that start after the configuration is activated, so they reach only
// the boot setup, not the setup code app_main prints before.
void after_activation(std::function<void()> failures) {
    install<&web_admin::finish_configuration_activation>([failures = std::move(failures)] {
        failures();
        return board.activation;
    });
}
void matter_boot_status_invalid() {
    install_boot();
    after_activation([] { board.status_result = ESP_ERR_INVALID_STATE; });
    app_main();
    CHECK(calls_after("web_admin::finish_configuration_activation", "amity_matter_get_status") == 1);
    CHECK(count("amity_matter_open_commissioning") == 0 && amity_fake::delays() == 0);
}
void matter_boot_open_retry() {
    install_boot();
    board.open_failures = 2;
    retries_every_100_ms();
    app_main();
    CHECK(count("amity_matter_open_commissioning") == 3 && board.windows == 1 && amity_fake::delays() == 2);
}
void matter_boot_status_retry() {
    install_boot();
    after_activation([] { board.status_failures = 2; });
    retries_every_100_ms();
    app_main();
    CHECK(calls_after("web_admin::finish_configuration_activation", "amity_matter_get_status") == 3);
    CHECK(count("amity_matter_open_commissioning") == 1 && board.windows == 1 && amity_fake::delays() == 2);
}
void matter_boot_open_exhausted() {
    install_boot();
    board.open_result = ESP_FAIL;
    retries_every_100_ms();
    app_main();
    CHECK(count("amity_matter_open_commissioning") == 50 && board.windows == 0 && amity_fake::delays() == 49);
    CHECK(amity_fake::logged("Could not open Matter setup automatically: ESP_FAIL"));
}
void matter_boot_status_exhausted() {
    install_boot();
    after_activation([] { board.status_result = ESP_FAIL; });
    retries_every_100_ms();
    app_main();
    CHECK(calls_after("web_admin::finish_configuration_activation", "amity_matter_get_status") == 50);
    CHECK(count("amity_matter_open_commissioning") == 0 && amity_fake::delays() == 49);
}
// Opening a window waits for the shared radio itself, so a radio that stayed
// busy is not waited for again.
void matter_boot_radio_busy() {
    install_boot();
    board.open_result = ESP_ERR_TIMEOUT;
    app_main();
    CHECK(count("amity_matter_open_commissioning") == 1 && board.windows == 0 && amity_fake::delays() == 0);
    CHECK(amity_fake::logged("Could not open Matter setup automatically: ESP_ERR_TIMEOUT"));
}
void matter_boot_open_invalid() {
    install_boot();
    board.open_result = ESP_ERR_INVALID_STATE;
    app_main();
    CHECK(count("amity_matter_open_commissioning") == 1 && board.windows == 0 && amity_fake::delays() == 0);
}
// Each retry reads the live fabrics and role again.
void matter_boot_fabric_appears() {
    install_boot();
    board.open_result = ESP_FAIL;
    retries_every_100_ms([] { board.fabrics = 1; });
    app_main();
    CHECK(count("amity_matter_open_commissioning") == 1 && board.windows == 0 && amity_fake::delays() == 1);
}
void matter_boot_role_changes() {
    install_boot();
    board.open_result = ESP_FAIL;
    retries_every_100_ms([] {
        member();
        board.status.phase = "prepared";
    });
    app_main();
    CHECK(count("amity_matter_open_commissioning") == 1 && board.windows == 0 && amity_fake::delays() == 1);
}
void matter_boot_authority_lost() {
    install_boot();
    install_interfaces();
    original();
    board.open_result = ESP_FAIL;
    retries_every_100_ms([] { board.status.authority_ready = false; });
    app_main();
    CHECK(count("amity_matter_open_commissioning") == 1 && board.windows == 0 && amity_fake::delays() == 1);
}

// After the boot window closes, a short setup press offers it again; not once
// a fabric exists. Neither opens the Add Amity window.
void matter_button_reopens() {
    install_boot();
    app_main();
    CHECK(board.windows == 1);
    board.window_open = false;
    registered.setup(false, registered.setup_context);
    CHECK(board.windows == 2);
    board.fabrics = 1;
    board.window_open = false;
    registered.setup(false, registered.setup_context);
    CHECK(board.windows == 2 && !board.window_open);
}

// Wi-Fi power save: after Matter initialized networking and before network
// diagnostics, the hardware profile and the consortium transport, app_main
// reads the mode, turns power save off, reads it again and logs both modes,
// once. Any failure, or a mode that stays on, stops the boot.
const std::vector<std::string> wifi_policy_order{"amity_matter_start", "esp_wifi_get_ps", "esp_wifi_set_ps",
                                                 "esp_wifi_get_ps", "amity::network_diagnostics::start",
                                                 "amity::consortium::runtime_set_hardware_profile",
                                                 "amity::consortium::runtime_start"};
std::vector<std::string> wifi_policy_calls() {
    return calls({"amity_matter_start", "esp_wifi_get_ps", "esp_wifi_set_ps", "amity::network_diagnostics::start",
                  "amity::consortium::runtime_set_hardware_profile", "amity::consortium::runtime_start"});
}
// The modes are logged once, after they are read back, and diagnostics start
// with power save off.
void watch_wifi_policy() {
    amity_fake::on_log([](const amity_fake::LogLine &line) {
        if (line.message.rfind("Wi-Fi power save:", 0) != 0) return;
        CHECK(line.level == ESP_LOG_INFO && line.tag == "amity");
        CHECK(count("esp_wifi_get_ps") == 2 && count("esp_wifi_set_ps") == 1);
        CHECK(count("amity::network_diagnostics::start") == 0);
    });
    install<&amity::network_diagnostics::start>([] {
        CHECK(board.power_save == WIFI_PS_NONE && count("esp_wifi_get_ps") == 2 && count("esp_wifi_set_ps") == 1);
    });
}
std::vector<std::string> wifi_policy_lines() {
    std::vector<std::string> out;
    for (const auto &line : amity_fake::log_lines()) {
        if (line.message.rfind("Wi-Fi power save:", 0) == 0) out.push_back(line.message);
    }
    return out;
}
// The transport starts at the installed configuration's revision.
void expect_transport_revision(uint64_t expected) {
    install<&amity::consortium::runtime_start>([expected](model::ConsortiumId group, model::OctopusId local,
                                                          model::BootId boot, uint64_t revision) {
        CHECK(group == consortium && local == octopus && boot == boot_identity && revision == expected);
        return ESP_OK;
    });
}
void wifi_policy_unclaimed() {
    install_boot();
    watch_wifi_policy();
    board.configuration = saved(configuration({"Watch"}), 11);
    expect_transport_revision(11);
    app_main();
    CHECK(wifi_policy_calls() == wifi_policy_order && board.power_save == WIFI_PS_NONE);
    CHECK(wifi_policy_lines() == std::vector<std::string>{"Wi-Fi power save: previous=1 current=0"});
}
// In an outage every attempt to reconnect ends in a disconnect event, and the
// driver warns whenever HomeKit or Matter asks for the access point. The log
// keeps each reason once and none of the warnings, until Wi-Fi is back.
void wifi_outage() {
    install_boot();
    app_main();
    const auto lines = [] {
        std::vector<std::string> out;
        for (const auto &line : amity_fake::log_lines())
            if (line.tag == "wifi" || line.message.rfind("Wi-Fi ", 0) == 0) out.push_back(line.message);
        return out;
    };
    const auto driver = [] {
        esp_log_write(ESP_LOG_WARN, "wifi", "no access point");
        esp_log_write(ESP_LOG_ERROR, "wifi", "driver error");
    };
    const auto disconnected = [](uint8_t reason, int8_t rssi) {
        wifi_event_sta_disconnected_t event{};
        event.reason = reason;
        event.rssi = rssi;
        registered.wifi_events(nullptr, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &event);
    };
    auto expected = lines();
    for (unsigned outage = 0; outage < 2; ++outage) {
        driver();
        disconnected(200, -80);
        for (unsigned attempt = 0; attempt < 50; ++attempt) disconnected(attempt % 7 ? 201 : 205, -128);
        driver();
        wifi_event_sta_connected_t event{};
        event.channel = 6;
        registered.wifi_events(nullptr, WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, &event);
        for (const char *line : {"no access point", "driver error", "Wi-Fi disconnected: reason=200 RSSI=-80 dBm",
                                 "Wi-Fi disconnected: reason=205 RSSI=-128 dBm", "Wi-Fi disconnected: reason=201 RSSI=-128 dBm",
                                 "driver error", "Wi-Fi associated: channel=6"})
            expected.push_back(line);
        CHECK(lines() == expected);
    }
}
// A member applies the same policy; without a saved configuration the
// transport starts at revision 1.
void wifi_policy_member() {
    install_boot();
    member();
    watch_wifi_policy();
    expect_transport_revision(1);
    app_main();
    CHECK(wifi_policy_calls() == wifi_policy_order && board.power_save == WIFI_PS_NONE);
    CHECK(wifi_policy_lines() == std::vector<std::string>{"Wi-Fi power save: previous=1 current=0"});
}
void wifi_policy_already_off() {
    install_boot();
    watch_wifi_policy();
    board.power_save = WIFI_PS_NONE;
    app_main();
    CHECK(wifi_policy_calls() == wifi_policy_order);
    CHECK(wifi_policy_lines() == std::vector<std::string>{"Wi-Fi power save: previous=0 current=0"});
}
void wifi_policy_max_modem() {
    install_boot();
    watch_wifi_policy();
    board.power_save = WIFI_PS_MAX_MODEM;
    app_main();
    CHECK(wifi_policy_calls() == wifi_policy_order);
    CHECK(wifi_policy_lines() == std::vector<std::string>{"Wi-Fi power save: previous=2 current=0"});
}

// Boots and expects the boot to stop at the check of expression with error,
// before the hardware profile and the transport.
void expect_boot_stops(const char *expression, esp_err_t error) {
    try {
        app_main();
        amity_test::fail(__FILE__, __LINE__, "the boot ignored a failed Wi-Fi policy");
    } catch (const amity_fake::ErrorCheckFailed &failure) {
        CHECK(failure.error == error && failure.expression == expression);
    }
    CHECK(count("amity::consortium::runtime_set_hardware_profile") == 0 && count("amity::consortium::runtime_start") == 0);
    CHECK(count("amity::network_diagnostics::start") == 0);
}
void wifi_policy_matter_fails() {
    install_boot();
    board.matter_start = ESP_ERR_TIMEOUT;
    expect_boot_stops("amity_matter_start(&callbacks)", ESP_ERR_TIMEOUT);
    CHECK(count("esp_wifi_get_ps") == 0 && count("esp_wifi_set_ps") == 0 && wifi_policy_lines().empty());
}
void wifi_policy_read_fails() {
    install_boot();
    board.read_error = ESP_ERR_INVALID_SIZE;
    expect_boot_stops("configure_wifi_latency_policy()", ESP_ERR_INVALID_SIZE);
    CHECK(count("esp_wifi_get_ps") == 1 && count("esp_wifi_set_ps") == 0 && wifi_policy_lines().empty());
}
void wifi_policy_set_fails() {
    install_boot();
    board.set_error = ESP_ERR_NOT_SUPPORTED;
    expect_boot_stops("configure_wifi_latency_policy()", ESP_ERR_NOT_SUPPORTED);
    CHECK(count("esp_wifi_get_ps") == 1 && count("esp_wifi_set_ps") == 1 && wifi_policy_lines().empty());
}
void wifi_policy_verify_fails() {
    install_boot();
    board.verify_error = ESP_ERR_INVALID_RESPONSE;
    expect_boot_stops("configure_wifi_latency_policy()", ESP_ERR_INVALID_RESPONSE);
    CHECK(count("esp_wifi_get_ps") == 2 && count("esp_wifi_set_ps") == 1 && wifi_policy_lines().empty());
}
// Power save that stays on stops the boot after logging both modes.
void wifi_policy_stays_on() {
    install_boot();
    board.power_save_ignored = true;
    expect_boot_stops("configure_wifi_latency_policy()", ESP_ERR_INVALID_STATE);
    CHECK(count("esp_wifi_get_ps") == 2 && count("esp_wifi_set_ps") == 1);
    CHECK(wifi_policy_lines() == std::vector<std::string>{"Wi-Fi power save: previous=1 current=1"});
}

// A remote key release goes to the hub at once and is logged once the call
// has returned: a warning when the call took more than 100 ms, otherwise an
// info line, with the key, the activity generation, the time the call took
// and whether the hub accepted it.
void release_timing() {
    bool inside = false, admitted = true;
    int64_t delay = 0;
    std::vector<uint8_t> released;
    install<&amity::HubService::release_key>([&](amity::HubService &, uint8_t key) {
        inside = true;
        released.push_back(key);
        amity_fake::advance_us(delay);
        inside = false;
        return admitted;
    });
    amity_fake::on_log([&](const amity_fake::LogLine &line) {
        if (line.tag == "remote_input") CHECK(!inside);
    });
    for (const auto &[elapsed, accepted] : {std::pair<int64_t, bool>{5000, true}, {100000, true}, {100001, false}}) {
        delay = elapsed;
        admitted = accepted;
        const auto before = amity_fake::log_lines().size();
        CHECK(submit_remote_release(4, 7) == accepted);
        const auto lines = amity_fake::log_lines();
        CHECK(lines.size() == before + 1);
        CHECK(lines.back().tag == "remote_input" && lines.back().level == (elapsed > 100000 ? ESP_LOG_WARN : ESP_LOG_INFO));
        CHECK(lines.back().message == "Key release stage=submit key=4 generation=7 elapsed_us=" + std::to_string(elapsed) +
                                          " accepted=" + (accepted ? "1" : "0"));
    }
    CHECK((released == std::vector<uint8_t>{4, 4, 4}));
}

// The remote input task over the real controller while activity 0 of
// generation 1 is current. Hub key calls are recorded as "hold <key>" for a
// remote key press, "press <key>" for a swipe step and "release <key>". Each
// turn of the task's loop reads the remote activity generation once; while no
// input is queued, that read runs the scenario's next step, and the task
// leaves after the last. The first step passes the startup release gate.
std::vector<std::string> hub_keys;
std::vector<int64_t> hub_press_times;
std::vector<std::function<void()>> input_steps;
bool input_setup = false; // An activity start is in progress.
void run_input_task(std::vector<std::function<void()>> steps) {
    input_steps = {[] { amity_fake::advance_us(int64_t(ble::RemoteInputController::wait_for_release_us)); }};
    input_steps.insert(input_steps.end(), steps.begin(), steps.end());
    install<&amity::HubService::set_coordinator_authority>([](amity::HubService &, bool) {});
    hub.set_coordinator_authority(true);
    original_interfaces_enabled.store(true);
    input_queue = xQueueCreate(32, sizeof(Input));
    volume_queue = xQueueCreate(8, sizeof(VolumeAdjustment));
    install<&amity::HubService::activity_setup_in_progress>([](const amity::HubService &) { return input_setup; });
    install<&amity::HubService::activity_selection>([](const amity::HubService &) { return uint32_t{0}; });
    install<&amity::HubService::activity_state>([](const amity::HubService &) {
        return amity::HubService::ActivityState{1, 0};
    });
    install<&amity::HubService::press_key_for_activity>([](amity::HubService &, uint8_t key, uint32_t generation,
                                                           bool repeat) {
        CHECK(generation == 1);
        hub_keys.push_back((repeat ? "hold " : "press ") + std::to_string(key));
        hub_press_times.push_back(esp_timer_get_time());
        return true;
    });
    install<&amity::HubService::release_key>([](amity::HubService &, uint8_t key) {
        hub_keys.push_back("release " + std::to_string(key));
        return true;
    });
    install<&amity::HubService::activity_generation>([](const amity::HubService &) {
        static std::size_t next = 0;
        if (!uxQueueMessagesWaiting(input_queue)) {
            if (next == input_steps.size()) throw amity_fake::LeaveTask{};
            input_steps[next++]();
        }
        return uint32_t{1};
    });
    try {
        input_task(nullptr);
    } catch (const amity_fake::LeaveTask &) {
    }
}
void atomic_key(uint8_t remote, uint16_t usage, bool down) { remote_key(remote, 0x07, usage, down, nullptr); }
void siri_buttons(uint8_t remote, uint16_t mask) {
    const uint8_t data[] = {static_cast<uint8_t>(mask), static_cast<uint8_t>(mask >> 8)};
    remote_siri(remote, BLE_REMOTE_SIRI_BUTTONS, data, sizeof(data), nullptr);
}
// One finger on a Siri Remote's touch surface, at x on the centre line.
void siri_touch(uint8_t remote, uint16_t time, int x, uint8_t pressure = 30) {
    uint8_t data[11]{0x32, static_cast<uint8_t>(time), static_cast<uint8_t>(time >> 8)};
    const unsigned packed_x = static_cast<unsigned>(x - 360) & 0xfff, packed_y = static_cast<unsigned>(-360) & 0xfff;
    data[4] = static_cast<uint8_t>(packed_x);
    data[5] = static_cast<uint8_t>((packed_x >> 8) | ((packed_y & 15) << 4));
    data[6] = static_cast<uint8_t>(packed_y >> 4);
    data[9] = pressure;
    data[10] = 8;
    remote_siri(remote, BLE_REMOTE_SIRI_TOUCH, data, sizeof(data), nullptr);
}
std::vector<std::string> input_log() {
    std::vector<std::string> out;
    for (const auto &line : amity_fake::log_lines())
        if (line.tag == "remote_input" && line.message.rfind("Key release stage", 0) != 0) out.push_back(line.message);
    return out;
}

// Two remotes control the system at once. Each keeps its own Siri button
// state, so one remote's report neither releases nor restarts the other's
// buttons, and its log names the remote. The same key held on both remotes is
// held once, until the last remote releases it.
void remote_input_two_remotes() {
    run_input_task({
        [] { siri_buttons(0, 0x200); },
        [] { siri_buttons(1, 0x400); },
        [] { siri_buttons(1, 0); },
        [] { siri_buttons(0, 0); },
        [] { siri_buttons(0, 0x002); },
        [] { atomic_key(1, 0x80, true); },
        [] { siri_buttons(0, 0); },
        [] { atomic_key(1, 0x80, false); },
    });
    CHECK((hub_keys == std::vector<std::string>{"hold 1", "hold 4", "release 4", "release 1", "hold 65", "release 65"}));
    CHECK((input_log() == std::vector<std::string>{
                              "Key press/release logging enabled",
                              "Siri: Up pressed (buttons=0x0200 remote=0)",
                              "Siri: Right pressed (buttons=0x0400 remote=1)",
                              "Siri: Right released (buttons=0x0000 remote=1)",
                              "Siri: Up released (buttons=0x0000 remote=0)",
                              "Siri: Volume Up pressed (buttons=0x0002 remote=0)",
                              "Atomic: Volume Up pressed (page=0x0007 usage=0x0080 remote=1)",
                              "Siri: Volume Up released (buttons=0x0000 remote=0)",
                              "Atomic: Volume Up released (page=0x0007 usage=0x0080 remote=1)",
                          }));
}

// A remote's lost link releases only its own keys. The other remote's hold
// continues, and the lost remote's unchanged state cannot replay a key.
void remote_input_disconnect() {
    run_input_task({
        [] { atomic_key(0, 0x4f, true); },
        [] { siri_buttons(1, 0x002); },
        [] { remote_disconnect(1, nullptr); },
        [] { CHECK((hub_keys == std::vector<std::string>{"hold 4", "hold 65", "release 65"})); },
        [] { siri_buttons(1, 0x002); },
        [] { atomic_key(0, 0x4f, false); },
        [] { siri_buttons(1, 0); },
        [] { siri_buttons(1, 0x002); },
        [] { siri_buttons(1, 0); },
    });
    CHECK((hub_keys ==
           std::vector<std::string>{"hold 4", "hold 65", "release 65", "release 4", "hold 65", "release 65"}));
    CHECK(amity_fake::logged("Remote input reset (remote=1)") && !amity_fake::logged("Remote input reset (remote=0)"));
}

// The buttons and the finger that a remote held when its link was lost stay
// with that remote. Another one that takes its place presses, holds and swipes
// from its first report.
void remote_input_new_remote() {
    run_input_task({
        [] { siri_buttons(1, 0x002); },
        [] { remote_disconnect(1, nullptr); },
        [] { remote_siri(1, BLE_REMOTE_SIRI_NEW, nullptr, 0, nullptr); },
        [] { siri_buttons(1, 0x002); },
        [] { siri_buttons(1, 0); },
        [] { siri_touch(1, 100, 0); },
        [] { remote_disconnect(1, nullptr); },
        [] { remote_siri(1, BLE_REMOTE_SIRI_NEW, nullptr, 0, nullptr); },
        [] { siri_touch(1, 9000, 0); },
        [] { siri_touch(1, 9100, 310); }, // One step right.
        [] { siri_touch(1, 30000, 310, 0); },
    });
    CHECK((hub_keys == std::vector<std::string>{"hold 65", "release 65", "hold 65", "release 65", "press 4"}));
    CHECK(!input_lost.load());
}

// Swipe steps continue when another remote's link is lost, and stop when the
// link of the remote that swiped is lost.
void remote_input_swipe_disconnect(uint8_t lost, std::size_t steps) {
    const auto wait = [] { amity_fake::advance_ms(300); };
    run_input_task({
        [] { siri_touch(0, 100, 0); },
        [] { siri_touch(0, 200, 930); }, // Three steps right.
        [lost] { remote_disconnect(lost, nullptr); },
        wait, wait, wait,
        [] { siri_touch(0, 9000, 930, 0); },
    });
    CHECK(hub_keys == std::vector<std::string>(steps, "press 4"));
}
void remote_input_swipe_other_lost() { remote_input_swipe_disconnect(1, 3); }
void remote_input_swipe_own_lost() { remote_input_swipe_disconnect(0, 1); }

// Volume commands and swipes given while an activity starts are discarded, as
// presses are. None of their steps is left over for the started activity,
// which is already current. Later ones reach it.
void remote_input_steps_during_setup() {
    install<&amity::HubService::snapshot>([](const amity::HubService &) {
        amity::Snapshot state;
        state.current_activity = 0;
        state.activity_generation = 1;
        return state;
    });
    const auto wait = [] { amity_fake::advance_ms(300); };
    const std::vector<std::function<void()>> pause(8, wait);
    std::vector<std::function<void()>> steps{
        [] {
            input_setup = true;
            CHECK(volume(10, nullptr) == ESP_OK && volume(-10, nullptr) == ESP_OK);
        },
        [] { siri_touch(0, 100, 0); },
        [] { siri_touch(0, 200, 930); }, // Three steps right.
        [] { siri_touch(0, 9000, 930, 0); },
        wait,
        [] { hub_keys.clear(); }, // The hub discards presses until the start is over.
        [] { input_setup = false; },
    };
    steps.insert(steps.end(), pause.begin(), pause.end());
    steps.push_back([] {
        CHECK(hub_keys.empty());
        CHECK(volume(2, nullptr) == ESP_OK);
    });
    steps.insert(steps.end(), pause.begin(), pause.end());
    run_input_task(steps);
    CHECK((hub_keys == std::vector<std::string>{"press 65", "press 65"}));
}

// Sends the home app volume requests at their times in milliseconds, none of
// which is refused, and returns every volume press with its time.
std::vector<std::pair<int64_t, int>> volume_presses(const std::vector<std::pair<int64_t, int>> &requests) {
    install<&amity::HubService::snapshot>([](const amity::HubService &) {
        amity::Snapshot state;
        state.current_activity = 0;
        state.activity_generation = 1;
        return state;
    });
    int64_t started = 0;
    std::size_t next = 0;
    const auto turn = [&] {
        if (!started) started = esp_timer_get_time();
        for (; next < requests.size() && esp_timer_get_time() - started >= requests[next].first * 1000; ++next)
            CHECK(volume(static_cast<int16_t>(requests[next].second), nullptr) == ESP_OK);
    };
    run_input_task(std::vector<std::function<void()>>(3000, turn));
    CHECK(next == requests.size() && hub_keys.size() == hub_press_times.size());
    std::vector<std::pair<int64_t, int>> presses;
    for (std::size_t i = 0; i < hub_keys.size(); ++i) {
        CHECK(hub_keys[i] == "press 65" || hub_keys[i] == "press 66");
        presses.emplace_back((hub_press_times[i] - started) / 1000, hub_keys[i] == "press 65" ? 1 : -1);
        if (i) CHECK(presses[i].first - presses[i - 1].first >= 250);
    }
    return presses;
}

// Volume Up pressed ten times a second in a home app, faster than presses go
// out. The volume rises at its usual pace and stops soon after the last one.
void remote_input_volume_burst() {
    std::vector<std::pair<int64_t, int>> requests;
    for (int i = 0; i < 30; ++i) requests.emplace_back(i * 100, 1);
    const auto presses = volume_presses(requests);
    CHECK(presses.size() >= 12 && presses.back().first <= requests.back().first + 550);
    for (const auto &press : presses) CHECK(press.second == 1);
}

// A few quick presses all count.
void remote_input_volume_taps() {
    CHECK(volume_presses({{0, 1}, {150, 1}, {300, 1}, {450, 1}}).size() == 4);
}

// Volume Down ends the presses that a burst of Volume Up left waiting.
void remote_input_volume_reversal() {
    std::vector<std::pair<int64_t, int>> requests;
    for (int i = 0; i < 8; ++i) requests.emplace_back(i * 100, 1);
    requests.emplace_back(800, -1);
    const auto presses = volume_presses(requests);
    for (std::size_t i = 0; i + 1 < presses.size(); ++i) CHECK(presses[i].second == 1 && presses[i].first <= 800);
    CHECK(presses.back().second == -1 && presses.back().first <= 1100);
}

// One request for many presses is no burst: each of them is sent, also when
// another such request follows. A press the other way ends them.
void remote_input_volume_large_step() {
    const auto presses = volume_presses({{0, 10}, {500, 10}, {8000, 50}, {10000, -1}});
    CHECK(presses.size() >= 28 && presses.size() <= 30);
    for (std::size_t i = 0; i < presses.size(); ++i) {
        CHECK(presses[i].second == (i + 1 < presses.size() ? 1 : -1));
        CHECK((presses[i].first < 8000) == (i < 20));
    }
    CHECK(presses.back().first <= 10300);
}

// Input from a link index outside the remotes is lost input: it is not
// queued, and the task cancels every remote's held keys.
void remote_input_unknown_remote() {
    run_input_task({
        [] { atomic_key(0, 0x80, true); },
        [] { atomic_key(1, 0x4f, true); },
        [] {
            atomic_key(BLE_REMOTE_MAX_REMOTES, 0x52, true);
            CHECK(input_lost.load() && !uxQueueMessagesWaiting(input_queue));
        },
        [] {
            CHECK(!input_lost.load());
            siri_buttons(BLE_REMOTE_MAX_REMOTES, 0x200);
            CHECK(input_lost.exchange(false) && !uxQueueMessagesWaiting(input_queue));
            remote_disconnect(BLE_REMOTE_MAX_REMOTES, nullptr);
            CHECK(input_lost.exchange(false) && !uxQueueMessagesWaiting(input_queue));
        },
    });
    CHECK((hub_keys == std::vector<std::string>{"hold 65", "hold 4", "release 4", "release 65"}));
    CHECK(amity_fake::logged("Input lost; pending input cancelled"));
}

// A rename moves the administration hostname: the station's network hostname,
// then the delegated alias with the station's addresses, its HTTPS service and
// HomeKit's name, and only then is the old alias removed. HomeKit's own side,
// in the HomeKit SDK fork, is outside main.cpp.

// HomeKit's mDNS hostname, and a name HomeKit cannot take.
struct HomeKitName {
    std::string name = "amity-test", refused;
} homekit;

// Boots an original on a station with an IPv4 and an IPv6 address.
void boot_on_station() {
    install_boot();
    install_interfaces();
    install_retirement();
    install<&amity_homekit::rename_hostname>([](const char *hostname) {
        if (homekit.refused == hostname) return ESP_FAIL;
        homekit.name = hostname;
        return ESP_OK;
    });
    original();
    network.up = true;
    network.address = 0x0a00000a;
    network.ipv6 = {{{0x20010db8, 0, 0, 2}, 0}};
    app_main();
    amity_seam::clear_calls();
}
// Boots an original that publishes amity-test.
void boot_published() {
    boot_on_station();
    CHECK(network.aliases == std::set<std::string>{"amity-test"} && network.services == network.aliases);
}

const std::vector<std::string> rename_steps{"esp_netif_set_hostname", "mdns_delegate_hostname_add",
                                            "mdns_delegate_hostname_set_address", "mdns_service_add_for_host",
                                            "amity_homekit::rename_hostname", "mdns_delegate_hostname_remove"};
std::vector<std::string> rename_calls() {
    return calls({"esp_netif_set_hostname", "mdns_delegate_hostname_add", "mdns_delegate_hostname_set_address",
                  "mdns_service_add_for_host", "amity_homekit::rename_hostname", "mdns_delegate_hostname_remove"});
}

// Every service names hostname, and its alias alone is published.
void check_published(const std::string &hostname) {
    CHECK(network.hostname == hostname && homekit.name == hostname);
    CHECK(network.aliases == std::set<std::string>{hostname} && network.services == network.aliases);
}

// The board administers hostname: an address change refreshes that alias, and
// retirement removes its service.
void check_administers(const std::string &hostname) {
    network.address = 0x0a00000b;
    ip_event_got_ip_t got{};
    got.ip_info.ip.addr = network.address;
    registered.ip_events(nullptr, IP_EVENT, IP_EVENT_STA_GOT_IP, &got);
    CHECK(network.published_for == hostname && network.published.size() == 2);
    CHECK(network.published[0].type == ESP_IPADDR_TYPE_V4 && network.published[0].u_addr.ip4.addr == 0x0a00000b);
    CHECK(registered.lifecycle.retire() == ESP_OK && network.services.empty());
}

void rename_published() {
    boot_published();
    CHECK(registered.hostname("amity-test", "den") == ESP_OK);
    CHECK(rename_calls() == rename_steps);
    check_published("den");
    CHECK(network.published_for == "den" && network.published.size() == 2);
    CHECK(network.published[1].type == ESP_IPADDR_TYPE_V6 && network.published[1].u_addr.ip6.addr[0] == 0x20010db8);
    check_administers("den");
}

// A failed rename saving the new name renames back the same way.
void rename_back() {
    boot_published();
    CHECK(registered.hostname("amity-test", "den") == ESP_OK);
    amity_seam::clear_calls();
    CHECK(registered.hostname("den", "amity-test") == ESP_OK);
    CHECK(rename_calls() == rename_steps);
    check_published("amity-test");
    check_administers("amity-test");
}

// A rename that fails returns its error and leaves everything as it was,
// including the hostname the board administers.
void check_unrenamed(esp_err_t returned, esp_err_t expected) {
    CHECK(returned == expected);
    check_published("amity-test");
    check_administers("amity-test");
}
void rename_alias_fails() {
    boot_published();
    network.errors[{"mdns_delegate_hostname_add", "den"}] = ESP_ERR_NO_MEM;
    check_unrenamed(registered.hostname("amity-test", "den"), ESP_ERR_NO_MEM);
}
void rename_address_fails() {
    boot_published();
    network.errors[{"mdns_delegate_hostname_set_address", "den"}] = ESP_ERR_INVALID_STATE;
    check_unrenamed(registered.hostname("amity-test", "den"), ESP_ERR_INVALID_STATE);
}
void rename_https_fails() {
    boot_published();
    network.errors[{"mdns_service_add_for_host", "den"}] = ESP_ERR_NO_MEM;
    check_unrenamed(registered.hostname("amity-test", "den"), ESP_ERR_NO_MEM);
}
void rename_homekit_fails() {
    boot_published();
    homekit.refused = "den";
    check_unrenamed(registered.hostname("amity-test", "den"), ESP_FAIL);
}
// HomeKit took the new name before the old alias could go, so it takes the
// old one back.
void rename_old_alias_fails() {
    boot_published();
    network.errors[{"mdns_delegate_hostname_remove", "amity-test"}] = ESP_ERR_NO_MEM;
    const auto returned = registered.hostname("amity-test", "den");
    CHECK((calls({"amity_homekit::rename_hostname"}) ==
           std::vector<std::string>{"amity_homekit::rename_hostname", "amity_homekit::rename_hostname"}));
    check_unrenamed(returned, ESP_ERR_NO_MEM);
}
// Nothing else is tried when the network hostname cannot change.
void rename_network_fails() {
    boot_published();
    network.errors[{"esp_netif_set_hostname", "den"}] = ESP_FAIL;
    const auto returned = registered.hostname("amity-test", "den");
    CHECK((rename_calls() == std::vector<std::string>{"esp_netif_set_hostname"}));
    check_unrenamed(returned, ESP_FAIL);
}
void rename_without_station() {
    boot_published();
    network.station_exists = false;
    const auto returned = registered.hostname("amity-test", "den");
    CHECK(rename_calls().empty());
    network.station_exists = true;
    check_unrenamed(returned, ESP_ERR_INVALID_STATE);
}
// A busy responder refuses the service for a while; the rename retries every
// 20 ms, at most 100 times, and then fails.
void rename_https_busy() {
    boot_published();
    network.busy = 3;
    amity_fake::on_delay([](TickType_t ticks) { CHECK(ticks == pdMS_TO_TICKS(20)); });
    CHECK(registered.hostname("amity-test", "den") == ESP_OK);
    CHECK(count("mdns_service_add_for_host") == 4 && amity_fake::delays() == 3);
    check_published("den");
}
void rename_https_exhausted() {
    boot_published();
    network.busy = 100;
    amity_fake::on_delay([](TickType_t ticks) { CHECK(ticks == pdMS_TO_TICKS(20)); });
    const auto returned = registered.hostname("amity-test", "den");
    CHECK(count("mdns_service_add_for_host") == 100 && amity_fake::delays() == 100 && network.busy == 0);
    check_unrenamed(returned, ESP_ERR_INVALID_ARG);
}
// A rename registers the service even when the boot could not, so retirement
// removes it.
void rename_after_failed_registration() {
    network.errors[{"mdns_service_add_for_host", "amity-test"}] = ESP_FAIL;
    boot_on_station();
    CHECK(network.aliases == std::set<std::string>{"amity-test"} && network.services.empty());
    CHECK(original_interfaces_enabled.load());
    CHECK(registered.hostname("amity-test", "den") == ESP_OK);
    CHECK(network.aliases == std::set<std::string>{"den"} && network.services == network.aliases);
    CHECK(registered.lifecycle.retire() == ESP_OK && network.services.empty());
}
// A member never published the administration hostname: a rename changes only
// its network hostname.
void rename_member() {
    install_boot();
    install_network();
    member();
    app_main();
    amity_seam::clear_calls();
    CHECK(registered.hostname("amity-test", "den") == ESP_OK);
    CHECK((amity_seam::calls() == std::vector<std::string>{"esp_netif_get_handle_from_ifkey", "esp_netif_set_hostname"}));
    CHECK(network.hostname == "den" && network.aliases.empty() && !network.responder);
}

// The remote battery task, once a second: it flushes the Matter state that a
// failed publication kept, polls memory, network diagnostics, the Wi-Fi signal
// and the peer update timeout, and passes the earliest paired remote's status
// to Matter.
const std::vector<std::string> battery_turn{"amity_matter_flush_state", "system_services::log_memory_if_due",
                                            "amity::network_diagnostics::poll",
                                            "amity::network_diagnostics::poll_wifi_signal",
                                            "system_services::updates::poll_peer_timeout", "ble_remote_get_status",
                                            "amity_matter_update_remote"};
// The status the remote battery task reads: by default one paired remote,
// disconnected, that last reported 87 percent while charging.
ble_remote_status_t battery_status() {
    ble_remote_status_t status{};
    status.count = 1;
    status.remotes[0].battery_percent = 87;
    status.remotes[0].charging = 1;
    return status;
}
ble_remote_status_t remotes_status = battery_status();
// Runs the remote battery task for two turns, each ending in its wait.
void run_battery_task() {
    install<&amity_matter_flush_state>([] { return ESP_OK; });
    install<&system_services::log_memory_if_due>([] {});
    install<&amity::network_diagnostics::poll>([] {});
    install<&amity::network_diagnostics::poll_wifi_signal>([] {});
    install<&system_services::updates::poll_peer_timeout>([] {});
    install<&ble_remote_get_status>([](ble_remote_status_t *status) { *status = remotes_status; });
    amity_seam::clear_calls();
    const unsigned before = amity_fake::delays();
    amity_fake::on_delay([before](TickType_t ticks) {
        CHECK(ticks == pdMS_TO_TICKS(1000));
        const unsigned turns = amity_fake::delays() - before;
        CHECK(amity_seam::calls().size() == turns * battery_turn.size());
        if (turns == 2) throw amity_fake::LeaveTask{};
    });
    amity_fake::run_task(task("remote_battery"));
    CHECK(tasks_named("remote_battery").front().state == amity_fake::Task::State::left);
    auto turns = battery_turn;
    turns.insert(turns.end(), battery_turn.begin(), battery_turn.end());
    CHECK(amity_seam::calls() == turns);
}
void battery_task() {
    install_boot();
    app_main();
    install<&amity_matter_update_remote>([](bool paired, int battery, int charging) {
        CHECK(paired && battery == 87 && charging == 1);
        return ESP_OK;
    });
    run_battery_task();
    CHECK(!amity_fake::logged("Remote battery Matter update failed"));
}
// With two paired remotes, Matter shows the earliest paired remote, also
// while only the other one is connected.
void battery_earliest_remote() {
    install_boot();
    app_main();
    remotes_status.count = 2;
    remotes_status.remotes[1].connected = true;
    remotes_status.remotes[1].battery_percent = 40;
    remotes_status.remotes[1].charging = 0;
    static unsigned updates = 0;
    install<&amity_matter_update_remote>([](bool paired, int battery, int charging) {
        if (updates++) {
            CHECK(paired && battery == 15 && charging == -1);
            return ESP_OK;
        }
        CHECK(paired && battery == 87 && charging == 1);
        // The earliest remote reconnects before the next turn.
        remotes_status.remotes[0].connected = true;
        remotes_status.remotes[0].battery_percent = 15;
        remotes_status.remotes[0].charging = -1;
        return ESP_OK;
    });
    run_battery_task();
    CHECK(updates == 2);
}
// Without a paired remote Matter reports none, whatever the unused entries hold.
void battery_unpaired() {
    install_boot();
    app_main();
    remotes_status.count = 0;
    remotes_status.remotes[0].connected = remotes_status.remotes[1].connected = true;
    install<&amity_matter_update_remote>([](bool paired, int battery, int charging) {
        CHECK(!paired && battery == -1 && charging == -1);
        return ESP_OK;
    });
    run_battery_task();
}
// A failed Matter update is logged, and the task goes on.
void battery_update_fails() {
    install_boot();
    app_main();
    install<&amity_matter_update_remote>([](bool, int, int) { return ESP_ERR_INVALID_STATE; });
    run_battery_task();
    std::size_t warnings = 0;
    for (const auto &line : amity_fake::log_lines()) {
        if (line.message == "Remote battery Matter update failed: ESP_ERR_INVALID_STATE") {
            CHECK(line.level == ESP_LOG_WARN && line.tag == "amity");
            ++warnings;
        }
    }
    CHECK(warnings == 2);
}

}  // namespace

int main(int argc, char **argv) {
    return amity_test::run(argc, argv, {
        {"boot-unclaimed", boot_unclaimed},
        {"boot-member", boot_member},
        {"boot-original", boot_original},
        {"boot-original-unnamed-responder", boot_original_unnamed_responder},
        {"boot-original-without-consortium", boot_original_without_consortium},
        {"boot-original-unreadable", boot_original_unreadable},
        {"boot-original-without-authority", boot_original_without_authority},
        {"boot-original-invalid-pins", boot_original_invalid_pins},
        {"boot-original-hdmi-start-fails", boot_original_hdmi_start_fails},
        {"boot-original-unreadable-configuration", boot_original_unreadable_configuration},
        {"rollback-group", rollback_group},
        {"rollback-member-group", rollback_member_group},
        {"rollback-membership", rollback_membership},
        {"rollback-configuration", rollback_configuration},
        {"rollback-identity", rollback_identity},
        {"retire-headless", retire_headless},
        {"retire-published", retire_published},
        {"retire-fence-fails", retire_fence_fails},
        {"retire-web-fails", retire_web_fails},
        {"retire-matter-fails", retire_matter_fails},
        {"retire-homekit-fails", retire_homekit_fails},
        {"retire-errors-ranked", retire_errors_ranked},
        {"retire-later-errors-ranked", retire_later_errors_ranked},
        {"retire-mdns-removal-fails", retire_mdns_removal_fails},
        {"retire-unregistered", retire_unregistered},
        {"retire-in-flight", retire_in_flight},
        {"setup-button-matter", setup_button_matter},
        {"setup-button-main", setup_button_main},
        {"setup-button-add", setup_button_add},
        {"await-claim", await_claim},
        {"await-member", await_member},
        {"await-claim-lost", await_claim_lost},
        {"await-prepared", await_prepared},
        {"await-recovery", await_recovery},
        {"matter-boot-unclaimed", matter_boot_unclaimed},
        {"matter-boot-configured", matter_boot_configured},
        {"matter-boot-original", matter_boot_original},
        {"matter-boot-unclaimed-remote", matter_boot_unclaimed_remote},
        {"matter-boot-original-remote-asleep", matter_boot_original_remote<false>},
        {"matter-boot-original-remote-connected", matter_boot_original_remote<true>},
        {"matter-boot-remotes-unknown", matter_boot_remotes_unknown<1>},
        {"matter-boot-no-remotes-unknown", matter_boot_remotes_unknown<0>},
        {"matter-boot-remotes-never-known", matter_boot_remotes_never_known},
        {"matter-boot-fabric", matter_boot_fabric},
        {"matter-boot-original-fabrics", matter_boot_original_fabrics},
        {"matter-boot-member", matter_boot_member},
        {"matter-boot-prepared", matter_boot_prepared},
        {"matter-boot-retired", matter_boot_retired},
        {"matter-boot-recovery", matter_boot_recovery},
        {"matter-boot-uninitialized", matter_boot_uninitialized},
        {"matter-boot-without-authority", matter_boot_without_authority},
        {"matter-boot-enrollment-open", matter_boot_enrollment_open},
        {"matter-boot-firmware-not-ready", matter_boot_firmware_not_ready},
        {"matter-boot-without-consortium", matter_boot_without_consortium},
        {"matter-boot-without-activation", matter_boot_without_activation},
        {"matter-boot-status-invalid", matter_boot_status_invalid},
        {"matter-boot-open-retry", matter_boot_open_retry},
        {"matter-boot-status-retry", matter_boot_status_retry},
        {"matter-boot-open-exhausted", matter_boot_open_exhausted},
        {"matter-boot-status-exhausted", matter_boot_status_exhausted},
        {"matter-boot-radio-busy", matter_boot_radio_busy},
        {"matter-boot-open-invalid", matter_boot_open_invalid},
        {"matter-boot-fabric-appears", matter_boot_fabric_appears},
        {"matter-boot-role-changes", matter_boot_role_changes},
        {"matter-boot-authority-lost", matter_boot_authority_lost},
        {"matter-button-reopens", matter_button_reopens},
        {"wifi-policy-unclaimed", wifi_policy_unclaimed},
        {"wifi-policy-member", wifi_policy_member},
        {"wifi-policy-already-off", wifi_policy_already_off},
        {"wifi-policy-max-modem", wifi_policy_max_modem},
        {"wifi-policy-matter-fails", wifi_policy_matter_fails},
        {"wifi-policy-read-fails", wifi_policy_read_fails},
        {"wifi-policy-set-fails", wifi_policy_set_fails},
        {"wifi-policy-verify-fails", wifi_policy_verify_fails},
        {"wifi-policy-stays-on", wifi_policy_stays_on},
        {"wifi-outage", wifi_outage},
        {"release-timing", release_timing},
        {"remote-input-two-remotes", remote_input_two_remotes},
        {"remote-input-disconnect", remote_input_disconnect},
        {"remote-input-new-remote", remote_input_new_remote},
        {"remote-input-swipe-other-lost", remote_input_swipe_other_lost},
        {"remote-input-swipe-own-lost", remote_input_swipe_own_lost},
        {"remote-input-unknown-remote", remote_input_unknown_remote},
        {"remote-input-steps-during-setup", remote_input_steps_during_setup},
        {"remote-input-volume-burst", remote_input_volume_burst},
        {"remote-input-volume-taps", remote_input_volume_taps},
        {"remote-input-volume-reversal", remote_input_volume_reversal},
        {"remote-input-volume-large-step", remote_input_volume_large_step},
        {"rename-published", rename_published},
        {"rename-back", rename_back},
        {"rename-alias-fails", rename_alias_fails},
        {"rename-address-fails", rename_address_fails},
        {"rename-https-fails", rename_https_fails},
        {"rename-homekit-fails", rename_homekit_fails},
        {"rename-old-alias-fails", rename_old_alias_fails},
        {"rename-network-fails", rename_network_fails},
        {"rename-without-station", rename_without_station},
        {"rename-https-busy", rename_https_busy},
        {"rename-https-exhausted", rename_https_exhausted},
        {"rename-after-failed-registration", rename_after_failed_registration},
        {"rename-member", rename_member},
        {"battery-task", battery_task},
        {"battery-earliest-remote", battery_earliest_remote},
        {"battery-unpaired", battery_unpaired},
        {"battery-update-fails", battery_update_fails},
    });
}
