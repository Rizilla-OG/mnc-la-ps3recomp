// mnc: a repair takes the scratches off a car's paint too, not only the dents out of its metal.
//
// What the game does. Each car near the player has a small picture of its damage, dents in one colour channel and
// scratches in another. There are two ways to reset it. The full one clears both channels. The quick one, which a car gets when it
// is repaired after a race, clears the dents only: the damage meter is full again, and the paint stays scratched.
// The player's car, team mates and rivals all go this way.
//
// What we do. The quick reset of the picture does what the full one does. Everything else about the repair stays
// as it is, also that now and then a part (a bumper, a door) comes out of it still broken.
//
// MNC_FULL_REPAIR=0 leaves the scratches on, as the original game does.
//
// How it gets called: the linker's --wrap option (mnc_full_repair.cmake) sends every call to the lifted function
// below to ours.

#include "mnc_lifted_calls.h"

#include <cstdlib>
#include <cstring>

// Asks for the quick reset, done when the picture is drawn the next time.
void AskForQuickReset(ppu_context *ctx) __asm__("__wrap__Z13func_000F4548P11ppu_context");
void LiftedAskForQuickReset(ppu_context *ctx) __asm__("__real__Z13func_000F4548P11ppu_context");
// mnc: EBOOT 0x000F4558, asks for the full one. r3 = the object of the car's damage picture (mcVertDamageTexture).
void func_000F4558(ppu_context *ctx);

static bool
IsFullRepairOn()
{
	const char *const setting = getenv("MNC_FULL_REPAIR");
	return setting == nullptr || strcmp(setting, "0") != 0;
}

// mnc: EBOOT 0x000F4548, asks for the quick reset. r3 = the object of the car's damage picture (mcVertDamageTexture).
void
AskForQuickReset(ppu_context *ctx)
{
	static const bool isFullRepairOn = IsFullRepairOn();
	if (isFullRepairOn)
	{
		func_000F4558(ctx);
	}
	else
	{
		LiftedAskForQuickReset(ctx);
	}
}
