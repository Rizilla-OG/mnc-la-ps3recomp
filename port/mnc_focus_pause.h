// mnc: whether the game stands still while the player is at another window. Set by the pause menu
// (mnc_graphics_menu.cpp), carried out in mnc_focus_pause.cpp. Safe on any thread.

#pragma once

#include <cstdint>

// 1: it stops, 0: it plays on.
uint32_t FocusPause_Get();
void FocusPause_Set(uint32_t on);
