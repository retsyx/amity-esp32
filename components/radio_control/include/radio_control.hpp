// Copyright 2026. SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "esp_err.h"
#include "amity/consortium/radio.hpp"
namespace amity::radio {
esp_err_t start();
// Synchronous admission called by the wrapped SDK method before any Matter
// advertisement state is changed, including remotely opened windows.
bool matter_will_advertise();
// Takes the radio for a Matter window before the SDK prepares it. Cancels other
// setup and the wait for sleeping remotes, and returns once they have ended, or
// ESP_ERR_TIMEOUT after 3 s. Call it without the CHIP stack lock.
esp_err_t reserve_matter();
// Ends that reservation. The radio stays with Matter only if the SDK used it.
void release_matter();
// Takes the radio for Add Amity. An open Matter window that advertises over BLE
// is closed, unless a phone is connected to it, which refuses the reservation.
// Call it without the CHIP stack lock.
esp_err_t reserve_consortium(bool inviter, uint64_t& generation);
void release(uint64_t generation);
}
