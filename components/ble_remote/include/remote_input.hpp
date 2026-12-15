/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

namespace ble {
enum class RemoteProfile { Atomic, Siri };
// Logical buttons, independent of HID usages or wire bit order.
enum class RemoteButton : uint16_t {
    Select = 0x00, Up = 0x01, Down = 0x02, Left = 0x03, Right = 0x04,
    Home = 0x09, Menu = 0x0b, Back = 0x0d,
    Digit0 = 0x20, Digit1, Digit2, Digit3, Digit4, Digit5, Digit6, Digit7, Digit8, Digit9,
    Dot = 0x2a, Clear = 0x2c, ChannelUp = 0x30, ChannelDown = 0x31, PreviousChannel = 0x32,
    Siri = 0x35, Help = 0x36, PageUp = 0x37, PageDown = 0x38, Power = 0x40,
    VolumeUp = 0x41, VolumeDown = 0x42, Mute = 0x43, Play = 0x44, Stop = 0x45, Pause = 0x46,
    Record = 0x47, Rewind = 0x48, FastForward = 0x49, Eject = 0x4a, Next = 0x4b, Previous = 0x4c,
    Subtitles = 0x51, Guide = 0x53, PlayPause = 0x61, Blue = 0x71, Red = 0x72, Green = 0x73, Yellow = 0x74,
    Activity0 = 0x100, Activity1, Activity2, Activity3,
};
// Log name of a non-activity button.
const char *remote_button_name(RemoteButton button);
struct InputStamp {
    uint64_t timestamp = 0;
    uint32_t generation = 0;
    int target = -1;
};
struct ButtonEvent {
    uint32_t physical;
    RemoteButton button;
    bool down;
};
enum class RemoteCommandType { Press, Release, Activity, PowerShort, PowerLong, Swipe };
struct RemoteCommand {
    RemoteCommandType type;
    // Press and Release identify the logical CEC key. Aliased physical usages,
    // including equal buttons on different remotes, share one press until
    // their last usage releases.
    int value = 0;
    uint8_t count = 0;
    InputStamp stamp{};
    // Swipe: the remote whose touch produced it.
    uint8_t remote = 0;
};

// Every remote's adapters feed this single button policy on one owner task. A
// physical report is a batch from one remote: ordered releases, presses, then
// held-key reconciliation. Physical identities are per remote, so equal
// buttons on two remotes are aliases of one logical key, never one button.
class RemoteInputController {
public:
    // Remotes are 0..max_remotes-1; reports from any other remote are ignored.
    static constexpr uint8_t max_remotes = 2;
    using Callback = bool (*)(RemoteCommand command, void *context);
    explicit RemoteInputController(Callback callback, void *context = nullptr, uint8_t atomic_long_activity_offset = 4)
        : callback_(callback), context_(context), atomic_long_activity_offset_(atomic_long_activity_offset) {}
    // Includes reserved-target changes before publication, and active -> active.
    bool synchronize(uint32_t generation, int target);
    // Successful activity selections (including same-target selections) gate
    // fresh input until every button of every remote is up, with Python's
    // one-second fallback.
    bool activity_selected(uint32_t selection, uint64_t now);
    // Keep the existing release gate armed while the original recipe awaits
    // recipient lookup or CEC completion. This excludes settling quiet time.
    bool activity_setup(bool in_progress,uint64_t now);
    void set_wait_for_release(uint64_t now);
    void tick(uint64_t now);
    bool waiting_for_release() const { return wait_for_release_; }
    void buttons(uint8_t remote, RemoteProfile profile, const ButtonEvent *events, size_t count, InputStamp stamp);
    // Touch navigation waits while any button of the same remote is down.
    void swipe(uint8_t remote, RemoteButton direction, uint8_t count, InputStamp stamp);
    // Cancel actions after link/queue loss; adapters retain physical state so
    // an unchanged hold cannot replay, and a lost release cannot stick forever.
    // Queue loss cancels every remote. A remote's link loss cancels only its
    // own holds and chord; other remotes' holds continue.
    void cancel();
    void cancel(uint8_t remote);
    bool accepts(InputStamp stamp) const;
    bool active() const { return target_ >= 0; }
    static constexpr uint64_t long_press_us = 500000;
    static constexpr uint64_t wait_for_release_us = 1000000;
private:
    struct Held {
        bool down = false, suppressed = false, wait_blocked = false;
        RemoteProfile profile = RemoteProfile::Atomic;
        uint8_t remote = 0;
        uint32_t physical = 0;
        RemoteButton button = RemoteButton::Select;
        InputStamp stamp{};
    };
    // A Power+selector chord belongs to one remote, as does its executed latch.
    struct Macro {
        int selector = -1, power = -1;
        bool executed = false;
    };
    std::array<Held, 32> held_{};
    std::array<Macro, max_remotes> macros_{};
    std::array<bool, 256> current_keys_{};
    Callback callback_;
    void *context_;
    uint8_t atomic_long_activity_offset_;
    uint32_t generation_ = 0;
    int target_ = -1;
    bool initialized_ = false, transition_pending_ = false, report_action_ = false;
    bool wait_for_release_ = true, selection_initialized_ = false, local_selection_pending_ = false,activity_setup_=false;
    uint32_t selection_ = 0;
    uint64_t now_ = 0, wait_until_ = wait_for_release_us,setup_finished_ = 0;
    InputStamp report_stamp_{};
    bool emit(RemoteCommandType type, int value = 0, uint8_t count = 0, uint8_t remote = 0);
    bool pressed(uint8_t remote) const;
    void suppress_held();
    void reconcile();
    void release(size_t index);
    void action(RemoteCommandType type, int value = 0);
};
} // namespace ble
