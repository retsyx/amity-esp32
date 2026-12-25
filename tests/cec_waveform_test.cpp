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
    CHECK(wire.engine.begin(frame, 0));
    while (!wire.engine_fell) wire.run(1);
    return wire.engine_fell;
}

// The engine and a device start within one timer tick of each other, so that
// neither sees the other first. One of them goes on, the engine hears what it
// says, and its own message is unsent rather than broken.
static void start_together() {
    const auto own = frame({0x4f, 0x82, 0x10, 0x00});
    for (const double fast : {-0.01, -0.005, 0.0, 0.005, 0.01, 0.02}) for (const uint8_t source : {0, 5}) {
        for (uint32_t seed = 1; seed <= 60; ++seed) {
            const auto announcement = frame({static_cast<uint8_t>(source << 4 | 15), 0x84, 0x10, 0x00, 0x00});
            Wire wire(seed);
            wire.engine.set_address(4);
            wire.timing.clock = 1 - fast;
            CHECK(wire.engine.begin(own, 0));
            wire.send(announcement, engine_start(seed, own) + seed % 50);
            wire.run(200000);
            CHECK(wire.engine_results.size() == 1);
            if (wire.sent == Sent::LostCollision) { CHECK(wire.engine_results[0] == TxResult::Success); continue; }
            CHECK(wire.engine_results[0] == TxResult::ArbitrationLost);
            CHECK(wire.sent == Sent::Acknowledged && wire.disturbed == 0);
            CHECK(wire.engine_received.size() == 1 && same(wire.engine_received[0], announcement));
            CHECK(wire.engine.begin(own, static_cast<uint64_t>(wire.now), cec::FreeTime::Retry));
            wire.run(200000);
            CHECK(wire.engine_results.size() == 2 && wire.engine_results[1] == TxResult::Success);
            CHECK(wire.received.size() == 1 && same(wire.received[0], own));
        }
    }
}

int main(int argc, char **argv) {
    return amity_test::run(argc, argv, {{"start-together", start_together}});
}
