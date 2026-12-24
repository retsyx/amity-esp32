/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#pragma once
// Whether NimBLE's advertiser is still running, and the end of a link. As in
// NimBLE, the header brings in the build configuration and the reasons.
#include "sdkconfig.h"
#include <stdint.h>

#define BLE_ERR_REM_USER_CONN_TERM 0x13
#define BLE_HS_EALREADY 2
#define BLE_HS_ENOTCONN 7

#ifdef __cplusplus
extern "C" {
#endif

int ble_gap_adv_active(void);
int ble_gap_terminate(uint16_t conn_handle, uint8_t hci_reason);

#ifdef __cplusplus
}
#endif
