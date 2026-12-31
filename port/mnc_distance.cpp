// mnc: how sharp the far city is.
//
// What the game does. It makes a small copy of the finished scene, 480x352 pixels out of 960x704, and smears it
// for motion blur. The same picture serves as blur by distance: from some way off the camera on, the scene fades
// over into the small copy. On the PS3 that copy had half the lines of the scene, a soft look.
//
// What goes wrong. We can draw the scene with up to four times the lines. The small copy stayed as it was, so
// next to a sharp road the far houses and palms looked like blocks.
//
// What this file does. It gives the small copy more pixels too (rsx_vulkan_backend_set_effect_scale), and at the
// highest level it takes the blur by distance away while the player drives. Motion blur stays. Cutscenes and the
// garage have a blur of their own, which is there on purpose: that stays as well.
//
// How the blur is taken away. The game keeps four numbers for it: the distance where it starts, the distance over
// which it grows, its strength, and one more. Before each frame it moves the numbers in use toward the ones
// wanted. We set the wanted strength for driving to 0 for as long as that function runs, so the change is as
// smooth as the game's own, and the game's number is there again when the player goes back.
//
// MNC_DISTANCE=1..4 gives the first value, 1 unless set.

#include "mnc_distance.h"

#include "mnc_frame_hooks.h"
#include "mnc_lifted_calls.h"

#include <rsx_vulkan_backend.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>

// The runtime's list of the lifted functions. A later entry for an address replaces the one before it.
extern "C" void ppu_register_function(uint64_t address, void (*function)(ppu_context *));

namespace
{

// The game's blur by distance: guest addresses.
constexpr uint32_t BlurKind = 0x00C76FC0; // int32, whose numbers are wanted
constexpr uint32_t BlurKindDriving = 0;
constexpr uint32_t DrivingBlurStrength = 0x00C76FE8; // float, the third of the four numbers for driving

constexpr uint32_t PostProcessingAddress = 0x00104158;

// The most pixels for the small copy. Above that it is no smaller than what it was copied from.
constexpr uint32_t MostEffectScale = 3;

uint32_t
LevelFromEnvironment()
{
	const char *const text = getenv("MNC_DISTANCE");
	const uint32_t level = text != nullptr ? static_cast<uint32_t>(strtoul(text, nullptr, 10)) : DistanceAsOnPs3;
	return std::clamp(level, DistanceAsOnPs3, DistanceSharp);
}

// Made on first use, which is after the menu's settings file was read into the environment.
std::atomic<uint32_t> &
Level()
{
	static std::atomic<uint32_t> level{LevelFromEnvironment()};
	return level;
}

// mnc: EBOOT 0x00104158, virtual function 2 of mcPostProcessing: moves the blur toward the numbers wanted and
// draws the effects on top of the scene.
void
PostProcessing(ppu_context *ctx)
{
	const bool isSharp = Level().load(std::memory_order_relaxed) == DistanceSharp && vm_read32(BlurKind) == BlurKindDriving;
	if (!isSharp)
	{
		func_00104158(ctx);
		return;
	}
	const uint32_t strength = vm_read32(DrivingBlurStrength);
	vm_write32(DrivingBlurStrength, 0);
	func_00104158(ctx);
	RunQueuedTailCalls(ctx);
	vm_write32(DrivingBlurStrength, strength);
}

// Runs at the start of each frame, on the game's main thread.
void
ApplyDistance(const ppu_context *)
{
	static bool replaced = false; // only for this thread
	if (!replaced)
	{
		ppu_register_function(PostProcessingAddress, PostProcessing);
		replaced = true;
	}
	rsx_vulkan_backend_set_effect_scale(std::min(Level().load(std::memory_order_relaxed), MostEffectScale));
}

// Static initialisation runs before main(), so no frame is missed.
[[maybe_unused]] const bool added = AddFrameHook(ApplyDistance);

} // namespace

uint32_t
Distance_Get()
{
	return Level().load(std::memory_order_relaxed);
}

void
Distance_Set(const uint32_t level)
{
	Level().store(std::clamp(level, DistanceAsOnPs3, DistanceSharp), std::memory_order_relaxed);
}
