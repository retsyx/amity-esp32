/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#include "atomic_remote.hpp"

namespace ble {
namespace {
struct AtomicKey {
    uint16_t page, usage;
    RemoteButton button;
};
// CouchClickerAtomic boards/shields/cca/cca.keymap, commit
// 11b37040123b897e8d591d63446d87d770a79233. No d-pad activity aliases.
// Consumer usages support equivalent standard-keyboard firmware builds.
// Generic keyboards add digits, navigation, colour and media transport keys.
constexpr AtomicKey keys[] = {
    {0x07, 0x1e, RemoteButton::Digit1},    // 1-9, 0
    {0x07, 0x1f, RemoteButton::Digit2},
    {0x07, 0x20, RemoteButton::Digit3},
    {0x07, 0x21, RemoteButton::Digit4},
    {0x07, 0x22, RemoteButton::Digit5},
    {0x07, 0x23, RemoteButton::Digit6},
    {0x07, 0x24, RemoteButton::Digit7},
    {0x07, 0x25, RemoteButton::Digit8},
    {0x07, 0x26, RemoteButton::Digit9},
    {0x07, 0x27, RemoteButton::Digit0},
    {0x07, 0x59, RemoteButton::Digit1},    // Keypad 1-9, 0
    {0x07, 0x5a, RemoteButton::Digit2},
    {0x07, 0x5b, RemoteButton::Digit3},
    {0x07, 0x5c, RemoteButton::Digit4},
    {0x07, 0x5d, RemoteButton::Digit5},
    {0x07, 0x5e, RemoteButton::Digit6},
    {0x07, 0x5f, RemoteButton::Digit7},
    {0x07, 0x60, RemoteButton::Digit8},
    {0x07, 0x61, RemoteButton::Digit9},
    {0x07, 0x62, RemoteButton::Digit0},
    {0x07, 0x58, RemoteButton::Select},    // Keypad Enter
    {0x07, 0x63, RemoteButton::Dot},       // Keypad .
    {0x07, 0x28, RemoteButton::Select},    // Enter
    {0x07, 0x29, RemoteButton::Back},      // Escape
    {0x07, 0x2a, RemoteButton::Clear},     // Backspace
    {0x07, 0x3a, RemoteButton::Activity0}, // F1-F4
    {0x07, 0x3b, RemoteButton::Activity1},
    {0x07, 0x3c, RemoteButton::Activity2},
    {0x07, 0x3d, RemoteButton::Activity3},
    {0x07, 0x4a, RemoteButton::Home},
    {0x07, 0x4b, RemoteButton::PageUp},
    {0x07, 0x4e, RemoteButton::PageDown},
    {0x07, 0x4f, RemoteButton::Right},
    {0x07, 0x50, RemoteButton::Left},
    {0x07, 0x51, RemoteButton::Down},
    {0x07, 0x52, RemoteButton::Up},
    {0x07, 0x66, RemoteButton::Power},     // Keyboard Power
    {0x07, 0x75, RemoteButton::Help},
    {0x07, 0x76, RemoteButton::Menu},
    {0x07, 0x7f, RemoteButton::Mute},
    {0x07, 0x80, RemoteButton::VolumeUp},
    {0x07, 0x81, RemoteButton::VolumeDown},
    {0x0c, 0x30, RemoteButton::Power},
    {0x0c, 0x40, RemoteButton::Menu},
    {0x0c, 0x41, RemoteButton::Select},
    {0x0c, 0x42, RemoteButton::Up},
    {0x0c, 0x43, RemoteButton::Down},
    {0x0c, 0x44, RemoteButton::Left},
    {0x0c, 0x45, RemoteButton::Right},
    {0x0c, 0x46, RemoteButton::Back},
    {0x0c, 0x224, RemoteButton::Back},
    {0x0c, 0x223, RemoteButton::Home},
    {0x0c, 0x60, RemoteButton::Siri},      // Info: Display Information
    {0x0c, 0x61, RemoteButton::Subtitles},
    {0x0c, 0x69, RemoteButton::Red},
    {0x0c, 0x6a, RemoteButton::Green},
    {0x0c, 0x6b, RemoteButton::Blue},
    {0x0c, 0x6c, RemoteButton::Yellow},
    {0x0c, 0x83, RemoteButton::PreviousChannel},
    {0x0c, 0x8d, RemoteButton::Guide},
    {0x0c, 0x94, RemoteButton::Back},      // Exit
    {0x0c, 0x95, RemoteButton::Help},
    {0x0c, 0x9c, RemoteButton::ChannelUp},
    {0x0c, 0x9d, RemoteButton::ChannelDown},
    {0x0c, 0xb0, RemoteButton::Play},
    {0x0c, 0xb1, RemoteButton::Pause},
    {0x0c, 0xb2, RemoteButton::Record},
    {0x0c, 0xb3, RemoteButton::FastForward},
    {0x0c, 0xb4, RemoteButton::Rewind},
    {0x0c, 0xb5, RemoteButton::Next},
    {0x0c, 0xb6, RemoteButton::Previous},
    {0x0c, 0xb7, RemoteButton::Stop},
    {0x0c, 0xb8, RemoteButton::Eject},
    {0x0c, 0xcd, RemoteButton::PlayPause},
    {0x0c, 0xe2, RemoteButton::Mute},
    {0x0c, 0xe9, RemoteButton::VolumeUp},
    {0x0c, 0xea, RemoteButton::VolumeDown},
};
} // namespace

std::optional<RemoteButton> atomic_button(uint16_t page, uint16_t usage) {
    for (const auto &key : keys)
        if (key.page == page && key.usage == usage) return key.button;
    return std::nullopt;
}

void AtomicInputAdapter::input(uint16_t page, uint16_t usage, bool pressed, InputStamp stamp) {
    const auto button = atomic_button(page, usage);
    if (!button) return;
    const ButtonEvent event{(static_cast<uint32_t>(page) << 16) | usage, *button, pressed};
    controller_.buttons(remote_, RemoteProfile::Atomic, &event, 1, stamp);
}
} // namespace ble
