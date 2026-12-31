// mnc: a button held in a menu repeats after the same time as on the console, at any frame rate.
//
// What the game does. The menus' input handler looks at 24 buttons once a frame. A button that goes
// down moves the menu at once. While it stays down the handler counts frames: after 7 of them the menu
// moves again, and from then on after every 6. At the console's 30 frames a second that is 233 and
// 200 milliseconds.
//
// Why that matters here. At 144 frames a second 7 frames are over in 49 milliseconds. Nobody lets go of
// a button that fast, so one press moved the menu two or three steps.
//
// What this file does. It lets the handler count ticks of 1/30 second of real time instead of frames.
// In a frame in which no tick has passed, a button that stays down is not counted: its count is put back
// after the handler has added one, and a button that would repeat in this frame gets a count past its
// limit for that time. Presses and releases are not held back: the handler sees them in every frame, and
// the counts that it sets for them stay.
//
// MNC_MENU_REPEAT=frames gives the game's own counting back.
//
// How it gets called: the linker's --wrap option (mnc_menu_repeat.cmake) sends every call to the lifted
// update, the function table's entry included, to MenuInputUpdate below.

// The lifted code's own header (ppu_context and guest memory access), from the build's RECOMP_DIR.
#include <ppu_recomp.h>

#include "mnc_lifted_calls.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>

// The names the linker's --wrap option gives the two sides: calls to the lifted function land in ours,
// and the second name is the lifted function itself.
void MenuInputUpdate(ppu_context *ctx) __asm__("__wrap__Z13func_00280910P11ppu_context");
void LiftedMenuInputUpdate(ppu_context *ctx) __asm__("__real__Z13func_00280910P11ppu_context");

namespace
{

// The handler's buttons, and the guest addresses of two bytes for each: the frames that it has been down
// since it last moved the menu, and how many of them it takes to move it again.
constexpr uint32_t ButtonCount = 24;
constexpr uint32_t ButtonTable = 0x00C92880;
constexpr uint32_t FramesToRepeat = ButtonTable + 0x120;
constexpr uint32_t HeldFrames = ButtonTable + 0x138;

// The console's frame, in nanoseconds.
constexpr int64_t TickNs = 1000000000 / 30;

int64_t
NowNs()
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
}

// Says whether 1/30 second has passed since the last call that returned true. Late calls do not add up
// to an error: the next tick is due one tick after the last one was, not after it was noticed. After a
// longer break (no menu, a loading screen) the count starts over.
bool
TickHasPassed()
{
	static int64_t nextTickNs;
	const int64_t nowNs = NowNs();
	if (nowNs < nextTickNs)
	{
		return false;
	}
	nextTickNs += TickNs;
	if (nextTickNs <= nowNs)
	{
		nextTickNs = nowNs + TickNs;
	}
	return true;
}

// True unless MNC_MENU_REPEAT=frames asks for the game's own counting.
bool
RepeatsInRealTime()
{
	const char *setting = getenv("MNC_MENU_REPEAT");
	return setting == nullptr || strcmp(setting, "frames") != 0;
}

} // namespace

// mnc: EBOOT 0x00280910, update of FlashNavigator's input handler, once a frame on the main thread:
// r3 is the guest address of the handler. Sends the menus' button events.
void
MenuInputUpdate(ppu_context *ctx)
{
	static const bool inRealTime = RepeatsInRealTime();
	if (!inRealTime || TickHasPassed())
	{
		LiftedMenuInputUpdate(ctx);
		return;
	}

	uint8_t *const heldFrames = vm_base + HeldFrames;
	const uint8_t *const framesToRepeat = vm_base + FramesToRepeat;
	uint8_t before[ButtonCount];
	uint8_t shown[ButtonCount];
	memcpy(before, heldFrames, sizeof(before));
	for (uint32_t button = 0; button < ButtonCount; button++)
	{
		if (heldFrames[button] + 1 == framesToRepeat[button])
		{
			heldFrames[button] = framesToRepeat[button];
		}
		shown[button] = heldFrames[button];
	}
	LiftedMenuInputUpdate(ctx);
	RunQueuedTailCalls(ctx);
	for (uint32_t button = 0; button < ButtonCount; button++)
	{
		// Anything else was set by the handler: the button went down or up in this frame.
		if (heldFrames[button] == shown[button] || heldFrames[button] == shown[button] + 1)
		{
			heldFrames[button] = before[button];
		}
	}
}
