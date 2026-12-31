// mnc: how often a second the scripts of the HUD and the menus run. Set by the pause menu (mnc_graphics_menu.cpp), carried
// out in mnc_hud_rate.cpp. Safe on any thread.

#pragma once

#include <cstdint>

// Steps a second. HudRateEveryFrame: one for each frame. HudRateOriginal: as many as on the console.
constexpr uint32_t HudRateEveryFrame = 0;
constexpr uint32_t HudRateOriginal = 30;

uint32_t HudRate_Get();
void HudRate_Set(uint32_t stepsPerSecond);
