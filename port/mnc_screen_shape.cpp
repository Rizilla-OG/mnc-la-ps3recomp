// mnc: pictures that are wider or narrower than the game's 16:9.
//
// The console draws 1280x720. The runtime can draw the same picture with more or fewer pixels from left to right
// (rsx_vulkan_backend_set_shape). The game knows nothing of that, so alone it would only pull everything apart.
// This file widens the game's cameras by the same amount: height and size of things stay, and there is more to
// see at the sides, or less with a narrow picture. What is out of view the game works out from the same cameras, so
// nothing is missing at the new edges.
//
// Not every camera shows on the screen. The reflections on the cars are drawn into square pictures of their own,
// which keep their shape. The game gives those cameras their shape in so many words, and it is far from a
// screen's.
//
// Flat things are a different matter. The HUD and the menus are looked after by mnc_hud_place.cpp. The subtitles have a
// flat view of their own, which gets more units at the sides here, so that the letters keep their shape.
//
// MNC_ASPECT=<n> gives the first value (ScreenShape in mnc_screen_shape.h).
//
// How it gets called: the linker's --wrap option (mnc_screen_shape.cmake) sends every call to the two lifted
// functions below to ours.

#include "mnc_screen_shape.h"

#include "mnc_lifted_calls.h"

#include <rsx_vulkan_backend.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdlib>

// Works out a camera's matrix from its angle and its shape. r3 = the view.
void UpdateCamera(ppu_context *ctx) __asm__("__wrap__Z13func_00536358P11ppu_context");
void LiftedUpdateCamera(ppu_context *ctx) __asm__("__real__Z13func_00536358P11ppu_context");

// Makes a view flat. f1 = its left edge, f2 = right, f3 = bottom, f4 = top, f5 and f6 = depth, r3 = the view.
void SetFlatView(ppu_context *ctx) __asm__("__wrap__Z13func_005361C8P11ppu_context");
void LiftedSetFlatView(ppu_context *ctx) __asm__("__real__Z13func_005361C8P11ppu_context");

namespace
{

struct Shape
{
	uint32_t width;
	uint32_t height;
};

// By ScreenShape. 0, 0 = the window's. A 21:9 monitor is really 64:27.
constexpr std::array<Shape, ScreenShapeCount> Shapes = {{{0, 0}, {16, 9}, {16, 10}, {64, 27}, {32, 9}, {4, 3}}};

// A view of the game, offsets in bytes. All are floats but the size, which is two int32.
constexpr uint32_t ViewWindowWidth = 0x2A0; // the part of the picture it fills, 0 to 1
constexpr uint32_t ViewWindowHeight = 0x2A4;
constexpr uint32_t ViewWidth = 0x2B0; // pixels
constexpr uint32_t ViewHeight = 0x2B4;
constexpr uint32_t ViewShape = 0x2BC; // width over height, 0 = that of its pixels

// Cameras for the screen are about 1.78, the square ones for reflections 1.
constexpr float LeastScreenShape = 1.3f;

float
ReadFloat(const uint32_t address)
{
	return std::bit_cast<float>(vm_read32(address));
}

// Sets the shape that the environment asks for and returns it. Runs before the renderer starts.
uint32_t
FirstShape()
{
	const char *const text = getenv("MNC_ASPECT");
	const uint32_t asked = text != nullptr && *text != '\0' ? static_cast<uint32_t>(strtoul(text, nullptr, 10)) : ScreenShape16To9;
	const uint32_t shape = std::min<uint32_t>(asked, ScreenShapeCount - 1);
	rsx_vulkan_backend_set_shape(Shapes.at(shape).width, Shapes.at(shape).height);
	return shape;
}

// The subtitles' view. The game sets it up once, when it starts, so it is kept to set it up again for another shape.
constexpr uint32_t SubtitlesReturn = 0x00283578; // where the call for it comes from, in the constructor of mcSubtitles
struct FlatView
{
	double left;
	double right;
	double bottom;
	double top;
	double nearest;
	double farthest;
};
FlatView subtitles;
std::atomic<uint32_t> subtitlesView{0}; // the view's address, 0 = not set up yet
std::atomic<float> subtitlesStretch{1.0f}; // what it is set up for

// Sets up the subtitles' view with room for a picture that is wider or higher than 16:9.
void
SetSubtitlesView(ppu_context *ctx, const uint32_t view, const float stretch)
{
	const double wider = std::max(1.0f, stretch);
	const double higher = std::max(1.0f, 1.0f / stretch);
	const double middleAcross = 0.5 * (subtitles.left + subtitles.right);
	const double middleDown = 0.5 * (subtitles.bottom + subtitles.top);
	ctx->gpr[3] = view;
	ctx->fpr[1] = middleAcross + (subtitles.left - middleAcross) * wider;
	ctx->fpr[2] = middleAcross + (subtitles.right - middleAcross) * wider;
	ctx->fpr[3] = middleDown + (subtitles.bottom - middleDown) * higher;
	ctx->fpr[4] = middleDown + (subtitles.top - middleDown) * higher;
	ctx->fpr[5] = subtitles.nearest;
	ctx->fpr[6] = subtitles.farthest;
	LiftedSetFlatView(ctx);
	RunQueuedTailCalls(ctx);
}

std::atomic<uint32_t> &
Current()
{
	// Made on first use. That is after the menu's settings file was read into the environment.
	static std::atomic<uint32_t> shape{FirstShape()};
	return shape;
}

} // namespace

