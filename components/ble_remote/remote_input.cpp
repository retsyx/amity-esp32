/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "remote_input.hpp"
#include <algorithm>

namespace ble {
namespace {
struct Bindings { uint8_t long_activity_offset; bool standby_selectors, power_chords; };
constexpr Bindings bindings(RemoteProfile profile, uint8_t atomic_offset = 4) {
    return profile == RemoteProfile::Siri ? Bindings{5, true, true} : Bindings{atomic_offset, false, false};
}
constexpr int selector(RemoteButton button) {
    switch (button) {
    case RemoteButton::Select: return 0;
    case RemoteButton::Up: return 1;
    case RemoteButton::Right: return 2;
    case RemoteButton::Down: return 3;
    case RemoteButton::Left: return 4;
    default: return -1;
    }
}
constexpr int shortcut(RemoteButton button) {
    const int value = static_cast<int>(button) - static_cast<int>(RemoteButton::Activity0);
    return value >= 0 && value <= 3 ? value : -1;
}
}

const char *remote_button_name(RemoteButton button) {
    switch (button) {
    case RemoteButton::Select: return "Select";
    case RemoteButton::Up: return "Up";
    case RemoteButton::Down: return "Down";
    case RemoteButton::Left: return "Left";
    case RemoteButton::Right: return "Right";
    case RemoteButton::Home: return "Home";
    case RemoteButton::Back: return "Back";
    case RemoteButton::Siri: return "Siri";
    case RemoteButton::Power: return "Power";
    case RemoteButton::VolumeUp: return "Volume Up";
    case RemoteButton::VolumeDown: return "Volume Down";
    case RemoteButton::Mute: return "Mute";
    case RemoteButton::Play: return "Play";
    case RemoteButton::Stop: return "Stop";
    case RemoteButton::Pause: return "Pause";
    case RemoteButton::PlayPause: return "Play/Pause";
    case RemoteButton::Record: return "Record";
    case RemoteButton::Rewind: return "Rewind";
    case RemoteButton::FastForward: return "Fast Forward";
    case RemoteButton::Eject: return "Eject";
    case RemoteButton::Next: return "Next";
    case RemoteButton::Previous: return "Previous";
    case RemoteButton::ChannelUp: return "Channel Up";
    case RemoteButton::ChannelDown: return "Channel Down";
    case RemoteButton::Dot: return ".";
    case RemoteButton::Menu: return "Menu";
    case RemoteButton::Clear: return "Clear";
    case RemoteButton::PreviousChannel: return "Previous Channel";
    case RemoteButton::Help: return "Help";
    case RemoteButton::PageUp: return "Page Up";
    case RemoteButton::PageDown: return "Page Down";
    case RemoteButton::Subtitles: return "Subtitles";
    case RemoteButton::Guide: return "Guide";
    case RemoteButton::Red: return "Red";
    case RemoteButton::Green: return "Green";
    case RemoteButton::Yellow: return "Yellow";
    case RemoteButton::Blue: return "Blue";
    case RemoteButton::Digit0: return "0";
    case RemoteButton::Digit1: return "1";
    case RemoteButton::Digit2: return "2";
    case RemoteButton::Digit3: return "3";
    case RemoteButton::Digit4: return "4";
    case RemoteButton::Digit5: return "5";
    case RemoteButton::Digit6: return "6";
    case RemoteButton::Digit7: return "7";
    case RemoteButton::Digit8: return "8";
    case RemoteButton::Digit9: return "9";
    default: return "Unknown";
    }
}

bool RemoteInputController::emit(RemoteCommandType type, int value, uint8_t count, uint8_t remote) {
    return callback_ && callback_(RemoteCommand{type, value, count, report_stamp_, remote}, context_);
}

bool RemoteInputController::pressed(uint8_t remote) const {
    return std::any_of(held_.begin(), held_.end(), [remote](const Held &key) { return key.down && key.remote == remote; });
}

void RemoteInputController::suppress_held() {
    for (auto &key : held_) if (key.down) key.suppressed = true;
    // A cancelled chord cannot turn into a second chord before all buttons of
    // its remote release, even after wait_for_release's fallback has expired.
    for (auto &macro : macros_) {
        if (macro.selector >= 0) macro.executed = true;
        macro.selector = macro.power = -1;
    }
    reconcile();
}

bool RemoteInputController::synchronize(uint32_t generation, int target) {
    const bool changed = initialized_ && (generation != generation_ || target != target_);
    generation_ = generation;
    target_ = target;
    initialized_ = true;
    if (changed) {
        transition_pending_ = false;
        suppress_held();
    }
    return changed;
}

void RemoteInputController::tick(uint64_t now) {
    if (now > now_) now_ = now;
    if (wait_for_release_ && !activity_setup_ && now_ >= wait_until_) wait_for_release_ = false;
}

void RemoteInputController::set_wait_for_release(uint64_t now) {
    tick(now);
    wait_for_release_ = true;
    wait_until_ = now_ + wait_for_release_us;
}

bool RemoteInputController::activity_setup(bool in_progress,uint64_t now) {
    tick(now);
    if(activity_setup_==in_progress)return false;
    activity_setup_=in_progress;
    set_wait_for_release(now);
    if(in_progress)suppress_held();
    else{
        setup_finished_=now_;
        if(std::none_of(held_.begin(),held_.end(),[](const auto& key){return key.down;}))wait_for_release_=false;
    }
    return true;
}

bool RemoteInputController::activity_selected(uint32_t selection, uint64_t now) {
    tick(now);
    if (!selection_initialized_) {
        selection_initialized_ = true;
        selection_ = selection;
        local_selection_pending_ = false;
        return false;
    }
    if (selection == selection_) return false;
    const bool own_selection = local_selection_pending_ && selection == selection_ + uint32_t{1};
    selection_ = selection;
    local_selection_pending_ = false;
    if (own_selection) {
        // The originating release report already armed the gate and may have
        // cleared it by releasing the last button. Do not arm it a second time.
        return false;
    }
    set_wait_for_release(now);
    suppress_held();
    return true;
}

bool RemoteInputController::accepts(InputStamp stamp) const {
    return initialized_ && !transition_pending_ && !wait_for_release_ &&
        (!setup_finished_||stamp.timestamp>setup_finished_)&&stamp.generation == generation_ && stamp.target == target_;
}

void RemoteInputController::reconcile() {
    std::array<int8_t, 256> sources;
    sources.fill(-1);
    if (active() && !transition_pending_) for (size_t i = 0; i < held_.size(); ++i) {
        const auto &key = held_[i];
        if (!key.down || key.suppressed || key.wait_blocked || key.button == RemoteButton::Power ||
            shortcut(key.button) >= 0 || static_cast<int>(i) == macros_[key.remote].selector) continue;
        const auto button = static_cast<size_t>(key.button);
        if (button < sources.size() && sources[button] < 0) sources[button] = static_cast<int8_t>(i);
    }
    // Each logical key owns its hold. Releasing one button cannot cancel or
    // restart another, including when the buttons route to different devices.
    // A key held on several remotes stays pressed until its last holder releases.
    for (size_t button = 0; button < current_keys_.size(); ++button) {
        if (!current_keys_[button] || sources[button] >= 0) continue;
        emit(RemoteCommandType::Release, static_cast<int>(button));
        current_keys_[button] = false;
    }
    for (size_t i = 0; i < held_.size(); ++i) {
        const auto button = static_cast<size_t>(held_[i].button);
        if (button >= sources.size() || sources[button] != static_cast<int8_t>(i) || current_keys_[button]) continue;
        const auto saved_stamp = report_stamp_;
        report_stamp_ = held_[i].stamp;
        current_keys_[button] = emit(RemoteCommandType::Press, static_cast<int>(button));
        report_stamp_ = saved_stamp;
    }
}

void RemoteInputController::action(RemoteCommandType type, int value) {
    const bool changes_target = type == RemoteCommandType::PowerShort ||
        (type == RemoteCommandType::Activity && value != target_);
    if (emit(type, value)) {
        report_action_ = true;
        suppress_held();
        // A successful same-target activity selection needs this gate too.
        // Power-long only repairs the current activity in the Python reference.
        if (type == RemoteCommandType::Activity || type == RemoteCommandType::PowerShort) {
            set_wait_for_release(now_);
            local_selection_pending_ = true;
        }
        if (changes_target) transition_pending_ = true;
    }
}

void RemoteInputController::release(size_t index) {
    // Reports arrive in order, so a release belongs to the hold before it. A
    // hold from an earlier activity was suppressed when the change was seen.
    auto &key = held_[index];
    auto &macro = macros_[key.remote];
    const auto started = key.stamp.timestamp;
    const auto button = key.button;
    const auto profile = bindings(key.profile, atomic_long_activity_offset_);
    const bool suppressed = key.suppressed || transition_pending_ || activity_setup_;
    key.down = false;
    if (suppressed) return;
    if (macro.executed) return;
    // Waiting suppresses forwarded presses and macro recognition, but releases
    // still drive Power and standby activity selection, as in Python.
    if (key.wait_blocked && active() && button != RemoteButton::Power) return;
    const bool long_press = report_stamp_.timestamp >= started && report_stamp_.timestamp - started >= long_press_us;
    if (macro.selector >= 0) {
        if (static_cast<int>(index) != macro.selector && static_cast<int>(index) != macro.power) return;
        const auto &function = held_[static_cast<size_t>(macro.selector)];
        const auto macro_start = static_cast<int>(index) == macro.selector ? started : function.stamp.timestamp;
        const bool long_macro = report_stamp_.timestamp >= macro_start && report_stamp_.timestamp - macro_start >= long_press_us;
        // The two macro buttons are consumed regardless of activity admission.
        // Other held keys survive a rejected selection. Keep the executed
        // latch until every physical button of the remote is up, as in
        // Python's in_macro.
        held_[static_cast<size_t>(macro.selector)].suppressed = true;
        held_[static_cast<size_t>(macro.power)].suppressed = true;
        macro.selector = macro.power = -1;
        macro.executed = true;
        action(RemoteCommandType::Activity, selector(function.button) + (long_macro ? profile.long_activity_offset : 0));
    } else if (shortcut(button) >= 0) {
        action(RemoteCommandType::Activity, shortcut(button) + (long_press ? profile.long_activity_offset : 0));
    } else if (!active() && profile.standby_selectors && selector(button) >= 0) {
        action(RemoteCommandType::Activity, selector(button) + (long_press ? profile.long_activity_offset : 0));
    } else if (button == RemoteButton::Power) {
        if (!active() && profile.standby_selectors && !long_press) action(RemoteCommandType::Activity, 0);
        else action(long_press ? RemoteCommandType::PowerLong : RemoteCommandType::PowerShort);
    }
}

void RemoteInputController::buttons(uint8_t remote, RemoteProfile profile, const ButtonEvent *events, size_t count,
                                    InputStamp stamp) {
    if ((!events && count) || remote >= max_remotes) return;
    if (!initialized_) synchronize(stamp.generation, stamp.target);
    tick(stamp.timestamp);
    report_stamp_ = stamp;
    report_action_ = false;
    const bool stale = stamp.generation != generation_ || stamp.target != target_;
    const bool setup_blocked=activity_setup_||(setup_finished_&&stamp.timestamp<=setup_finished_);
    for (size_t i = 0; i < count; ++i) {
        const auto &event = events[i];
        // Physical adapters already retain edge state. A transition down is
        // discarded before any pressed registration; an unmatched up is NOP.
        if(event.down&&setup_blocked)continue;
        Held *key = nullptr, *empty = nullptr;
        for (auto &entry : held_) {
            if (entry.down && entry.remote == remote && entry.profile == profile && entry.physical == event.physical)
                key = &entry;
            if (!entry.down && !empty) empty = &entry;
        }
        if (!event.down) {
            if (key) {
                release(static_cast<size_t>(key - held_.data()));
                if (!key->down) {
                    // A chord and its latch end with the last button of its
                    // remote; the release gate ends with the last of any remote.
                    if (!pressed(remote)) macros_[remote] = {};
                    const bool down = std::any_of(held_.begin(), held_.end(), [](const Held &held) { return held.down; });
                    if (!down && !activity_setup_) wait_for_release_ = false;
                }
            }
        } else if (!key) {
            if (!empty) { cancel(); return; }
            *empty = Held{true, stale || transition_pending_ || report_action_, wait_for_release_, profile, remote,
                          event.physical, event.button, stamp};
        }
    }
    // Power and its selector must both be held on the reporting remote.
    auto &macro = macros_[remote];
    if (macro.selector < 0 && !macro.executed && active() && bindings(profile).power_chords && !transition_pending_) {
        for (size_t i = 0; i < held_.size(); ++i) {
            const auto &power = held_[i];
            if (!power.down || power.suppressed || power.wait_blocked || power.remote != remote || power.profile != profile ||
                power.button != RemoteButton::Power) continue;
            for (int choice = 0; choice < 5 && macro.selector < 0; ++choice)
                for (size_t j = 0; j < held_.size(); ++j) {
                    const auto &key = held_[j];
                    if (key.down && !key.suppressed && !key.wait_blocked && key.remote == remote && key.profile == profile &&
                        selector(key.button) == choice) {
                        macro.selector = static_cast<int>(j);
                        macro.power = static_cast<int>(i);
                        break;
                    }
                }
            break;
        }
    }
    reconcile();
}

void RemoteInputController::swipe(uint8_t remote, RemoteButton direction, uint8_t count, InputStamp stamp) {
    tick(stamp.timestamp);
    if (remote >= max_remotes || !count || direction < RemoteButton::Up || direction > RemoteButton::Right || !active() ||
        !accepts(stamp) || pressed(remote)) return;
    report_stamp_ = stamp;
    emit(RemoteCommandType::Swipe, static_cast<int>(direction), count, remote);
}

void RemoteInputController::cancel() {
    // Adapters retain physical state (HID deltas / Siri full-state mask). A
    // missing queued release must not leave an owner-task hold stuck forever.
    for (auto &key : held_) key = {};
    macros_.fill(Macro{});
    reconcile();
}

void RemoteInputController::cancel(uint8_t remote) {
    if (remote >= max_remotes) return;
    for (auto &key : held_) if (key.remote == remote) key = {};
    macros_[remote] = {};
    reconcile();
}
} // namespace ble
