// mnc: the shape of the picture, for monitors that are not 16:9. How it works is written out in
// mnc_screen_shape.cpp. Safe on any thread.

#ifndef MNC_SCREEN_SHAPE_H
#define MNC_SCREEN_SHAPE_H

#include <cstdint>

// In the order of the menu's steps. The numbers go into the settings file.
enum ScreenShape : uint32_t
{
	ScreenShapeAuto, // the window's own
	ScreenShape16To9, // the game's
	ScreenShape16To10,
	ScreenShape21To9,
	ScreenShape32To9,
	ScreenShape4To3,
	ScreenShapeCount,
};

uint32_t ScreenShape_Get();
void ScreenShape_Set(uint32_t shape);

#endif // MNC_SCREEN_SHAPE_H
