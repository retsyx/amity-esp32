/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#pragma once
// The BLE remote of radio_sharing_test. components/ble_remote/ble_remote.cpp
// and gatt_transport.cpp build on different fake NimBLE headers, so the remote
// is compiled on its own and reaches the shared host of gatt_fakes.cpp through
// this interface, which names no NimBLE type.
#include "esp_err.h"
#include <cstddef>
#include <cstdint>

namespace radio_sharing {

// The remote's GAP procedures on the shared host, implemented by the test.
struct ConnectEvents {
    void (*connected)(int status, uint16_t handle, void *context);
    void (*disconnected)(int reason, uint16_t handle, void *context);
    void *context;
};
int connect(bool accept_list, int32_t duration_ms, ConnectEvents events);
int scan(int32_t duration_ms);
int terminate(uint16_t handle);
bool linked(uint16_t handle);

// Starts the remote with this many saved, bonded and sleeping remotes.
void start_remote(std::size_t saved);
// Whether the remote task has a command waiting, as after a wake.
bool remote_woken();
// Runs the remote task from its queue wait to the next one, and returns how
// long that one may last, in milliseconds.
int64_t remote_turn();
// Whether paired remotes are listened for: a connection attempt through the
// accept list that has not been cancelled.
bool remote_listening();
std::size_t remotes_paired();
// Unpair for the first remote, and whether the controller still has its key.
void unpair_remote();
bool controller_has_unpaired_key();
// An unpaired remote advertises to the running pairing search.
void remote_advertises();

}  // namespace radio_sharing
