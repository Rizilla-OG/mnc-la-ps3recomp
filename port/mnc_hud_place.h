// mnc: where the parts of the HUD sit. How it works is written out in mnc_hud_place.cpp. Safe on any thread.

#ifndef MNC_HUD_PLACE_H
#define MNC_HUD_PLACE_H

#include <cstdint>

// The numbers go into the settings file.
enum HudPlace : uint32_t
{
	HudPlaceCenter, // the game's own places, which keep away from the edges for the TVs of its time
	HudPlaceEdges, // in the corners of the picture
};

uint32_t HudPlace_Get();
void HudPlace_Set(uint32_t place);

#endif // MNC_HUD_PLACE_H
