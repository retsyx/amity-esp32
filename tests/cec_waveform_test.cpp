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
    while (wire.engine_lows.empty()) wire.run(1);
    return wire.engine_lows[0].from;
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
            wire.attempts = 1;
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
            CHECK(wire.engine_lows.back().from < next_bit - 2000); // The next bit never began.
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

// Whether the engine first signals an error: a low of 1.4 to 1.6 bit periods.
// A start bit is as long, but a frame follows it.
static bool signals_error(const std::vector<Wire::Low> &lows) {
    return !lows.empty() && lows[0].to - lows[0].from >= 3360 && lows[0].to - lows[0].from <= 3840 &&
        (lows.size() == 1 || lows[1].from - lows[0].from > 5000);
}

// A pulse from noise splits a bit of an announcement. The engine shows the
// sender that it was disturbed, so the announcement is repeated and arrives.
static void disturbed_bit() {
    const auto sent = frame({0x0f, 0x84, 0x10, 0x00, 0x00}), own = frame({0x4f, 0x36});
    unsigned signals = 0;
    for (uint32_t seed = 1; seed <= 1500; ++seed) {
        Wire wire(seed);
        wire.engine.set_address(4);
        wire.delay = wire.random.between(0, 30);
        wire.send(sent, 20000);
        // At times another device has seen the same pulse and signals it too.
        const bool both = seed % 4 == 0, queued = seed % 3 == 0;
        wire.noise(24500 + wire.random.between(0, 5 * 24000 - 1), both ? wire.random.between(3400, 3840) : wire.random.between(20, 150));
        wire.run(30000);
        if (queued) CHECK(wire.engine_send(own));
        wire.run(400000);
        CHECK(wire.sent == Sent::Acknowledged && wire.disturbed <= 1);
        const auto &lows = wire.engine_lows;
        const bool signal = signals_error(lows);
        // It arrives twice if the pulse came when it was all but over.
        CHECK(wire.engine_received.size() == 1 || (wire.engine_received.size() == 2 && !signal));
        for (const auto &received : wire.engine_received) CHECK(same(received, sent));
        signals += signal;
        if (!queued) { CHECK(lows.size() == signal); continue; }
        // What the engine has to say waits until the repeated message is over.
        CHECK(wire.engine_results.size() == 1 && wire.engine_results[0] == TxResult::Success);
        CHECK(wire.received.size() == 1 && same(wire.received[0], own));
        CHECK(lows[signal].from >= wire.device_lows.back().from + 5 * 2400);
    }
    CHECK(signals > 300);
}
// A sender that does not repeat its message leaves the wire to the engine, but
// not before it has been free for as long as after any other message.
static void free_after_signal() {
    for (uint32_t seed = 1; seed <= 200; ++seed) {
        Wire wire(seed);
        wire.engine.set_address(4);
        wire.attempts = 1;
        wire.send(frame({0x0f, 0x36}), 20000);
        wire.noise(24500 + 2400 * wire.random.between(1, 3) + 1700, 100); // In a zero, near its end.
        wire.run(30000);
        CHECK(wire.engine_send(frame({0x4f, 0x36})));
        wire.run(150000);
        const auto &lows = wire.engine_lows;
        CHECK(wire.sent == Sent::Disturbed && lows.size() > 1 && signals_error(lows));
        CHECK(lows[1].from >= lows[0].to + 5 * 2400 && lows[1].from <= lows[0].to + 5 * 2400 + 250);
        CHECK(wire.engine_results.size() == 1 && wire.engine_results[0] == TxResult::Success);
        CHECK(wire.engine_received.empty());
    }
}
// A sender that goes on regardless: what follows the signal is no new message.
static void ignored_signal() {
    for (uint32_t seed = 1; seed <= 1000; ++seed) {
        Wire wire(seed);
        wire.engine.set_address(4);
        wire.notices = false;
        cec::Frame sent = frame({0x0f});
        while (sent.size < 12) sent.data[sent.size++] = static_cast<uint8_t>(wire.random.between(0, 255));
        wire.send(sent, 20000);
        wire.noise(24500 + wire.random.between(0, 7 * 24000), 60);
        wire.run(330000);
        const bool signal = signals_error(wire.engine_lows);
        CHECK(wire.engine_lows.size() == signal);
        CHECK(wire.engine_received.size() == !signal);
    }
}
// Nothing but a bit that was certainly too short makes the engine signal.
static void no_false_signal() {
    const auto quiet = [](const Wire &wire, size_t acknowledgements) {
        for (const auto &low : wire.engine_lows) CHECK(low.to - low.from < 1800);
        CHECK(wire.engine_lows.size() <= acknowledgements);
    };
    for (uint32_t seed = 1; seed <= 6000; ++seed) { // Good messages, also with late and missed ticks.
        Wire wire(seed);
        wire.engine.set_address(4);
        wire.timing = allowed();
        if (seed % 2) wire.timing.bit = {2050, 2080};
        wire.rise = wire.random.between(10, 200);
        wire.delay = wire.random.between(0, 50);
        if (seed % 3) { wire.late_one_in = wire.random.between(5, 100); wire.late_by = wire.random.between(50, seed % 3 == 1 ? 150 : 1000); }
        wire.attempts = 1;
        const bool command = seed % 5 == 0;
        wire.send(command ? frame({0x04, 0x44, 0x41}) : frame({0x0f, 0x36}), 20000);
        wire.run(100000);
        quiet(wire, command ? 3 : 0);
    }
    for (uint32_t seed = 1; seed <= 1000; ++seed) { // The engine's own message, disturbed.
        const auto own = frame({0x40, 0x44, 0x41});
        Wire wire(seed);
        wire.engine.set_address(4);
        CHECK(wire.engine_send(own));
        wire.noise(engine_start(seed, own) + wire.random.between(3700, 4500 + 3 * 24000), wire.random.between(20, 3000));
        while (wire.engine.busy()) wire.run(10);
        wire.run(20);
        const size_t before = wire.engine_lows.size();
        wire.run(50000);
        CHECK(wire.engine_results.size() == 1 && wire.engine_lows.size() == before);
        for (size_t i = 1; i < before; ++i) CHECK(wire.engine_lows[i].to - wire.engine_lows[i].from < 1800);
    }
    for (uint32_t seed = 1; seed <= 200; ++seed) { // A line that falls and stays low, and one that never goes high.
        Wire wire(seed);
        wire.engine.set_address(4);
        if (seed % 2) wire.send(frame({0x0f, 0x36}), 20000);
        for (int64_t at = seed % 2 ? 30000 + wire.random.between(0, 20000) : 0; at < 300000;) {
            const int64_t length = seed % 2 ? 300000 : wire.random.between(100, 9000);
            wire.noise(at, length);
            at += length + wire.random.between(1, 80);
        }
        wire.run(299000);
        CHECK(wire.engine_lows.empty() || (seed % 2 && wire.engine_lows.size() == 1 && signals_error(wire.engine_lows)));
    }
}
// Another device signals an error in the engine's message. That ends one
// attempt, and the next one can start after the usual time.
static void signalled_by_another() {
    const auto own = frame({0x40, 0x44, 0x41});
    for (int bit = 10; bit < 30; ++bit) for (uint32_t seed = 1; seed <= 10; ++seed) {
        Wire wire(seed);
        wire.engine.set_address(4);
        wire.signal_error_at(bit);
        CHECK(wire.engine_send(own));
        while (wire.engine.busy()) wire.run(10);
        wire.run(20);
        const auto pulls = wire.engine_lows.size();
        CHECK(pulls == static_cast<size_t>(bit) + 2);
        CHECK(wire.engine_send(own, cec::FreeTime::Retry));
        wire.run(200000);
        CHECK(wire.engine_results.size() == 2 && wire.engine_results[0] == TxResult::LineError && wire.engine_results[1] == TxResult::Success);
        CHECK(wire.engine_lows[pulls].from >= wire.engine_lows[pulls - 1].from + 3600 + 3 * 2400);
        CHECK(wire.received.size() == 1 && same(wire.received[0], own));
    }
}

int main(int argc, char **argv) {
    return amity_test::run(argc, argv, {{"start-together", start_together}, {"long-acknowledgement", long_acknowledgement},
        {"timing-limits", timing_limits}, {"disturbed-bit", disturbed_bit}, {"free-after-signal", free_after_signal},
        {"ignored-signal", ignored_signal},
        {"no-false-signal", no_false_signal}, {"signalled-by-another", signalled_by_another}});
}
