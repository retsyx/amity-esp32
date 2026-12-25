/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#include "controller.hpp"
#include "apple_fabrics.h"
#include "esp_log.h"
#include "radio_control.hpp"
#include <algorithm>

namespace amity_matter {

amity_matter_callbacks_t callbacks{};
amity_matter_state_t state{};
PlaybackState requested_playback=PlaybackState::not_playing;
amity_matter_input_t listed_inputs[AMITY_MATTER_MAX_INPUTS]{};
std::atomic<bool> started{false}, stack_started{false}, controller_enabled{true};
std::mutex lifecycle_mutex;

namespace {
constexpr const char *tag = "amity_matter";
// One window is opened at a time: at startup, from the admin page or with the
// setup button.
std::mutex opening_mutex;

std::mutex state_publication_mutex;
amity_matter_state_t latest_state{};
bool state_dirty=false,state_publication_pending=false;
std::atomic<bool> controller_revoked{false};
std::atomic<bool> controller_enrollment_complete{false}, enrollment_check_pending{false};

void publish_state(intptr_t)
{
    // ScheduleWork runs on the CHIP task with its stack lock already held.
    // Copy the latest observation only now, after any unrelated CHIP work.
    amity_matter_state_t next;
    {
        std::lock_guard<std::mutex> guard(state_publication_mutex);
        state_publication_pending=false;
        if (!controller_enabled.load() || !started.load()) { state_dirty=false;return; }
        if (!state_dirty) return;
        next=latest_state;state_dirty=false;
    }
    const auto old=state;
    state=next;
    if (old.power != state.power)
        report(Attribute::power);
    if (old.current_input != state.current_input)
        report(Attribute::current_input);
    // The playback command was for the activity that has now ended.
    if ((old.power != state.power || old.current_input != state.current_input) &&
        requested_playback != PlaybackState::not_playing) {
        requested_playback = PlaybackState::not_playing;
        report(Attribute::playback_state);
    }
    if (old.config_revision != state.config_revision || old.presentation_revision != state.presentation_revision)
        report(Attribute::input_list);
    if (old.mute_known != state.mute_known || old.muted != state.muted)
        report(Attribute::mute);
    if (old.volume_known != state.volume_known || old.volume != state.volume)
        report(Attribute::volume);
}

void finish_controller_enrollment(intptr_t)
{
    enrollment_check_pending.store(false);
    if (!controller_enabled.load() || !started.load()) return;
    if (!chip_port::fail_safe_disarmed() ||
        !chip_port::has_fabric() ||
        !chip_port::station_provisioned() ||
        !chip_port::station_connected()) return;
    // NetworkCommissioningCluster handles the same completion event, but its
    // commit error is ignored by the SDK. Check it explicitly before role CAS.
    if (!chip_port::commit_wifi()) {
        ESP_LOGE(tag, "Controller enrollment Wi-Fi commit failed; user interfaces remain closed");
        return;
    }
    controller_enrollment_complete.store(true);
}
}

void report(Attribute attribute)
{
    if (controller_enabled.load() && started.load()) chip_port::report(attribute);
}

esp_err_t dispatch_key(uint8_t key)
{
    return controller_enabled.load() && callbacks.key ? callbacks.key(key, callbacks.context) : ESP_ERR_INVALID_STATE;
}

esp_err_t step_volume(bool up, uint8_t step_size)
{
    // Levels 0-254 stand for volumes 0-100, and one press for one unit of
    // volume. The smallest step is still a press.
    const int presses = std::max(1, (step_size * 100 + 127) / 254);
    return controller_enabled.load() && callbacks.volume_step
               ? callbacks.volume_step(static_cast<int16_t>(up ? presses : -presses), callbacks.context)
               : ESP_ERR_INVALID_STATE;
}

size_t current_inputs()
{
    const size_t count = callbacks.inputs ? callbacks.inputs(listed_inputs, AMITY_MATTER_MAX_INPUTS, callbacks.context) : 0;
    return count <= AMITY_MATTER_MAX_INPUTS ? count : 0;
}

void commissioning_session_started()
{
    if (!controller_enabled.load() || !started.load()) return;
    // The Wi-Fi driver holds one network and refuses one with another name. Let
    // the first home replace a network that is out of reach, as after a move. A
    // working connection stays, and so does the network of a paired home. Only
    // an armed fail-safe brings the old network back if this home app gives up.
    if (chip_port::fail_safe_disarmed() || chip_port::has_fabric() || chip_port::station_connected() ||
        chip_port::station_has_address()) return;
    if (!chip_port::release_stored_network())
        ESP_LOGW(tag, "Stored Wi-Fi network could not be released; Matter setup accepts no other network");
}

}