// mnc: EBOOT 0x00536358, whenever a view gets a new angle, shape or size. The number in the view is put back
// afterwards: the game sets some views only once, and widening twice would be wrong.
void
UpdateCamera(ppu_context *ctx)
{
	Current(); // the first camera comes before the first menu
	const float stretch = rsx_vulkan_backend_stretch();
	const uint32_t subtitlesNow = subtitlesView.load(std::memory_order_acquire);
	if (subtitlesNow != 0 && subtitlesStretch.exchange(stretch, std::memory_order_relaxed) != stretch)
	{
		ppu_context registers = *ctx; // the call in progress needs its own afterwards
		SetSubtitlesView(&registers, subtitlesNow, stretch);
	}
	const uint32_t view = static_cast<uint32_t>(ctx->gpr[3]);
	const uint32_t given = vm_read32(view + ViewShape);
	float shape = std::bit_cast<float>(given);
	if (shape == 0.0f)
	{
		const float width = static_cast<float>(vm_read32(view + ViewWidth)) * ReadFloat(view + ViewWindowWidth);
		const float height = static_cast<float>(vm_read32(view + ViewHeight)) * ReadFloat(view + ViewWindowHeight);
		shape = height > 0.0f ? width / height : 0.0f;
	}
	if (stretch == 1.0f || shape < LeastScreenShape)
	{
		LiftedUpdateCamera(ctx);
		return;
	}
	vm_write32(view + ViewShape, std::bit_cast<uint32_t>(shape * stretch));
	LiftedUpdateCamera(ctx);
	RunQueuedTailCalls(ctx);
	vm_write32(view + ViewShape, given);
}

// mnc: EBOOT 0x005361C8, for every flat view: shadow maps, textures, the HUD, the subtitles.
void
SetFlatView(ppu_context *ctx)
{
	if (static_cast<uint32_t>(ctx->lr) != SubtitlesReturn)
	{
		LiftedSetFlatView(ctx);
		return;
	}
	const uint32_t view = static_cast<uint32_t>(ctx->gpr[3]);
	const float stretch = rsx_vulkan_backend_stretch();
	subtitles = {ctx->fpr[1], ctx->fpr[2], ctx->fpr[3], ctx->fpr[4], ctx->fpr[5], ctx->fpr[6]};
	subtitlesStretch.store(stretch, std::memory_order_relaxed);
	SetSubtitlesView(ctx, view, stretch);
	subtitlesView.store(view, std::memory_order_release);
}

uint32_t
ScreenShape_Get()
{
	return Current().load(std::memory_order_relaxed);
}

void
ScreenShape_Set(const uint32_t shape)
{
	const uint32_t known = std::min<uint32_t>(shape, ScreenShapeCount - 1);
	Current().store(known, std::memory_order_relaxed);
	rsx_vulkan_backend_set_shape(Shapes.at(known).width, Shapes.at(known).height);
}
