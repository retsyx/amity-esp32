/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#include "hid_keyboard.hpp"
#include "atomic_remote.hpp"
#include <cassert>
#include <cstdio>
#include <string>
#include <tuple>
#include <vector>

using Event = std::tuple<uint16_t, uint16_t, bool>;
static void key(uint16_t page, uint16_t usage, bool pressed, void *context) {
    static_cast<std::vector<Event> *>(context)->emplace_back(page, usage, pressed);
}
// Standard boot-compatible 6KRO layout in report protocol, with an LED output
// in the middle: output fields must not change input offsets.
static constexpr uint8_t boot[] = {
    0x05,0x01,0x09,0x06,0xa1,0x01,0x05,0x07,0x19,0xe0,0x29,0xe7,
    0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x08,0x81,0x02,
    0x95,0x01,0x75,0x08,0x81,0x01,
    0x05,0x08,0x19,0x01,0x29,0x05,0x95,0x05,0x75,0x01,0x91,0x02,
    0x95,0x01,0x75,0x03,0x91,0x01,
    0x05,0x07,0x19,0x00,0x29,0x81,0x15,0x00,0x26,0x81,0x00,
    0x75,0x08,0x95,0x06,0x81,0x00,0xc0
};
int main() {
    std::vector<Event> events;
    ble::HidKeyboard keyboard(key, &events);
    assert(keyboard.add_map(0, boot, sizeof(boot)));
    uint8_t report[8] = {0,0,0x3a,0x52,0,0,0,0};
    assert(keyboard.input(0,0,report,sizeof(report)));
    assert((events == std::vector<Event>{{7,0x3a,true},{7,0x52,true}}));
    assert(keyboard.input(0,0,report,sizeof(report)) && events.size() == 2);
    assert(!keyboard.input(0,0,report,2) && events.size() == 2);
    report[2] = 1; // Rollover preserves held keys.
    assert(!keyboard.input(0,0,report,sizeof(report)) && events.size() == 2);
    report[2] = 0;
    assert(keyboard.input(0,0,report,sizeof(report)));
    assert((events.back() == Event{7,0x3a,false}));
    keyboard.clear(); // Link loss reports no release for the held key.
    assert(events.size() == 3);
    assert(keyboard.add_map(0, boot, sizeof(boot)));
    assert(keyboard.input(0,0,report,sizeof(report)));
    assert((events.back() == Event{7,0x52,true})); // A key held after reconnecting is a new press.
    events.clear(); keyboard.clear();

    // ZMK-style NKRO bitmap with a distinct 16-bit consumer array report ID.
    const uint8_t nkro[] = {
        0x05,0x01,0x09,0x06,0xa1,0x01,0x85,0x01,0x05,0x07,
        0x19,0x00,0x29,0x87,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x88,0x81,0x02,0xc0,
        0x05,0x0c,0x09,0x01,0xa1,0x01,0x85,0x02,0x19,0x00,0x2a,0xff,0x03,
        0x15,0x00,0x26,0xff,0x03,0x75,0x10,0x95,0x01,0x81,0x00,0xc0
    };
    assert(keyboard.add_map(0,nkro,sizeof(nkro)));
    uint8_t bitmap[17]{};
    bitmap[0x66 / 8] = 1 << (0x66 % 8);
    bitmap[0x80 / 8] = 1 << (0x80 % 8);
    assert(keyboard.input(0,1,bitmap,sizeof(bitmap)));
    uint8_t volume[] = {0xe9,0};
    assert(keyboard.input(0,2,volume,sizeof(volume)));
    assert((events == std::vector<Event>{{7,0x66,true},{7,0x80,true},{0xc,0xe9,true}}));
    volume[0] = 0;
    assert(keyboard.input(0,2,volume,sizeof(volume)));
    assert(events.size() == 4 && (events.back() == Event{0xc,0xe9,false}));
    keyboard.clear(); assert(events.size() == 4);

    // Multiple maps referencing the same usage must release only after every
    // report has released it. Explicit usages also exercise non-byte alignment.
    const uint8_t compact[] = {
        0x05,0x0c,0x09,0x01,0xa1,0x01,0x75,0x03,0x95,0x01,0x81,0x01,
        0x09,0xe2,0x09,0xe9,0x75,0x01,0x95,0x02,0x81,0x02,0xc0
    };
    assert(keyboard.add_map(0,compact,sizeof(compact)));
    assert(keyboard.add_map(1,compact,sizeof(compact)));
    events.clear(); uint8_t two = 0x18, zero = 0;
    assert(keyboard.input(0,0,&two,1));
    assert(keyboard.input(1,0,&two,1));
    assert(events.size() == 2);
    assert(keyboard.input(0,0,&zero,1) && events.size() == 2);
    assert(keyboard.input(1,0,&zero,1) && events.size() == 4);

    // A short usage belongs to the page in force at its Input item, which can
    // follow it. A 4-byte usage names its own page.
    const uint8_t page_last[] = {
        0x05,0x07,0xa1,0x01,0x15,0x00,0x25,0x01,0x75,0x01,
        0x09,0xe9,0x0b,0x52,0x00,0x07,0x00,0x0a,0x23,0x02,0x05,0x0c,0x95,0x03,0x81,0x02, // Volume Up, keyboard Up, Home
        0x05,0x07,0x19,0xb5,0x29,0xb6,0x05,0x0c,0x95,0x02,0x81,0x02,                     // Next to Previous
        0x05,0x0c,0x19,0x28,0x29,0x2a,0x05,0x07,0x95,0x03,0x81,0x02,0xc0                 // Enter to Backspace
    };
    keyboard.clear(); events.clear();
    assert(keyboard.add_map(0,page_last,sizeof(page_last)));
    const uint8_t every = 0xff;
    assert(keyboard.input(0,0,&every,1));
    assert((events == std::vector<Event>{{0xc,0xe9,true},{7,0x52,true},{0xc,0x223,true},{0xc,0xb5,true},{0xc,0xb6,true},
                                         {7,0x28,true},{7,0x29,true},{7,0x2a,true}}));

    // One field can take its usages from a list and from ranges, in their
    // order. An array field selects among them all.
    const uint8_t mixed[] = {
        0x05,0x0c,0xa1,0x01,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x08,
        0x09,0xe2,0x19,0xe9,0x29,0xea,0x09,0xcd,0x29,0xb7,0x19,0xb5,0x09,0x30,0x81,0x02,
        0x15,0x01,0x25,0x04,0x75,0x08,0x95,0x01,0x09,0x40,0x19,0x44,0x29,0x45,0x09,0x46,0x81,0x00,0xc0
    };
    keyboard.clear();
    assert(keyboard.add_map(0,mixed,sizeof(mixed)));
    const uint16_t in_order[] = {0xe2,0xe9,0xea,0xcd,0xb5,0xb6,0xb7,0x30};
    for (size_t bit = 0; bit < 8; ++bit) {
        const uint8_t down[] = {static_cast<uint8_t>(1 << bit),0}, up[] = {0,0};
        events.clear();
        assert(keyboard.input(0,0,down,sizeof(down)) && keyboard.input(0,0,up,sizeof(up)));
        assert((events == std::vector<Event>{{0xc,in_order[bit],true},{0xc,in_order[bit],false}}));
    }
    const uint16_t selected[] = {0x40,0x44,0x45,0x46};
    for (uint8_t i = 0; i < 4; ++i) {
        const uint8_t down[] = {0,static_cast<uint8_t>(i + 1)};
        assert(keyboard.input(0,0,down,sizeof(down)) && (events.back() == Event{0xc,selected[i],true}));
    }

    // A keyboard with a pointer. Its mouse buttons, movement and system
    // controls are not keys; the keys beside them, in the same report, are.
    const uint8_t pointer[] = {
        0x05,0x01,0x09,0x06,0xa1,0x01,0x05,0x07,0x19,0x4f,0x29,0x52,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x04,0x81,0x02,
        0x05,0x0c,0x09,0xe9,0x95,0x01,0x81,0x02,0x05,0x09,0x19,0x01,0x29,0x03,0x95,0x03,0x81,0x02,
        0x05,0x01,0x09,0x30,0x09,0x31,0x09,0x38,0x15,0x81,0x25,0x7f,0x75,0x08,0x95,0x03,0x81,0x06,
        0x09,0x81,0x09,0x82,0x09,0x83,0x15,0x01,0x25,0x03,0x95,0x01,0x81,0x00,0xc0
    };
    keyboard.clear(); events.clear();
    assert(keyboard.add_map(0,pointer,sizeof(pointer)));
    for (uint8_t i = 0; i < 100; ++i) {
        const uint8_t moved[] = {static_cast<uint8_t>(i & 1 ? 0xe0 : 0x20),static_cast<uint8_t>(i & 1),
                                 static_cast<uint8_t>(i & 2),1,static_cast<uint8_t>(i & 3)};
        assert(keyboard.input(0,0,moved,sizeof(moved)));
    }
    assert(events.empty());
    const uint8_t pressed_moving[] = {0x38,5,5,0,1};
    assert(keyboard.input(0,0,pressed_moving,sizeof(pressed_moving)));
    assert((events == std::vector<Event>{{7,0x52,true},{0xc,0xe9,true}}));
    // No button of a supported remote or keyboard is on another page.
    for (const uint16_t page : {0x00,0x01,0x02,0x08,0x09,0x0b,0x0d,0xff00})
        for (uint32_t usage_id = 0; usage_id <= 0xffff; ++usage_id) assert(!ble::atomic_button(page,usage_id));

    // Truncated/oversized descriptors and stack underflow fail atomically.
    for (size_t len = 0; len < sizeof(boot); ++len) {
        ble::HidKeyboard malformed;
        assert(!malformed.add_map(0,boot,len));
    }
    const uint8_t pop[] = {0xb4};
    assert(!keyboard.add_map(3,pop,sizeof(pop)));
    const uint8_t large[] = {0x75,0x20,0x96,0xff,0xff,0x81,0};
    assert(!keyboard.add_map(3,large,sizeof(large)));

    using B = ble::RemoteButton;
    const uint16_t usage[] = {0x28,0x29,0x4a,0x4f,0x50,0x51,0x52,0x66,0x7f,0x80,0x81};
    const B keys[] = {B::Select,B::Back,B::Home,B::Right,B::Left,B::Down,B::Up,B::Power,B::Mute,B::VolumeUp,B::VolumeDown};
    for (size_t i=0;i<sizeof(usage)/sizeof(usage[0]);++i) assert(ble::atomic_button(7,usage[i]) == keys[i]);
    for (uint16_t i=0;i<4;++i)
        assert(ble::atomic_button(7,0x3a+i) == static_cast<B>(static_cast<uint16_t>(B::Activity0)+i));
    const uint16_t consumer[] = {0x30,0x41,0x42,0x43,0x44,0x45,0x46,0x224,0x223,0xe2,0xe9,0xea};
    const B consumer_keys[] = {B::Power,B::Select,B::Up,B::Down,B::Left,B::Right,B::Back,B::Back,B::Home,B::Mute,B::VolumeUp,B::VolumeDown};
    for (size_t i=0;i<sizeof(consumer)/sizeof(consumer[0]);++i) assert(ble::atomic_button(0x0c,consumer[i]) == consumer_keys[i]);
    for (uint16_t i=0;i<10;++i) {
        const auto digit=static_cast<B>(static_cast<uint16_t>(B::Digit0)+(i+1)%10);
        assert(ble::atomic_button(7,0x1e + i) == digit && ble::atomic_button(7,0x59 + i) == digit);
    }
    const uint16_t media[] = {0x9c,0x9d,0xb0,0xb1,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xcd};
    const B media_keys[] = {B::ChannelUp,B::ChannelDown,B::Play,B::Pause,B::Record,B::FastForward,
                            B::Rewind,B::Next,B::Previous,B::Stop,B::Eject,B::PlayPause};
    for (size_t i=0;i<sizeof(media)/sizeof(media[0]);++i) assert(ble::atomic_button(0x0c,media[i]) == media_keys[i]);
    assert(static_cast<uint16_t>(B::Digit0) == 0x20 && static_cast<uint16_t>(B::Digit9) == 0x29);
    const B cec_keys[] = {B::Dot,B::ChannelUp,B::ChannelDown,B::Play,B::Stop,B::Pause,
                          B::Record,B::Rewind,B::FastForward,B::Eject,B::Next,B::Previous};
    const uint16_t cec_codes[] = {0x2a,0x30,0x31,0x44,0x45,0x46,0x47,0x48,0x49,0x4a,0x4b,0x4c};
    for (size_t i=0;i<sizeof(cec_codes)/sizeof(cec_codes[0]);++i) assert(static_cast<uint16_t>(cec_keys[i]) == cec_codes[i]);
    assert(ble::atomic_button(7,0x58) == B::Select && ble::atomic_button(7,0x63) == B::Dot);
    const uint16_t keyboard_extra[] = {0x2a,0x4b,0x4e,0x75,0x76};
    const B keyboard_extra_keys[] = {B::Clear,B::PageUp,B::PageDown,B::Help,B::Menu};
    for (size_t i=0;i<sizeof(keyboard_extra)/sizeof(keyboard_extra[0]);++i)
        assert(ble::atomic_button(7,keyboard_extra[i]) == keyboard_extra_keys[i]);
    const uint16_t consumer_extra[] = {0x40,0x60,0x61,0x69,0x6a,0x6b,0x6c,0x83,0x8d,0x94,0x95};
    const B consumer_extra_keys[] = {B::Menu,B::Siri,B::Subtitles,B::Red,B::Green,B::Blue,B::Yellow,
                                     B::PreviousChannel,B::Guide,B::Back,B::Help};
    for (size_t i=0;i<sizeof(consumer_extra)/sizeof(consumer_extra[0]);++i)
        assert(ble::atomic_button(0x0c,consumer_extra[i]) == consumer_extra_keys[i]);
    const B menu_keys[] = {B::Menu,B::Clear,B::PreviousChannel,B::Siri,B::Help,B::PageUp,B::PageDown,
                           B::Subtitles,B::Guide,B::Blue,B::Red,B::Green,B::Yellow};
    const uint16_t menu_codes[] = {0x0b,0x2c,0x32,0x35,0x36,0x37,0x38,0x51,0x53,0x71,0x72,0x73,0x74};
    for (size_t i=0;i<sizeof(menu_codes)/sizeof(menu_codes[0]);++i) assert(static_cast<uint16_t>(menu_keys[i]) == menu_codes[i]);
    assert(std::string(ble::remote_button_name(B::PreviousChannel)) == "Previous Channel");
    assert(std::string(ble::remote_button_name(B::Digit7)) == "7" && std::string(ble::remote_button_name(B::Stop)) == "Stop");
    assert(!ble::atomic_button(7,0x04)); // Alphabetic keys unsupported.
    assert(!ble::atomic_button(7,0x3e)); // F5 is not an activity.
    assert(!ble::atomic_button(0x0c,0x28)); // Keyboard usages belong to their page.
    assert(std::string(ble::remote_button_name(B::VolumeDown)) == "Volume Down");
    puts("BLE descriptor and Atomic mapping tests passed");
}
