// mnc: keeps the clock of a race right at high frame rates.
//
// What the game does. The race itself counts how long it has been going, in whole milliseconds. That is the time on the
// screen, in the results and on the leaderboards. Once a frame the game turns the length of the frame into whole
// milliseconds, adds them, and drops what is left of a millisecond (EBOOT 0x002268F0).
//
// Why that matters here. On the console, a frame is 33.37 ms and counts as 33: the clock runs 1% slow. Measured in races
// against a watch: 4% slow at 60 frames a second, 7% at 120. So the faster the machine, the better the time for the same
// drive, and online the players' times cannot be compared.
//
// What this file does. It adds up what was dropped, and once that makes a millisecond, the clock gets it too. The timers of
// the scripts have the same fault and their own cure, mnc_script_timers.cpp.
//
// How it gets called: the linker's --wrap option (mnc_race_clock.cmake) sends every call to the lifted function to ours,
// the function table's entry included. Ours calls the lifted one.

// The lifted code's own header (ppu_context and guest memory access), from the build's RECOMP_DIR.
#include <ppu_recomp.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <initializer_list>

// Moves the clock of a race on by one frame. r3 = the race object.
void UpdateRaceClock(ppu_context *ctx) __asm__("__wrap__Z13func_002268F0P11ppu_context");
void LiftedUpdateRaceClock(ppu_context *ctx) __asm__("__real__Z13func_002268F0P11ppu_context");

namespace
{

// Fields of the race object, in milliseconds: how long it has been going (below zero in the countdown), and what the last
// frame added to that.
constexpr uint32_t RaceTime = 0xEA4;
constexpr uint32_t RaceLastStep = 0xEB8;

// The game's clock has the length of the frame twice, as a float in seconds. The race takes one or the other: in the
// countdown and online the one that knows no slow motion, otherwise the one with it.
// mnc: guess, that this is the difference between the two.
constexpr uint32_t GameClock = 0x00D07C58;
constexpr uint32_t StepWithSlowMotion = GameClock + 0x04;
constexpr uint32_t StepWithoutSlowMotion = GameClock + 0x64;

// The part of a millisecond that the game has dropped, when it made this whole number out of the frame's length.
float
DroppedPart(const uint32_t counted)
{
	for (const uint32_t source : {StepWithoutSlowMotion, StepWithSlowMotion})
	{
		const uint32_t bits = vm_read32(source);
		float step;
		memcpy(&step, &bits, sizeof(step));
		// In single precision, as the game does it, so that the same part is cut off.
		const float milliseconds = step * 1000.0f;
		const float whole = std::trunc(milliseconds);
		if (whole >= 0.0f && whole == static_cast<float>(counted))
		{
			return milliseconds - whole;
		}
	}
	return 0.0f;
}

} // namespace

// mnc: EBOOT 0x002268F0, once a frame for the race that is on. The original adds the frame's whole milliseconds to its time,
// unless its clock stands still or the game is paused, and leaves their number in the race object.
// mnc: guess, only the game's main thread comes here, so nothing is locked.
void
UpdateRaceClock(ppu_context *ctx)
{
	constexpr uint32_t NotCounted = 0xFFFFFFFF; // no frame is that long
	static uint32_t lastRace = 0;
	static uint32_t lastTime = 0;
	static double dropped = 0.0; // what the clock has not got yet, below 1

	const uint32_t race = static_cast<uint32_t>(ctx->gpr[3]);
	const uint32_t stepBefore = vm_read32(race + RaceLastStep);
	if (race != lastRace || vm_read32(race + RaceTime) != lastTime)
	{
		dropped = 0.0; // another race, or somebody has set the clock
	}
	vm_write32(race + RaceLastStep, NotCounted);
	LiftedUpdateRaceClock(ctx);
	const uint32_t counted = vm_read32(race + RaceLastStep);
	if (counted == NotCounted)
	{
		vm_write32(race + RaceLastStep, stepBefore);
	}
	else
	{
		dropped += static_cast<double>(DroppedPart(counted));
		const uint32_t owed = static_cast<uint32_t>(dropped);
		dropped -= owed;
		vm_write32(race + RaceLastStep, counted + owed);
		vm_write32(race + RaceTime, vm_read32(race + RaceTime) + owed);
	}
	lastRace = race;
	lastTime = vm_read32(race + RaceTime);
}
