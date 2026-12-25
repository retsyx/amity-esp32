// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
// The engine on a wire with a device that has its own clock and its own edges.
#include "cec_waveform.hpp"
#include "scenario_main.hpp"
using namespace waveform;
using cec::TxResult;
using Sent = Wire::Sent;

// When an engine that has something to say on a free wire pulls it low.
static int64_t engine_start(uint32_t seed, const cec::Frame &frame) {
    Wire wire(seed);
    CHECK(wire.engine_send(frame));
    while (!wire.engine_fell) wire.run(1);
    return wire.engine_fell;
}

// The engine and a device start within one timer tick of each other, so that
// neither sees the other first. One of them goes on, the engine hears what it
// says, and its own message is unsent rather than broken.
static void start_together() {
    const auto own = frame({0x4f, 0x82, 0x10, 0x00});
    for (const double fast : {-0.02, -0.01, -0.005, 0.0, 0.005, 0.01, 0.03}) for (const uint8_t source : {0, 5}) {
        for (uint32_t seed = 1; seed <= 60; ++seed) {
            const auto announcement = frame({static_cast<uint8_t>(source << 4 | 15), 0x84, 0x10, 0x00, 0x00});
            Wire wire(seed);
            wire.engine.set_address(4);
            wire.timing.clock = 1 - fast;
            CHECK(wire.engine_send(own));
            wire.send(announcement, engine_start(seed, own) + seed % 50);
            wire.run(200000);
            CHECK(wire.engine_results.size() == 1);
            if (wire.sent == Sent::LostCollision) { CHECK(wire.engine_results[0] == TxResult::Success); continue; }
            // Where both send a zero, one that a slow device ends late cannot be
            // told from a line that is held low.
            CHECK(wire.engine_results[0] == TxResult::ArbitrationLost ||
                  (fast < -0.01 && wire.engine_results[0] == TxResult::LineError));
            CHECK(wire.sent == Sent::Acknowledged && wire.disturbed == 0);
            CHECK(wire.engine_received.size() == 1 && same(wire.engine_received[0], announcement));
            CHECK(wire.engine_send(own, cec::FreeTime::Retry));
            wire.run(200000);
            CHECK(wire.engine_results.size() == 2 && wire.engine_results[1] == TxResult::Success);
            CHECK(wire.received.size() == 1 && same(wire.received[0], own));
        }
    }
}

// Devices take from 1.3 to 2.0 ms for an acknowledgement, and the line rises
// slowly. A line that stays low is still found before the next bit.
static void long_acknowledgement() {
    const auto poll = frame({0x40}), command = frame({0x40, 0x44, 0x41});
    for (const auto &sent : {poll, command}) {
        for (const int low : {1300, 1500, 1700, 1750, 1800, 1900, 2000}) for (const int rise : {20, 80, 200}) {
            for (uint32_t seed = 1; seed <= 20; ++seed) {
                Wire wire(seed);
                wire.engine.set_address(4);
                wire.rise = rise;
                wire.acknowledge_low = low;
                CHECK(wire.engine_send(sent));
                wire.run(120000);
                CHECK(wire.engine_results.size() == 1 && wire.engine_results[0] == TxResult::Success);
                CHECK(wire.received.size() == 1 && same(wire.received[0], sent));
            }
        }
        for (int byte = 0; byte < sent.size; ++byte) for (uint32_t seed = 1; seed <= 20; ++seed) {
            const int64_t next_bit = engine_start(seed, sent) + 4500 + 2400 * 10 * (byte + 1);
            Wire wire(seed);
            wire.engine.set_address(4);
            CHECK(wire.engine_send(sent));
            wire.noise(next_bit - 2000, 100000);
            while (wire.engine.busy()) wire.run(10);
            CHECK(wire.now > next_bit - 100 && wire.now < next_bit + 100);
            wire.run(50000);
            CHECK(wire.engine_results.size() == 1 && wire.engine_results[0] == TxResult::LineError);
            CHECK(wire.engine.diagnostic().reason == cec::LineErrorReason::LowLine && !wire.engine.diagnostic().line_high);
            CHECK(wire.engine_fell < next_bit - 2000); // The next bit never began.
            CHECK(wire.engine_send(sent, cec::FreeTime::Retry));
            wire.run(250000);
            CHECK(wire.engine_results.size() == 2 && wire.engine_results[1] == TxResult::Success);
        }
    }
}

// Whether the engine receives what the device sends with this timing, on lines
// that rise fast or slowly and with ticks that come up to a tick late.
static unsigned heard(const Timing &timing, unsigned count) {
    unsigned heard = 0;
    for (uint32_t seed = 1; seed <= count; ++seed) {
        Wire wire(seed);
        wire.engine.set_address(4);
        wire.timing = timing;
        wire.rise = wire.random.between(10, 100);
        wire.delay = wire.random.between(0, 50);
        wire.attempts = 1;
        const auto sent = seed % 2 ? frame({0x0f, 0x82, 0x5a, 0x00}) : frame({0x04, 0x44, 0x41});
        wire.send(sent, 20000 + wire.random.between(0, 49));
        wire.run(170000);
        CHECK(wire.engine_received.size() <= 1);
        const bool received = wire.engine_received.size() == 1 && same(wire.engine_received[0], sent);
        CHECK(received || wire.engine_received.empty());
        CHECK(!received || wire.sent == Sent::Acknowledged); // A command has the engine's acknowledgement.
        heard += received;
    }
    return heard;
}
// Every device that keeps to the standard is understood, also at its limits.
static void timing_limits() {
    const auto with = [](Range Timing::*part, int value) { Timing timing; timing.*part = {value, value}; return timing; };
    CHECK(heard(allowed(), 1000) == 1000);
    for (const int value : {2050, 2070, 2100, 2700, 2730, 2750}) CHECK(heard(with(&Timing::bit, value), 60) == 60);
    for (const int value : {4300, 4350, 4650, 4700}) CHECK(heard(with(&Timing::start, value), 60) == 60);
    for (const int value : {3500, 3550, 3850, 3900}) CHECK(heard(with(&Timing::start_low, value), 60) == 60);
    for (const int value : {1300, 1700}) CHECK(heard(with(&Timing::zero, value), 60) == 60);
    for (const int value : {400, 800}) CHECK(heard(with(&Timing::one, value), 60) == 60);
    // What is clearly no such bit is still refused.
    for (const int value : {1850, 2950}) CHECK(heard(with(&Timing::bit, value), 60) == 0);
    for (const int value : {4050, 4950}) CHECK(heard(with(&Timing::start, value), 60) == 0);
    for (const int value : {1700, 3250, 4250}) CHECK(heard(with(&Timing::start_low, value), 60) == 0);
    // A short pulse makes no other frame of one, wherever it comes.
    for (uint32_t seed = 1; seed <= 1000; ++seed) {
        Wire wire(seed);
        wire.engine.set_address(4);
        wire.rise = wire.random.between(10, 100);
        wire.attempts = 1;
        const auto sent = frame({0x0f, 0x82, 0x5a, 0x00});
        wire.send(sent, 20000);
        wire.noise(20000 + wire.random.between(0, 4500 + 4 * 24000), wire.random.between(20, 400));
        wire.run(170000);
        for (const auto &received : wire.engine_received) CHECK(same(received, sent));
    }
}

int main(int argc, char **argv) {
    return amity_test::run(argc, argv, {{"start-together", start_together}, {"long-acknowledgement", long_acknowledgement},
        {"timing-limits", timing_limits}});
}
