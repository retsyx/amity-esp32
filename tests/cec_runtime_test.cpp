/* Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later */
#include "cec/board_profile.hpp"
#include "cec/scheduler.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>

static cec::Frame frame(std::initializer_list<uint8_t> bytes) {
    cec::Frame f;
    for (auto b : bytes) f.data[f.size++] = b;
    return f;
}
static bool same(const cec::Frame &a, const cec::Frame &b) {
    return a.size == b.size && !std::memcmp(a.data, b.data, a.size);
}
struct Domain {
    cec::Engine engines[3];
    cec::EngineBank bank;
    uint64_t now = 0, low = 0, ever_low = 0;
    Domain() { for (unsigned i = 0; i < 3; ++i) assert(bank.attach(engines[i], i) >= 0); }
    void run(uint64_t duration) {
        const auto end = now + duration;
        for (; now < end; now += 50) {
            low = bank.tick(now, low ? 0 : 7);
            ever_low |= low;
        }
    }
};
static void observation_tests() {
    { // A monitor observes another device's directed frame without any ACK.
        Domain d;
        d.engines[0].set_address(4); d.engines[1].set_address(0);
        assert(d.engines[2].install_receive_policy({true, 15}));
        const auto f = frame({0x40, 0x8f});
        assert(d.engines[0].begin(f, d.now)); d.run(100000);
        assert(d.engines[0].take_result() == cec::TxResult::Success);
        assert(!(d.ever_low & 4));
        cec::ReceiveObservation o;
        assert(d.engines[2].take_observation(o) && same(o.frame, f));
        assert(!o.addressed_to_local_identity && o.local_rx_sequence == 1 && o.local_monotonic_us > 0);
        assert(!d.engines[0].take_observation(o));
    }
    { // Delivery does not turn a vacant address into an occupied address.
        Domain d; d.engines[0].set_address(4);
        assert(d.engines[2].install_receive_policy({true, 15}));
        const auto f = frame({0x48});
        assert(d.engines[0].begin(f, 0)); d.run(100000);
        assert(d.engines[0].take_result() == cec::TxResult::Nack);
        assert(!(d.ever_low & 4));
        cec::ReceiveObservation o;
        assert(d.engines[2].take_observation(o) && same(o.frame, f));
        assert(!o.addressed_to_local_identity);
        assert(!d.engines[1].take_observation(o));
        assert(!d.engines[2].install_receive_policy({true, 16}));
    }
    { // Replacement after the header ACK cannot change a frame's identity.
        Domain d; d.engines[0].set_address(4); d.engines[1].set_address(0);
        const auto f = frame({0x40, 0x44, 0x6d});
        assert(d.engines[0].begin(f, 0)); d.run(46500);
        assert(d.engines[1].install_receive_policy({true, 5}));
        d.run(120000);
        assert(d.engines[0].take_result() == cec::TxResult::Success);
        cec::ReceiveObservation o;
        assert(d.engines[1].take_observation(o) && same(o.frame, f) && o.addressed_to_local_identity);
        assert(d.engines[0].begin(frame({0x40}), d.now)); d.run(100000);
        assert(d.engines[0].take_result() == cec::TxResult::Nack);
        assert(d.engines[1].take_observation(o) && !o.addressed_to_local_identity && o.local_rx_sequence == 2);
        assert(d.engines[0].begin(frame({0x45}), d.now)); d.run(100000);
        assert(d.engines[0].take_result() == cec::TxResult::Success);
        assert(d.engines[1].take_observation(o) && o.addressed_to_local_identity && o.local_rx_sequence == 3);
    }
    { // Same-domain arbitration still works when every local engine shares a timer.
        Domain d; d.engines[0].set_address(4); d.engines[1].set_address(8); d.engines[2].set_address(0);
        const auto f = frame({0x40, 0x8f});
        assert(d.engines[0].begin(f, 0)); assert(d.engines[1].begin(frame({0x80, 0x46}), 0));
        d.run(150000);
        assert(d.engines[0].take_result() == cec::TxResult::Success);
        assert(d.engines[1].take_result() == cec::TxResult::ArbitrationLost);
        cec::Frame rx; assert(d.engines[2].take_received(rx) && same(rx, f));
    }
}
// HDMI-CEC, CEC Table 4: from the start of a frame's last bit, its sender waits
// at least 7 bit periods for another one, a new sender 5, and one whose last
// attempt was not successful 3.
struct Timed : Domain {
    std::vector<uint64_t> began; // Every bit on the wire.
    void watch(uint64_t duration) {
        for (const auto end = now + duration; now < end;) {
            const bool was_low = low;
            run(50);
            if (low && !was_low) began.push_back(now - 50);
        }
    }
    void finish(unsigned engine) { while (engines[engine].busy()) watch(50); }
    // Whether the frames after the first waited this many bit periods.
    bool waited(std::initializer_list<unsigned> periods) {
        std::vector<uint64_t> waits;
        for (size_t i = 1; i + 1 < began.size(); ++i) if (began[i + 1] - began[i] == 4500) waits.push_back(began[i] - began[i - 1]);
        began.clear();
        if (waits.size() != periods.size()) return false;
        size_t i = 0;
        for (const auto count : periods) { if (waits[i] < count * 2400 || waits[i] > count * 2400 + 100) return false; ++i; }
        return true;
    }
};
static void free_time_tests() {
    using cec::FreeTime; using cec::TxResult;
    const auto each = [](Timed &d) { for (unsigned i = 0; i < 3; ++i) d.engines[i].set_address(i == 0 ? 4 : i == 1 ? 5 : 8); };
    // The last bit is short in a broadcast, and long where a device acknowledges.
    for (const uint8_t to : {15, 5}) {
        Timed d; each(d);
        const auto from = [&](uint8_t address) { return frame({static_cast<uint8_t>(address << 4 | to), 0x36}); };
        assert(d.engines[0].begin(from(4), d.now)); d.watch(20000);
        assert(d.engines[2].begin(from(8), d.now)); d.finish(0);
        // It sent the last frame but one, so it is a new sender again.
        d.watch(20000); assert(d.engines[0].begin(from(4), d.now)); d.finish(0);
        assert(d.engines[0].take_result() == TxResult::Success && d.engines[0].begin(from(4), d.now)); d.finish(0);
        assert(d.engines[0].take_result() == TxResult::Success && d.engines[2].take_result() == TxResult::Success);
        assert(d.waited({5, 5, 7}));
    }
    { // Nobody answers.
        Timed d; each(d);
        for (const auto free_time : {FreeTime::NewFrame, FreeTime::Retry, FreeTime::Retry}) {
            assert(d.engines[0].begin(frame({0x40, 0x8f}), d.now, free_time)); d.finish(0);
            assert(d.engines[0].take_result() == TxResult::Nack);
        }
        assert(d.waited({3, 3}));
    }
    { // One that lost a collision goes before a new frame of any other.
        Timed d; each(d);
        assert(d.engines[0].begin(frame({0x4f, 0x36}), d.now) && d.engines[2].begin(frame({0x8f, 0x36}), d.now));
        d.finish(2); assert(d.engines[2].take_result() == TxResult::ArbitrationLost);
        assert(d.engines[2].begin(frame({0x8f, 0x36}), d.now, FreeTime::Retry) && d.engines[1].begin(frame({0x5f, 0x36}), d.now));
        d.finish(0); assert(d.engines[0].begin(frame({0x4f, 0x36}), d.now)); d.finish(2);
        assert(d.engines[2].take_result() == TxResult::Success && d.engines[0].busy() && d.engines[1].busy());
        assert(d.waited({3}));
    }
    { // A wire held low for long, as without power, was not free meanwhile.
        cec::Engine e; assert(e.begin(frame({0x4f, 0x36}), 0));
        uint64_t started = 0;
        for (uint64_t now = 0; now < 100000 && !started; now += 50) if (e.tick(now, now >= 50000)) started = now;
        assert(started >= 62000 && started <= 62100);
    }
}
static void parallel_line_tests() {
    cec::Engine local[8], peer[8], overflow;
    cec::EngineBank bank;
    for (unsigned i = 0; i < 8; ++i) {
        assert(bank.attach(local[i], static_cast<uint8_t>(i + 32)) == static_cast<int>(i));
        local[i].set_address(4); peer[i].set_address(0);
    }
    assert(bank.attach(overflow, 1) == -1);
    assert(bank.attach(local[0], 1) == -1);
    auto f = frame({0x40, 0x47, 0x55, 0xaa, 0xff, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10});
    for (auto &e : local) assert(e.begin(f, 0));
    uint64_t low = 0; bool peer_low[8]{};
    for (uint64_t now = 0; now < 500000; now += 50) {
        uint64_t levels = 0; bool high[8];
        for (unsigned i = 0; i < 8; ++i) {
            high[i] = !(peer_low[i] || (low & (uint64_t{1} << (i + 32))));
            if (high[i]) levels |= uint64_t{1} << (i + 32);
        }
        low = bank.tick(now, levels);
        for (unsigned i = 0; i < 8; ++i) peer_low[i] = peer[i].tick(now, high[i]);
    }
    for (unsigned i = 0; i < 8; ++i) {
        assert(local[i].take_result() == cec::TxResult::Success);
        cec::Frame rx; assert(peer[i].take_received(rx) && same(rx, f));
    }
    // A stuck line expires locally while the seven other lines complete.
    for (auto &e : local) assert(e.begin(frame({0x4f, 0x36}), 500000));
    low = 0;
    for (uint64_t now = 500000; now < 1600000; now += 50) {
        const uint64_t levels = ~(low | (uint64_t{1} << 32));
        low = bank.tick(now, levels);
    }
    assert(local[0].take_result() == cec::TxResult::Timeout);
    for (unsigned i = 1; i < 8; ++i) assert(local[i].take_result() == cec::TxResult::Success);
    bank.detach(local[0]);
    assert(bank.attach(overflow, 32) == 0);
}
static bool valid_gpio(int gpio) { return gpio >= 0 && gpio <= 48 && gpio != 46; }
static void profile_tests() {
    using E = cec::ProfileError;
    const cec::BoardProfile board{cec::BoardProfileId::Development4Tentacle, 1, 4,
        {{0, cec::Side::Front, 1}, {0, cec::Side::Back, 2}, {1, cec::Side::Front, -1}, {1, cec::Side::Back, -1},
         {2, cec::Side::Front, -1}, {2, cec::Side::Back, -1}, {3, cec::Side::Front, -1}, {3, cec::Side::Back, -1}}, 4, -1};
    auto p = board;
    assert(cec::validate_board_profile(p, valid_gpio, nullptr, 0, valid_gpio) == E::None);
    assert(cec::validate_board_profile(p, valid_gpio) == E::InvalidGpio); // The button needs a usable input.
    p.reset_button = -1; assert(cec::validate_board_profile(p, valid_gpio) == E::None);
    p = board; p.ports[1].gpio = 1; assert(cec::validate_board_profile(p, valid_gpio) == E::DuplicateGpio);
    p = board; p.ports[1].side = cec::Side::Front;
    assert(cec::validate_board_profile(p, valid_gpio) == E::InvalidConnector);
    p = board; p.ports[1].gpio = 46;
    assert(cec::validate_board_profile(p, valid_gpio) == E::InvalidGpio);
    p = board; p.ports[1].gpio = 4;
    assert(cec::validate_board_profile(p, valid_gpio) == E::PeripheralConflict);
    p = board; const int reserved[] = {2};
    assert(cec::validate_board_profile(p, valid_gpio, reserved, 1) == E::PeripheralConflict);
    const int button_reserved[] = {4};
    assert(cec::validate_board_profile(p, valid_gpio, button_reserved, 1) == E::PeripheralConflict);
    p.revision = 2; assert(cec::validate_board_profile(p, valid_gpio) == E::Unsupported);
    p = board; p.id = static_cast<cec::BoardProfileId>(1);
    assert(cec::validate_board_profile(p, valid_gpio, nullptr, 0, valid_gpio) == E::Unsupported);
    p = board; p.tentacle_count = 1;
    assert(cec::validate_board_profile(p, valid_gpio, nullptr, 0, valid_gpio) == E::Unsupported);
    p.tentacle_count = 0;
    assert(cec::validate_board_profile(p, valid_gpio) == E::InvalidCount);
    cec::BoardProfile development{cec::BoardProfileId::Development4Tentacle,1,4,{},-1,-1};
    auto oversized=development;oversized.tentacle_count=5;
    assert(cec::validate_board_profile(oversized,valid_gpio)==E::InvalidCount);
    for(unsigned id=0;id<4;++id){development.ports[2*id]={static_cast<uint8_t>(id),cec::Side::Front,-1};development.ports[2*id+1]={static_cast<uint8_t>(id),cec::Side::Back,-1};}
    assert(cec::validate_board_profile(development,valid_gpio)==E::None); // No adapters configured is valid, with no guessed GPIOs.
    assert(!cec::connector_enabled(development,0)&&!cec::connector_enabled(development,3));
    development.ports[6].gpio=7;assert(cec::validate_board_profile(development,valid_gpio)==E::InvalidConnector);
    development.ports[7].gpio=8;assert(cec::validate_board_profile(development,valid_gpio)==E::None);
    assert(!cec::connector_enabled(development,0)&&cec::connector_enabled(development,3)); // Sparse connector4 retains index3.

}
int main() {
    observation_tests(); free_time_tests(); parallel_line_tests(); profile_tests();
    std::puts("CEC monitor ownership, frame-atomic policy, eight-engine simulation and board validation passed");
}
