// mnc: keeps the steering working in online races at high frame rates.
//
// What the game does. The wheels do not jump to where the stick points: once a frame, the steering goes a step towards
// it, as large as the time of the frame allows (EBOOT 0x00189DC8). In an online race, the steering is then packed into a
// byte for the other players, as whole 127ths with the rest cut off (0x0018AC98). The player's own car gets the cut
// value too, so that it drives with the same number that the others have, and the next frame's step starts from there.
//
// Why that matters here. On the console, a step is many 127ths and the lost rest does not matter. At 240 frames a second
// a step is so small that most of it or all of it is cut off, each time: the car hardly steers any more.
//
// What this file does. It remembers the steering as it was before the cut, and the next step starts from that. What the
// car drives with and what the others get stays the cut value. Outside of online races nothing is cut, and nothing changes.
//
// How it gets called: the linker's --wrap option (mnc_online_steering.cmake) sends every call to the lifted function to
// ours, the function table's entry included. Ours calls the lifted one.

#include "mnc_lifted_calls.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

// Goes a step from the steering of the frame before towards the wanted one. r3 = the player's input object, f1 = the
// wanted steering, then the new one. The caller stores the new one in the input object.
void StepSteering(ppu_context *ctx) __asm__("__wrap__Z13func_00189DC8P11ppu_context");
void LiftedStepSteering(ppu_context *ctx) __asm__("__real__Z13func_00189DC8P11ppu_context");

namespace
{

// The player's input object: the steering, a float from -1 (left) to 1 (right).
constexpr uint32_t InputSteering = 0x18;

// The byte for the other players counts in these.
constexpr float PackedStep = 1.0f / 127.0f;

// More than the game's single precision can be off by, and far less than a packed step.
constexpr float Tolerance = 1.0e-5f;

// Whether cut can be exact with the end cut off, which is always done towards zero.
bool
IsCutFrom(float cut, float exact)
{
	const float lost = std::fabs(exact) - std::fabs(cut);
	return cut * exact >= 0.0f && lost > -Tolerance && lost < PackedStep + Tolerance;
}

} // namespace

// mnc: EBOOT 0x00189DC8, once a frame for the player who holds the pad.
// mnc: guess, it only runs on the game's main thread, so nothing here is locked.
void
StepSteering(ppu_context *ctx)
{
	static uint32_t lastInput = 0; // the input object of the last call
	static float exact = 0.0f; // the steering this call gave, before anything was cut off

	const uint32_t input = static_cast<uint32_t>(ctx->gpr[3]);
	const uint32_t bits = vm_read32(input + InputSteering);
	float steering;
	memcpy(&steering, &bits, sizeof(steering));

	// If it is something else than what is left of ours, the game has set it anew, for example at the start of a race.
	if (input == lastInput && steering != exact && IsCutFrom(steering, exact))
	{
		uint32_t exactBits;
		memcpy(&exactBits, &exact, sizeof(exactBits));
		vm_write32(input + InputSteering, exactBits);
	}

	LiftedStepSteering(ctx);
	RunQueuedTailCalls(ctx);

	lastInput = input;
	// The caller limits it in the same way before it stores it.
	exact = std::clamp(static_cast<float>(ctx->fpr[1]), -1.0f, 1.0f);
}
