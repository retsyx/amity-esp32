/* Copyright 2026. GPL-3.0-or-later. */
#pragma once
#include "cec/board_profile.hpp"
#include "sdkconfig.h"

namespace amity {
// Every Amity board runs this one mapping. A board with a single HDMI adapter
// uses adapter 0 and leaves the pins of the other three unconnected.
inline constexpr cec::BoardProfile board_profile{
    cec::BoardProfileId::Development4Tentacle, 1, amity::max_tentacles,
    {
        {0, cec::Side::Front, CONFIG_AMITY_TENTACLE0_FRONT_GPIO},
        {0, cec::Side::Back, CONFIG_AMITY_TENTACLE0_BACK_GPIO},
        {1, cec::Side::Front, CONFIG_AMITY_TENTACLE1_FRONT_GPIO},
        {1, cec::Side::Back, CONFIG_AMITY_TENTACLE1_BACK_GPIO},
        {2, cec::Side::Front, CONFIG_AMITY_TENTACLE2_FRONT_GPIO},
        {2, cec::Side::Back, CONFIG_AMITY_TENTACLE2_BACK_GPIO},
        {3, cec::Side::Front, CONFIG_AMITY_TENTACLE3_FRONT_GPIO},
        {3, cec::Side::Back, CONFIG_AMITY_TENTACLE3_BACK_GPIO},
    }, CONFIG_AMITY_BOARD_RESET_GPIO, -1
};
}
