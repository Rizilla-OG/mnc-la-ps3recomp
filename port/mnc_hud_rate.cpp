// mnc: runs the scripts of the HUD at the speed they were made for, not once for each frame.
//
// What the game does. The HUD (speedometer, map frame, position, lap times, countdown) and the menus are Flash
// movies. Each frame, the game asks its Flash player to update every movie, with the time that has passed and a
// wish to take a step at once (EBOOT 0x002D02E8). So a movie takes one step for each frame. On the console,
// that is 30 a second, and most movies are made for that.
//
// Why that matters here. At 180 frames a second everything a script moves by a bit for each step moves six times as
// fast: the 3 of the countdown before a race faded in too early. The scripts also take 8% of the main thread's
// time, which sets the frame rate.
//
// What this file does. It lets the movies take a step in only so many frames a second. In the others they get
// no wish for a step and no time, so their own clocks do not start one either. They are drawn each frame as before.
//
// One value needs care. The countdown does not count steps: in each, it adds the time of the frame, which
// the game puts into the movie's variable countdownUpdate every frame. With steps left out, their time would
// be lost, and 3, 2, 1 take three times as long. So the variable gets the time since the last step.
//
// MNC_HUD_HZ=<n> gives the first value: 30 (also when unset) = as the console, 0 = a step for each frame, others
// = so many steps a second. Above 30, what goes by steps is too fast again.
//
// How it gets called: the linker's --wrap option (mnc_hud_rate.cmake) sends every call to the two lifted functions
// to ours, which call the lifted ones.

#include "mnc_hud_rate.h"

#include "mnc_frame_hooks.h"

// The lifted code's own header (ppu_context and guest memory access), from the build's RECOMP_DIR.
#include <ppu_recomp.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>

// ps3recomp's in-run comparison (libs/spurs/cellSpurs.c, SPURS_AB=pace) flips this while a run is
// measured: nonzero = a step for each frame.
extern "C" volatile int g_ppu_paced_updates_off;

// Updates one movie. f1 = seconds, r3 = the movie's helper object, r5 = nonzero: take a step at once.
void UpdateMovie(ppu_context *ctx) __asm__("__wrap__Z13func_002D02E8P11ppu_context");
void LiftedUpdateMovie(ppu_context *ctx) __asm__("__real__Z13func_002D02E8P11ppu_context");

// Sets a number in a movie. f1 = the number, r3 = the movie, r4 = the variable's name.
void SetMovieNumber(ppu_context *ctx) __asm__("__wrap__Z13func_005C2E90P11ppu_context");
void LiftedSetMovieNumber(ppu_context *ctx) __asm__("__real__Z13func_005C2E90P11ppu_context");

namespace
{

// Where the game's file has the name "countdownUpdate". It passes this address itself.
constexpr uint32_t CountdownUpdateName = 0x009F72A0u;

using Clock = std::chrono::steady_clock;

// The rate, from the environment at first. Made on first use, which is after the menu's settings file was read into
// the environment.
std::atomic<uint32_t> &
Rate()
{
	static std::atomic<uint32_t> rate{[]()
		{
			const char *const text = getenv("MNC_HUD_HZ");
			return text != nullptr && *text != '\0' ? static_cast<uint32_t>(strtoul(text, nullptr, 10)) : HudRateOriginal;
		}()};
	return rate;
}

// Only the game's main thread uses these two.
bool stepsInThisFrame = true;
double secondsSinceStep = 0.0; // as the countdown gets them: none while the game is paused

// Decides whether the movies take a step in this frame. Runs at its start, on the game's main thread.
void
PaceHud(const ppu_context *)
{
	const uint32_t rate = g_ppu_paced_updates_off != 0 ? HudRateEveryFrame : Rate().load(std::memory_order_relaxed);
	if (rate == HudRateEveryFrame)
	{
		stepsInThisFrame = true;
		return;
	}
	static Clock::time_point due;
	const Clock::time_point now = Clock::now();
	const Clock::duration gap = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / rate));
	// A little early will do. At as many frames a second as steps, a frame that comes a moment too soon would
	// go without, and the next step would be a whole frame late.
	stepsInThisFrame = now + gap / 4 >= due;
	if (stepsInThisFrame)
	{
		// One gap after this one was due, not after it came: frames do not fit the gap. After a
		// pause there is nothing to catch up on.
		due = due + gap > now ? due + gap : now + gap;
	}
}

// Static initialisation runs before main(), so no frame is missed.
[[maybe_unused]] const bool added = AddFrameHook(PaceHud);

} // namespace

// mnc: EBOOT 0x002D02E8, once a frame for every movie that is on. The original adds the time to the movie's clock and
// takes the steps that are due, or exactly one when r5 is set, which the game always does.
void
UpdateMovie(ppu_context *ctx)
{
	if (!stepsInThisFrame)
	{
		ctx->gpr[5] = 0;
		ctx->fpr[1] = 0.0;
	}
	LiftedUpdateMovie(ctx);
}

// mnc: EBOOT 0x005C2E90. The game sets countdownUpdate once a frame (EBOOT 0x002B1BE0), just before it updates the HUD.
void
SetMovieNumber(ppu_context *ctx)
{
	if (static_cast<uint32_t>(ctx->gpr[4]) == CountdownUpdateName)
	{
		secondsSinceStep += ctx->fpr[1];
		ctx->fpr[1] = secondsSinceStep;
		if (stepsInThisFrame)
		{
			secondsSinceStep = 0.0;
		}
	}
	LiftedSetMovieNumber(ctx);
}

uint32_t
HudRate_Get()
{
	return Rate().load(std::memory_order_relaxed);
}

void
HudRate_Set(const uint32_t stepsPerSecond)
{
	Rate().store(stepsPerSecond, std::memory_order_relaxed);
}
