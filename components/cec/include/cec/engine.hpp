/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#pragma once
#include <cstddef>
#include <cstdint>
#include <atomic>
#ifdef ESP_PLATFORM
#include "esp_attr.h"
#define CEC_IRAM IRAM_ATTR
#else
#define CEC_IRAM
#endif

namespace cec {
struct Frame {
    uint8_t data[16]{};
    uint8_t size = 0;
    uint8_t source() const { return data[0] >> 4; }
    uint8_t destination() const { return data[0] & 15; }
};
enum class TxResult : uint8_t { Pending, Success, Nack, ArbitrationLost, LineError, Timeout, Cancelled };
// How long the wire must have been free before a frame starts (HDMI-CEC, CEC
// Table 4): 3 bit periods if its last attempt was not successful, also when it
// lost a collision. A new frame waits for 5, or for 7 if this port sent the
// last one too, so a frame that lost a collision goes before it.
enum class FreeTime : uint8_t { Retry, NewFrame };

// Numeric wire evidence only. A LineError can be a missed timer deadline or
// a sampled low line; it is not by itself proof of faulty external wiring.
enum class LineErrorReason : uint8_t { None, TickGap, LowLine, BeginRejected };
struct TxDiagnostic {
    uint64_t at_us = 0, tick_gap_us = 0;
    uint32_t elapsed_us = 0;
    // -1 is the start bit; -2 means after the frame's last slot.
    int16_t slot = -1;
    uint16_t within_us = 0;
    LineErrorReason reason = LineErrorReason::None;
    bool line_high = false;
};

// Local task/ISR fencing only. The stable generation must outlive every queued
// and in-flight operation. Firmware requires it to reside in internal RAM.
struct ExecutionFence {
    const std::atomic<uint32_t> *generation = nullptr;
    uint32_t expected_generation = 0;
    const std::atomic<uint32_t> *secondary_generation = nullptr;
    uint32_t expected_secondary_generation = 0;
};
// Xtensa does not report all atomic read/modify/write operations lock-free,
// but an aligned 32-bit acquire load is inline. Audit the target load's IRAM
// relocations; never substitute a wider atomic here.
static_assert(sizeof(std::atomic<uint32_t>) == sizeof(uint32_t));
static_assert(alignof(std::atomic<uint32_t>) >= alignof(uint32_t));
bool CEC_IRAM fence_current(ExecutionFence fence);

// Address 15 means no ACK ownership. Observation never grants ownership.
struct ReceivePolicy {
    bool observe_all = false;
    uint8_t ack_address = 15;
};
struct ReceiveObservation {
    Frame frame;
    uint64_t local_rx_sequence = 0;
    uint64_t local_monotonic_us = 0;
    bool addressed_to_local_identity = false;
};

// Allocation-free wire state machine. Call tick at <= 50 us intervals. All
// timestamps are monotonic microseconds. The returned value means pull LOW;
// false always means release the open-drain output, never drive it high.
class Engine {
public:
    void set_address(uint8_t address);
    // A replacement waits until the current frame and its ACK have ended.
    bool install_receive_policy(ReceivePolicy policy);
    bool begin(const Frame &frame, uint64_t now, FreeTime free_time = FreeTime::NewFrame, ExecutionFence fence = {});
    bool CEC_IRAM tick(uint64_t now, bool line_high);
    bool CEC_IRAM take_received(Frame &frame);
    bool CEC_IRAM take_observation(ReceiveObservation &observation);
    TxResult CEC_IRAM take_result();
    // Retained through result consumption, until the next accepted begin().
    // The bus copies it with the terminal result under the same ISR lock.
    const TxDiagnostic &CEC_IRAM diagnostic() const;
    bool busy() const { return pending_ || transmitting_; }
    // Sticky for this attempt, including terminal failure after the first edge.
    bool CEC_IRAM started() const { return tx_started_; }
private:
    void CEC_IRAM fail(TxResult result);
    void CEC_IRAM line_error(LineErrorReason reason, uint64_t now, uint64_t gap, bool high);
    void CEC_IRAM receive_tick(uint64_t now, bool high);
    ReceivePolicy policy_{}, pending_policy_{};
    bool policy_pending_ = false;
    bool last_high_ = true;
    uint64_t last_tick_ = 0, falling_ = 0, free_since_ = 0;
    uint64_t fell_after_ = 0; // The last tick before the edge that falling_ dates.
    bool receiving_ = false, start_seen_ = false, sampled_ = true, bad_low_ = false, self_rx_ = false;
    // ack_drive_ pulls low for an ACK, or with error_signal_ to refuse a frame.
    bool ack_drive_ = false, error_signal_ = false, eom_ = false, rx_ready_ = false;
    uint8_t rx_bit_ = 0, rx_byte_ = 0;
    uint64_t ack_until_ = 0;
    Frame rx_{};
    ReceiveObservation received_{};
    uint64_t rx_sequence_ = 0;
    Frame tx_{};
    ExecutionFence tx_fence_{};
    bool pending_ = false, transmitting_ = false, tx_sampled_ = false, tx_started_ = false;
    uint64_t requested_ = 0, tx_start_ = 0;
    FreeTime free_time_ = FreeTime::NewFrame;
    int tx_slot_ = -1;
    TxResult result_ = TxResult::Pending;
    TxDiagnostic diagnostic_{};
};
}