using namespace amity_matter;

extern "C" bool amity_matter_controller_enrollment_complete(void)
{
    if (!controller_enabled.load() || !started.load()) return false;
    if (controller_enrollment_complete.load()) return true;
    // Polling also recovers a retained legacy fabric after Wi-Fi reconnects.
    // Keep at most one verification callback queued on the CHIP task.
    bool expected = false;
    if (enrollment_check_pending.compare_exchange_strong(expected, true) &&
        !chip_port::schedule(finish_controller_enrollment))
        enrollment_check_pending.store(false);
    return false;
}

extern "C" esp_err_t amity_matter_update_state(const amity_matter_state_t *next)
{
    if (!next || (next->volume_known && next->volume > 254)) return ESP_ERR_INVALID_ARG;
    {
        std::lock_guard<std::mutex> guard(state_publication_mutex);
        if (!controller_enabled.load()) return ESP_OK;
        latest_state=*next;
        if (!started.load()) { state=*next;return ESP_OK; }
        state_dirty=true;
    }
    return amity_matter_flush_state();
}

extern "C" esp_err_t amity_matter_flush_state(void)
{
    {
        std::lock_guard<std::mutex> guard(state_publication_mutex);
        if (!started.load() || !controller_enabled.load() || !state_dirty || state_publication_pending)
            return ESP_OK;
        state_publication_pending=true;
    }
    // The pinned platform implementation waits at most one RTOS tick for
    // queue admission; it never acquires the CHIP stack lock here.
    if (chip_port::schedule(publish_state)) return ESP_OK;
    std::lock_guard<std::mutex> guard(state_publication_mutex);
    state_publication_pending=false; // Keep the dirty final observation for the background retry.
    return ESP_FAIL;
}

extern "C" esp_err_t amity_matter_open_commissioning(uint16_t seconds)
{
    if (!started.load() || !controller_enabled.load()) return ESP_ERR_INVALID_STATE;
    if (seconds < 180 || seconds > 900) return ESP_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> opening(opening_mutex);
    if (chip_port::commissioning_open()) return ESP_OK;
    // CHIP asks for the radio only after about a second spent deriving the
    // window's verifier, and cannot wait for it then: it holds its stack lock.
    const esp_err_t reserved = amity::radio::reserve_matter();
    if (reserved != ESP_OK) {
        if (reserved == ESP_ERR_TIMEOUT) ESP_LOGW(tag, "Matter setup could not open: Bluetooth stayed busy");
        return reserved;
    }
    const esp_err_t opened = chip_port::open_commissioning(seconds);
    amity::radio::release_matter();
    return opened;
}

extern "C" esp_err_t amity_matter_set_controller_enabled(bool enabled) {
    if (!enabled) { controller_revoked.store(true); controller_enabled.store(false); } // revoke before waiting
    std::lock_guard<std::mutex> lifecycle(lifecycle_mutex);
    if (enabled) {
        if (controller_revoked.load()) return ESP_ERR_INVALID_STATE;
        controller_enabled.store(true); return ESP_OK;
    }
    if (!stack_started.load() || !started.load()) return ESP_OK;
    chip_port::with_stack_lock([] {
        chip_port::stop_dns_sd();
        chip_port::unregister_attribute_access();
        amity_matter::stop_apple_fabric_cleanup();
        chip_port::shutdown_server();
        started.store(false);
        ESP_LOGI(tag, "Matter user services stopped; fabrics and shared network/BLE host retained");
    });
    return ESP_OK;
}

// The checked-in link wrapper also fences ESP-Matter's private IP-event callback.
// The pinned SDK would otherwise restart home discovery after Server shutdown.
extern "C" void __real__ZN4chip3app11DnssdServer11StartServerEv(void*);
extern "C" void __wrap__ZN4chip3app11DnssdServer11StartServerEv(void* self) {
    if (controller_enabled.load()) __real__ZN4chip3app11DnssdServer11StartServerEv(self);
}
