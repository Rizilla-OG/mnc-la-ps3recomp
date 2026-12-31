// mnc: the collision tasks take one pair of bodies at a time.
//
// What the game does. In every step of the physics the main thread makes a list of pairs, two bodies that are
// near each other, and up to six SPU tasks work them off. Each task takes two pairs from the list at a time (the
// program's rounding up to four is left out, see mnc_spu_tasks.cpp). The main thread waits until the list is done.
//
// Why that is slow here. There are only 6 to 14 pairs in a step, and most of them are quickly done. The few that are
// a car against the mesh of the road take up nearly all of the time. When one task gets two of
// those, the others are long done and the main thread waits for that one.
//
// What we do. A task takes one pair at a time. It goes to the list more often, which costs little next to a pair.
//
// MNC_COLLISION_BATCH=<n> sets another number, 2 is the game's own.
//
// How it gets called: the linker's --wrap option (mnc_collision_tasks.cmake) sends every call to the lifted function
// below to ours.

#include "mnc_lifted_calls.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>

// Starts the step's tasks.
void StartCollisionTasks(ppu_context *ctx) __asm__("__wrap__Z13func_0061BBB8P11ppu_context");
void LiftedStartCollisionTasks(ppu_context *ctx) __asm__("__real__Z13func_0061BBB8P11ppu_context");

namespace
{

// How many pairs a task takes at a time: a word in the settings of the collision work, in the game's data.
constexpr uint32_t PairsAtATime = 0x00B9EE34u + 8;

uint32_t
WantedPairs()
{
	const char *const setting = getenv("MNC_COLLISION_BATCH");
	return setting != nullptr ? static_cast<uint32_t>(std::clamp(atoi(setting), 1, 8)) : 1;
}

} // namespace

// mnc: EBOOT 0x0061BBB8, starts the collision tasks of one step.
void
StartCollisionTasks(ppu_context *ctx)
{
	static const uint32_t wanted = WantedPairs();
	vm_write32(PairsAtATime, wanted);
	LiftedStartCollisionTasks(ctx);
}
