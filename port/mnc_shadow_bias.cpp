// mnc: enough depth bias for the game's shadow filter, so that sunlit ground does not shadow itself.
//
// What the game does. It draws the depth of the scene, seen from the sun, into four square maps, each
// covering more of the city than the one before. They lie side by side in one target. A pixel then counts
// as lit when it is no further from the sun than what the map says. It asks at three places around its
// own, up to four texels away in the first map, three in the second, two in the third and one in the last,
// and turns those places from pixel to pixel.
//
// On ground that slopes away from the sun, a place some texels off is nearer to the sun by that many times
// the slope. The maps are therefore drawn a little further away: by 4 times the slope of each triangle in
// the first map, 4.12 times in the others.
//
// What goes wrong. The GPU takes the larger of the slopes along x and along y for "the slope". That is the
// whole slope when it runs along one of the two, but only 0.7 of it on a diagonal, and which it is depends
// on where the car is heading. On a diagonal some of the three places come out in shadow, others not, and
// open road shows the pattern in which they turn: a fine grid.
//
// What this file does. It raises the factor to what each map's filter needs in the worst direction. That
// moves shadows by some 10 cm at most, since the maps with large texels have a small filter and need
// little more than they get, or nothing.
//
// MNC_SHADOW_BIAS=0 leaves the game's factors.

#include <rsx_draw_engine.h>
#include <rsx_vulkan_backend.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace
{

// The maps: two rows of two, the finest first.
constexpr uint32_t MapSide = 640; // texels
constexpr uint32_t MapsInRow = 2;
constexpr uint32_t MapsInColumn = 2;
constexpr uint32_t FilterRadiusOfFirst = 4; // texels, one less for each map after it

// The slope factor that keeps a plane lit under a filter of this radius, in any direction. The filter also
// mixes the four texels around each of its places, which reaches one more texel in x and in y. We may draw
// the maps with more texels than the game does: that last step is then smaller, the radius is not.
float
FactorFor(const uint32_t radius)
{
	const uint32_t texelsPerTexel = std::max(rsx_vulkan_backend_render_scale() * rsx_vulkan_backend_shadow_scale(), 1u);
	return std::sqrt(2.0f) * static_cast<float>(radius) + 2.0f / static_cast<float>(texelsPerTexel);
}

// The factor for a draw with a polygon offset into the rectangle given, in the game's pixels. Anything that
// is not one of the shadow maps keeps the game's.
float
SlopeFactor(const float gameFactor, const uint32_t x, const uint32_t y, const uint32_t width, const uint32_t height)
{
	const uint32_t column = x / MapSide;
	const uint32_t row = y / MapSide;
	const bool isMap = width == MapSide && height == MapSide && x % MapSide == 0 && y % MapSide == 0 && column < MapsInRow && row < MapsInColumn;
	if (!isMap || gameFactor <= 0.0f)
	{
		return gameFactor;
	}
	return std::max(gameFactor, FactorFor(FilterRadiusOfFirst - (row * MapsInRow + column)));
}

// Static initialisation runs before main(), so the engine has it from the first draw on.
bool
Install()
{
	const char *const setting = getenv("MNC_SHADOW_BIAS");
	const bool isOn = setting == nullptr || strcmp(setting, "0") != 0;
	if (isOn)
	{
		rsx_draw_engine_set_polygon_slope(SlopeFactor);
	}
	return isOn;
}

const bool isInstalled = Install();

} // namespace
