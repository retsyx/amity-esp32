/*
 * Copyright 2026.
 * This file is part of Amity-esp32.
 * Amity-esp32 is free software: you can redistribute it and/or modify it under the terms of the
 * GNU General Public License as published by the Free Software Foundation, either version 3 of the
 * License, or (at your option) any later version.
 */

#pragma once
// The Amity build's values that main/main.cpp reads. The two settings that app_main tests with #if,
// CONFIG_SPIRAM_USE_MALLOC and CONFIG_AMITY_PRODUCTION_UPDATES, come from each
// test build's definitions instead: main_test builds once with neither and once
// with both.
#define CONFIG_LWIP_IPV6_NUM_ADDRESSES 6
#define CONFIG_AMITY_BOARD_RESET_GPIO 4
#define CONFIG_AMITY_TENTACLE0_FRONT_GPIO 1
#define CONFIG_AMITY_TENTACLE0_BACK_GPIO 2
#define CONFIG_AMITY_TENTACLE1_FRONT_GPIO 5
#define CONFIG_AMITY_TENTACLE1_BACK_GPIO 6
#define CONFIG_AMITY_TENTACLE2_FRONT_GPIO 7
#define CONFIG_AMITY_TENTACLE2_BACK_GPIO 8
#define CONFIG_AMITY_TENTACLE3_FRONT_GPIO 9
#define CONFIG_AMITY_TENTACLE3_BACK_GPIO 44
