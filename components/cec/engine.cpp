/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#include "cec/engine.hpp"

namespace cec {
// How long a bit may measure. An edge shows at the next tick, up to 50 us
// late, and that tick may itself come almost a whole interval late, so what
// was measured between two edges can be this much off either way.
constexpr uint32_t tick_error = 100;
// A line that rises as slowly as the standard allows, 250 us from 10% to 90%,
// reads high about this much after its release. That only makes a low longer.
constexpr uint32_t slow_rise = 100;
constexpr uint32_t start_low_min = 3500 - tick_error, start_low_max = 3900 + tick_error + slow_rise;
constexpr uint32_t start_min = 4300 - tick_error, start_max = 4700 + tick_error;
constexpr uint32_t bit_min = 2050 - tick_error, bit_max = 2750 + tick_error;
constexpr uint32_t one_low_min = 400 - tick_error, one_low_max = 800 + tick_error + slow_rise;
constexpr uint32_t zero_low_min = 1300 - tick_error, zero_low_max = 1700 + tick_error + slow_rise;
// A bit is sampled by the first tick after 1050 us: a one has ended by then,
// and a zero has not.
static_assert(one_low_max < 1050 && zero_low_min >= 1050 + tick_error);
static_assert(zero_low_max < start_low_min && start_low_max < start_min);
// No bit that the standard allows is this short. A few microseconds pass
// between reading the clock and reading the line.
constexpr uint32_t bit_too_short = 2050 - 10;

bool fence_current(ExecutionFence fence) {
    return (!fence.generation || fence.generation->load(std::memory_order_acquire) == fence.expected_generation) &&
        (!fence.secondary_generation ||
         fence.secondary_generation->load(std::memory_order_acquire) == fence.expected_secondary_generation);
}
void Engine::set_address(uint8_t address) {
    auto replacement = policy_pending_ ? pending_policy_ : policy_;
    replacement.ack_address = address < 15 ? address : 15;
    install_receive_policy(replacement);
}

bool Engine::install_receive_policy(ReceivePolicy policy) {
    if (policy.ack_address > 15) return false;
    if (receiving_ || ack_drive_ || transmitting_) {
        pending_policy_ = policy;
        policy_pending_ = true;
    } else {
        policy_ = policy;
        policy_pending_ = false;
    }
    return true;
}

bool Engine::begin(const Frame &frame, uint64_t now, FreeTime free_time, ExecutionFence fence) {
    if (busy() || frame.size == 0 || frame.size > 16 || !fence_current(fence)) return false;
    tx_ = frame;
    tx_fence_ = fence;
    pending_ = true;
    tx_started_ = false;
    requested_ = now;
    free_time_ = free_time;
    result_ = TxResult::Pending;
    diagnostic_ = {};
    return true;
}

void Engine::fail(TxResult result) {
    transmitting_ = pending_ = false;
    result_ = result;
    // Another device may go on with a frame of its own.
    if (result == TxResult::ArbitrationLost || result == TxResult::LineError) self_rx_ = false;
}

void Engine::line_error(LineErrorReason reason, uint64_t now, uint64_t gap, bool high) {
    const uint64_t elapsed = now - tx_start_;
    diagnostic_.at_us = now;
    diagnostic_.tick_gap_us = gap;
    diagnostic_.elapsed_us = elapsed > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(elapsed);
    diagnostic_.reason = reason;
    diagnostic_.line_high = high;
    if (elapsed < 4500) {
        diagnostic_.slot = -1;
        diagnostic_.within_us = static_cast<uint16_t>(elapsed);
    } else if (elapsed - 4500 < uint32_t{tx_.size} * 2400 * 10) {
        // Preserve the ISR's 32-bit division; no 64-bit compiler helper may
        // enter this wire path while the flash cache is unavailable.
        const auto data_elapsed = static_cast<uint32_t>(elapsed - 4500);
        diagnostic_.slot = static_cast<int16_t>(data_elapsed / 2400);
        diagnostic_.within_us = static_cast<uint16_t>(data_elapsed % 2400);
    } else {
        diagnostic_.slot = -2;
        diagnostic_.within_us = 0;
    }
    fail(TxResult::LineError);
}

void Engine::receive_tick(uint64_t now, bool high) {
    if (ack_drive_ && now >= ack_until_) ack_drive_ = false;
    if (high != last_high_) {
        if (!high) {
            const auto period = now - falling_;
            if (receiving_) {
                if (bad_low_ || period < (start_seen_ ? start_min : bit_min) ||
                    period > (start_seen_ ? start_max : bit_max)) {
                    receiving_ = false;
                    // This bit was too short, even if its beginning showed a
                    // tick late. A low that is too long for any bit tells the
                    // sender to repeat its frame.
                    if (!start_seen_ && !self_rx_ && now - fell_after_ < bit_too_short) {
                        ack_drive_ = error_signal_ = true;
                        ack_until_ = now + 3600;
                    }
                } else {
                    start_seen_ = false;
                    sampled_ = false;
                    if (rx_bit_ == 9 && rx_.size && !self_rx_ &&
                        (rx_.data[0] & 15) == policy_.ack_address && policy_.ack_address < 15) {
                        ack_drive_ = true;
                        ack_until_ = now + 1500;
                    }
                }
            }
            falling_ = now;
            fell_after_ = last_tick_;
        } else {
            const auto low = now - falling_;
            // The free time counts from the start of a frame's last bit. After
            // anything longer than a bit it counts from the wire's release.
            free_since_ = low <= zero_low_max ? falling_ : now;
            if (error_signal_) error_signal_ = false; // As long as a start bit, but none.
            else if (low >= start_low_min && low <= start_low_max) {
                receiving_ = start_seen_ = true;
                sampled_ = true;
                self_rx_ = transmitting_;
                bad_low_ = false;
                rx_ = {};
                rx_bit_ = rx_byte_ = 0;
            } else if (receiving_ && !start_seen_ &&
                       !((low >= one_low_min && low <= one_low_max) || (low >= zero_low_min && low <= zero_low_max))) {
                bad_low_ = true; // The next edge ends the frame, and shows how long this bit was.
            }
        }
        last_high_ = high;
    }
    if (receiving_ && now - falling_ > (start_seen_ ? start_max : bit_max)) {
        receiving_ = false;
        ack_drive_ = false;
    }
    if (!receiving_ || start_seen_ || sampled_ || bad_low_ || now - falling_ < 1050) return;
    sampled_ = true;
    if (rx_bit_ < 8) {
        rx_byte_ = static_cast<uint8_t>((rx_byte_ << 1) | (high ? 1 : 0));
        if (rx_bit_ == 7) {
            if (rx_.size == 16) { receiving_ = false; return; }
            rx_.data[rx_.size++] = rx_byte_;
            rx_byte_ = 0;
        }
    } else if (rx_bit_ == 8) eom_ = high;
    else if (eom_) {
        if (!self_rx_ && rx_.size &&
            (policy_.observe_all || (rx_.data[0] & 15) == policy_.ack_address || (rx_.data[0] & 15) == 15)) {
            received_.frame = rx_;
            received_.local_rx_sequence = ++rx_sequence_;
            received_.local_monotonic_us = now;
            received_.addressed_to_local_identity = policy_.ack_address < 15 &&
                (rx_.data[0] & 15) == policy_.ack_address;
            rx_ready_ = true;
        }
        receiving_ = false;
    }
    rx_bit_ = static_cast<uint8_t>((rx_bit_ + 1) % 10);
}

bool Engine::tick(uint64_t now, bool high) {
    // Timing discontinuities (for example an unexpectedly masked interrupt)
    // invalidate a frame instead of emitting a malformed continuation.
    const uint64_t gap = last_tick_ ? now - last_tick_ : 0;
    if (last_tick_ && gap > 200) {
        receiving_ = ack_drive_ = false;
        if (transmitting_) line_error(LineErrorReason::TickGap, now, gap, high);
    }
    receive_tick(now, high);
    last_tick_ = now;
    if (policy_pending_ && !receiving_ && !ack_drive_ && !transmitting_) {
        policy_ = pending_policy_;
        policy_pending_ = false;
    }
    if (pending_) {
        // self_rx_ still tells whether this engine sent the last frame.
        const uint32_t free_time = 2400 * (free_time_ == FreeTime::Retry ? 3 : self_rx_ ? 7 : 5);
        // Recheck at the actual first wire edge, after arbitrary bus free-time
        // waits. In-flight frames finish normally; they cannot be unsent.
        if (!fence_current(tx_fence_)) fail(TxResult::Cancelled);
        else if (now - requested_ > 1000000) fail(TxResult::Timeout);
        else if (high && !receiving_ && now - free_since_ >= free_time) {
            pending_ = false;
            transmitting_ = true;
            tx_started_ = true;
            tx_start_ = now;
            tx_slot_ = -1;
            tx_sampled_ = false;
        }
    }
    if (!transmitting_) return ack_drive_;
    const auto elapsed = now - tx_start_;
    if (elapsed < 4500) return elapsed < 3700;
    // A frame is bounded to < 400 ms. Keep division 32-bit so ISR execution
    // cannot introduce a flash-resident 64-bit compiler runtime helper.
    const auto data_elapsed = static_cast<uint32_t>(elapsed - 4500);
    const auto slot = static_cast<int>(data_elapsed / 2400);
    const auto within = data_elapsed % 2400;
    const auto bit = slot % 10;
    const auto byte = slot / 10;
    if (slot != tx_slot_) {
        // A device may take long to end its acknowledgement. The line only has
        // to be high again when the next bit begins or the frame is over.
        if (bit == 0 && byte && !high) { line_error(LineErrorReason::LowLine, now, gap, high); return false; }
        tx_slot_ = slot; tx_sampled_ = false;
    }
    if (byte >= tx_.size) {
        fail(TxResult::Success);
        return ack_drive_;
    }
    const bool one = bit < 8 ? ((tx_.data[byte] >> (7 - bit)) & 1) :
                     bit == 8 ? byte + 1 == tx_.size : true;
    if (within >= 1050 && !tx_sampled_) {
        tx_sampled_ = true;
        if (bit == 9) {
            const bool broadcast = (tx_.data[0] & 15) == 15;
            if (high != broadcast) { fail(TxResult::Nack); return false; }
        } else if (one && !high) {
            // The header decides a collision: the sender's address, or the
            // recipient's when another device polls for this sender's own. A
            // line held low in a later byte has broken the frame.
            if (byte == 0) fail(TxResult::ArbitrationLost);
            else line_error(LineErrorReason::LowLine, now, gap, high);
            return false;
        }
    }
    // Every other bit must return high by 1.75 ms. Detect a stuck line before
    // proceeding to the next slot.
    if (bit != 9 && within >= 1800 && !high) {
        // In the header a line that did go high and fell again is the next bit
        // of a device with a faster clock that started together with this one.
        // It goes on, and this frame was not sent.
        if (byte == 0 && now - falling_ < 1050) fail(TxResult::ArbitrationLost);
        else line_error(LineErrorReason::LowLine, now, gap, high);
        return false;
    }
    return within < (one ? 600u : 1500u);
}

bool Engine::take_received(Frame &frame) {
    if (!rx_ready_) return false;
    frame = received_.frame;
    rx_ready_ = false;
    return true;
}
bool Engine::take_observation(ReceiveObservation &observation) {
    if (!rx_ready_) return false;
    observation = received_;
    rx_ready_ = false;
    return true;
}
TxResult Engine::take_result() {
    auto result = result_;
    result_ = TxResult::Pending;
    return result;
}
const TxDiagnostic &Engine::diagnostic() const { return diagnostic_; }
}
