// mnc: how sharp the far city is. Set by the pause menu (mnc_graphics_menu.cpp), carried out in mnc_distance.cpp.
// Safe on any thread.

#pragma once

#include <cstdint>

// 1 = blurred as on the PS3, 2 and 3 = the same blur made with more pixels, 4 = no blur by distance.
constexpr uint32_t DistanceAsOnPs3 = 1;
constexpr uint32_t DistanceSharp = 4;

uint32_t Distance_Get();
void Distance_Set(uint32_t level);
