// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// One HDMI-CEC wire on which the real engine meets a device that shares
// neither code nor a clock with it. Time runs in microseconds from one event
// to the next: the engine sees the wire only at its timer ticks, which come
// late by a varying delay, and the line needs time to rise after its release.
#include "cec/engine.hpp"
#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <vector>

namespace waveform {
constexpr int64_t never = INT64_MAX;

inline cec::Frame frame(std::initializer_list<uint8_t> bytes) {
    cec::Frame out;
    for (const auto byte : bytes) out.data[out.size++] = byte;
    return out;
}
inline bool same(const cec::Frame &a, const cec::Frame &b) {
    return a.size == b.size && std::equal(a.data, a.data + a.size, b.data);
}

struct Random {
    uint32_t state;
    explicit Random(uint32_t seed) : state(seed * 2654435761u + 1) {}
    int between(int low, int high) {
        state ^= state << 13; state ^= state >> 17; state ^= state << 5;
        return low + static_cast<int>(state % static_cast<uint32_t>(high - low + 1));
    }
};

// Drawn anew for each bit.
struct Range { int low, high; };
struct Timing {
    Range start_low{3700, 3700}, start{4500, 4500}, one{600, 600}, zero{1500, 1500}, bit{2400, 2400};
    double clock = 1; // Below 1 the device is fast.
};

// Everything that a compliant device may do.
inline Timing allowed() { return {{3500, 3900}, {4300, 4700}, {400, 800}, {1300, 1700}, {2050, 2750}, 1}; }

class Wire {
public:
    enum class Sent { No, Acknowledged, NotAcknowledged, LostCollision, Disturbed };

    explicit Wire(uint32_t seed) : random(seed), tick_phase_(random.between(0, 49)) {}

    cec::Engine engine;
    Random random;
    int rise = 30;             // From a release until the line reads high.
    int delay = 5;             // A tick comes up to this much late,
    int late_one_in = 0;       // and one in this many by up to late_by.
    int late_by = 0;
    Timing timing;             // Of what the device sends,
    uint8_t address = 0;       // acknowledges as this address,
    int acknowledge_low = 1500; // for this long,
    int attempts = 5;          // and sends this often what fails,
    bool notices = true;       // unless it does not notice what others do.

    // What happened.
    std::vector<cec::Frame> engine_received, received;
    std::vector<cec::TxResult> engine_results;
    Sent sent = Sent::No;
    unsigned disturbed = 0;    // Attempts that another device pulled low.
    struct Low { int64_t from, to; };
    std::vector<Low> engine_lows, device_lows;
    int64_t released = -1000000; // When the last one let go of the line.

    bool engine_send(const cec::Frame &out, cec::FreeTime free_time = cec::FreeTime::NewFrame) {
        // The next tick may have taken its time already.
        return engine.begin(out, static_cast<uint64_t>(std::max<int64_t>(now - clock_age, 0)), free_time);
    }
    void send(const cec::Frame &out, int64_t at) { out_ = out; tries_ = 0; sent = Sent::No; begin(at); }
    // Pulls the line low whatever the others do.
    void noise(int64_t at, int64_t length) { noise_.push_back({at, at + length}); }
    // The device pulls the line low for 3.6 ms at this falling edge of a frame,
    // counted from the first bit after the start bit.
    void signal_error_at(int bit) { signal_bit_ = bit; }
    bool line_high() const { return high_at(now); }
    int64_t now = 0;

    void run(int64_t duration) {
        for (const int64_t end = now + duration;;) {
            const int64_t next = std::min({tick_at_, output_at_, device_at_, sample_at_, hold_until_, noise_at()});
            if (next > end) { now = end; return; }
            now = next;
            if (next == noise_at()) toggle_noise();
            else if (next == output_at_) apply_output();
            else if (next == hold_until_) { hold_until_ = never; hold_ = false; changed(); }
            else if (next == device_at_) device();
            else if (next == sample_at_) sample();
            else tick();
        }
    }

private:
    static constexpr int clock_age = 3;     // The interrupt takes the time, then reads the line
    static constexpr int output_delay = 15; // and drives it last.

    bool any_low() const { return engine_low_ || device_low_ || hold_ || noise_low_; }
    bool high_at(int64_t time) const { return !low_ && time >= released + rise; }
    void changed() {
        const bool low = any_low();
        if (low && !low_) {
            const bool fell = high_at(now);
            low_ = true;
            if (fell) falling();
        } else if (!low && low_) { low_ = false; released = now; }
    }

    int64_t noise_at() const { return noise_.empty() ? never : noise_low_ ? noise_.front().to : std::max(noise_.front().from, now); }
    void toggle_noise() {
        if (noise_low_) noise_.erase(noise_.begin());
        noise_low_ = !noise_low_;
        changed();
    }

    void tick() {
        const bool low = engine.tick(static_cast<uint64_t>(now - random.between(0, clock_age)), high_at(now));
        cec::Frame got;
        if (engine.take_received(got)) engine_received.push_back(got);
        const auto result = engine.take_result();
        if (result != cec::TxResult::Pending) engine_results.push_back(result);
        if (low != engine_low_) { output_ = low; output_at_ = now + output_delay; }
        // Ticks missed meanwhile come as one.
        tick_number_ = std::max(tick_number_ + 1, (now - tick_phase_) / 50 + 1);
        const bool late = late_one_in && random.between(1, late_one_in) == 1;
        tick_at_ = std::max(tick_phase_ + tick_number_ * 50 + random.between(0, late ? late_by : delay), now + output_delay + 1);
    }
    void apply_output() {
        output_at_ = never;
        engine_low_ = output_;
        if (engine_low_) engine_lows.push_back({now, never});
        else engine_lows.back().to = now;
        changed();
    }

