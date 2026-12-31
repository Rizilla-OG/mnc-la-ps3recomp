// Tells the runtime's upscaler (FSR 3.1) what the scene of Midnight Club: Los Angeles looks like.
//
// The upscaler works on the scene before it is stretched to the display and the dials go on top. For
// that it has to know the scene's targets from all the others, and where a draw keeps its camera. Both
// were read off a captured frame; how the upscaler uses them is in the runtime's rsx_vk_upscale.h. The
// menu's UPSCALING line turns it on (mnc_graphics_menu.cpp).

#include <rsx_vulkan_backend.h>

namespace
{

// The game draws the scene as 960x704 pixels with two samples each, side by side in a target twice
// as wide, puts those together, and stretches the result to 1280x720.
//
// Its vertex programs share their first constants: 0 to 3 are the object's place in the world, 8 to
// 11 the way from the object to the screen, one row of the matrix each. All programs of the captured
// scene read the latter there.
constexpr rsx_vulkan_scene Scene = {
	960, // width
	704, // height
	2, // samples side by side
	0, // first constant of object to world
	8, // first constant of object to screen
	1.0f, // mnc: guess, the game's unit of length is the metre: cars come out about 4.5 long
};

bool
DescribeScene()
{
	rsx_vulkan_backend_set_scene(&Scene);
	return true;
}

// Before main(), so it is there when the renderer starts. The result is kept only so the call cannot
// be dropped.
const bool described = DescribeScene();

} // namespace
