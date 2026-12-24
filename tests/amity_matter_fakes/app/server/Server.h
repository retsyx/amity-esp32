/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#pragma once
// The Matter server's fabric table, fail-safe and commissioning window. The
// fail-safe query and the window's functions are strict seams.
#include "credentials/FabricTable.h"

namespace chip {
namespace app {

class FailSafeContext {
public:
    bool IsFailSafeFullyDisarmed() const;
};

}  // namespace app

class CommissioningWindowManager {
public:
    bool IsCommissioningWindowOpen() const;
    void CloseCommissioningWindow();
};

class Server {
public:
    static Server &GetInstance();
    FabricTable &GetFabricTable() { return mFabrics; }
    CommissioningWindowManager &GetCommissioningWindowManager() { return mCommissioningWindowManager; }
    app::FailSafeContext &GetFailSafeContext() { return mFailSafeContext; }

private:
    FabricTable mFabrics;
    CommissioningWindowManager mCommissioningWindowManager;
    app::FailSafeContext mFailSafeContext;
};

}  // namespace chip