    // The device as a sender.
    int64_t scaled(Range range) { return static_cast<int64_t>(random.between(range.low, range.high) * timing.clock); }
    void begin(int64_t at) { bit_ = -1; step_ = 0; device_at_ = at; ++tries_; }
    void stop(Sent how) { sent = how; device_at_ = never; bit_ = -2; device_low_ = false; changed(); }
    bool value() const {
        const int bit = bit_ % 10, byte = bit_ / 10;
        return bit == 9 || (bit == 8 ? byte + 1 == out_.size : (out_.data[byte] >> (7 - bit)) & 1);
    }
    void device() {
        if (step_ == 0) { // The bit begins.
            fell_ = now;
            const int64_t low = bit_ < 0 ? scaled(timing.start_low) : scaled(value() ? timing.one : timing.zero);
            bit_ends_ = now + scaled(bit_ < 0 ? timing.start : timing.bit);
            device_low_ = true; step_ = 1; device_at_ = now + low;
            device_lows.push_back({now, device_at_});
            changed();
        } else if (step_ == 1) {
            device_low_ = false; changed();
            step_ = bit_ >= 0 && value() ? 2 : 3;
            device_at_ = bit_ < 0 ? bit_ends_ : fell_ + static_cast<int64_t>((step_ == 2 ? 1050 : 1950) * timing.clock);
        } else if (step_ == 2) {
            const bool high = line_high() || !notices;
            if (bit_ % 10 == 9) acknowledged_ = high == ((out_.data[0] & 15) == 15) || !notices;
            else if (!high) { again(bit_ < 8 ? Sent::LostCollision : Sent::Disturbed); return; }
            step_ = 3; device_at_ = fell_ + static_cast<int64_t>(1950 * timing.clock);
        } else if (step_ == 3) {
            // No bit is low for as long as this, except where another device
            // signals an error.
            if (bit_ >= 0 && notices && !line_high()) again(Sent::Disturbed);
            else if (bit_ >= 0 && bit_ % 10 == 9 && !acknowledged_) again(Sent::NotAcknowledged);
            else if (++bit_ >= out_.size * 10) stop(Sent::Acknowledged);
            else { step_ = 0; device_at_ = std::max(bit_ends_, now); }
        } else if (line_high() && now - released >= 3 * 2400) begin(now);
        else device_at_ = now + 50;
    }
    // Sends the frame once more when the line has been free for long enough.
    void again(Sent how) {
        disturbed += how == Sent::Disturbed;
        if (how != Sent::LostCollision) { heard_bit_ = -1; sample_at_ = never; } // It was its own.
        if (tries_ >= attempts) { stop(how); return; }
        bit_ = -2; step_ = 4; device_at_ = now + 50;
    }

    // The device as a receiver.
    void falling() {
        const int64_t period = now - heard_fall_;
        const bool sending = bit_ != -2;
        heard_fall_ = now;
        heard_bit_ = period > 4000 && period < 5000 ? 0 : period < 3000 && heard_bit_ >= 0 ? heard_bit_ + 1 : -1;
        if (heard_bit_ < 0) { sample_at_ = never; return; }
        if (heard_bit_ == 0) in_ = {};
        if (!sending && heard_bit_ == signal_bit_) { signal_bit_ = -1; heard_bit_ = -1; hold(3600); return; }
        if (!sending && heard_bit_ % 10 == 9 && (in_.data[0] & 15) == address) hold(acknowledge_low);
        sample_at_ = now + 1050;
    }
    void hold(int length) { hold_ = true; hold_until_ = now + length; }
    void sample() {
        sample_at_ = never;
        const int bit = heard_bit_ % 10;
        if (heard_bit_ / 10 >= 16) { heard_bit_ = -1; return; }
        if (bit < 8) in_.data[heard_bit_ / 10] = static_cast<uint8_t>(in_.data[heard_bit_ / 10] << 1 | line_high());
        else if (bit == 8) { in_.size = static_cast<uint8_t>(heard_bit_ / 10 + 1); last_byte_ = line_high(); }
        else if (last_byte_) { if (bit_ == -2) received.push_back(in_); heard_bit_ = -1; }
    }

    bool low_ = false, engine_low_ = false, device_low_ = false, hold_ = false, noise_low_ = false, output_ = false;
    int tick_phase_;
    int64_t tick_number_ = 0, tick_at_ = 100, output_at_ = never;
    std::vector<Low> noise_;
    cec::Frame out_{}, in_{};
    int bit_ = -2, step_ = 0, tries_ = 0, heard_bit_ = -1, signal_bit_ = -1;
    bool acknowledged_ = false, last_byte_ = false;
    int64_t device_at_ = never, fell_ = 0, bit_ends_ = 0, heard_fall_ = -1000000, sample_at_ = never, hold_until_ = never;
};
}
