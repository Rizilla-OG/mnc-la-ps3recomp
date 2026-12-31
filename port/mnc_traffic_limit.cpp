// mnc: more traffic cars at once than on the console.
//
// What the game does. It makes all the cars that traffic can have when a level starts, 98 of them, and puts them in
// a list of free ones. A car on the street is one from that list, and goes back to it when the player is far away.
// With the list empty, no road gets another car, however many it wants (mnc_world_options.h). Pedestrians and a
// second kind of car, 50 of them, have lists of their own, which stay as they are.
//
// What we do. After the game has made its 98 we make up to 200 in the same way: the game's memory, its
// constructor, its preparation, its list. When a level ends, ours are taken down after the game's own. How
// many of them may be on the street is counted when one is taken from the list, so the player can change that at any
// time. Fewer than there are on the street does not take any away; they go when the game lets them go.
//
// The game has 128 drivers for the cars that go along a road, and the second kind of car, which other racers and the
// police follow through the city, takes its drivers from the same ones. One that finds no driver left is never given
// back, and who asked for it jumps along the road instead of driving. So 30 drivers are kept for that kind, and as long
// as the game has no more of them, a number above the console's 98 brings no more cars. The menu does not offer it for
// that reason.
//
// Every car costs time in each frame, so at first the number is the console's.
//
// MNC_MAX_CARS=<n> gives the first value. MNC_MAX_CARS_LOG=1 prints how many are in use, every few seconds.
//
// How it gets called: the linker's --wrap option (mnc_traffic_limit.cmake) sends every call to the lifted
// functions below to ours.

#include "mnc_traffic_limit.h"

#include "mnc_lifted_calls.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

// Makes the lists of cars and pedestrians for a level: r3 = the traffic.
void MakeAmbientLists(ppu_context *ctx) __asm__("__wrap__Z13func_0033A610P11ppu_context");
void LiftedMakeAmbientLists(ppu_context *ctx) __asm__("__real__Z13func_0033A610P11ppu_context");

// Takes them down again: r3 = the traffic.
void FreeAmbientLists(ppu_context *ctx) __asm__("__wrap__Z13func_0033BF00P11ppu_context");
void LiftedFreeAmbientLists(ppu_context *ctx) __asm__("__real__Z13func_0033BF00P11ppu_context");

// Takes one from a list: r3 = the traffic, r4 = nonzero for a pedestrian, r5 = which kind of car. Gives it in r3, or 0.
void TakeAmbient(ppu_context *ctx) __asm__("__wrap__Z13func_003384B0P11ppu_context");
void LiftedTakeAmbient(ppu_context *ctx) __asm__("__real__Z13func_003384B0P11ppu_context");

// Prepares a car that was just made: r3 = the car, r4 = what the game wants of it, r5 = nonzero for the second kind, r6 = the
// most bones a car has.
void PrepareCar(ppu_context *ctx) __asm__("__wrap__Z13func_00363BF8P11ppu_context");
void LiftedPrepareCar(ppu_context *ctx) __asm__("__real__Z13func_00363BF8P11ppu_context");

namespace
{

// Offsets in bytes.
constexpr uint32_t TrafficLists = 0xC; // the traffic's pointer to its lists; the one for cars comes first
constexpr uint32_t ListFreeCount = 0x10;
constexpr uint32_t ListActiveCount = 0x14; // on the street
constexpr uint32_t ListLeavingCount = 0x28; // taken off it, free again soon
constexpr uint32_t ListNewCount = 0x2C; // just taken from the list, on the street a moment later
constexpr uint32_t ListSize = 0x34; // from one list to the next
constexpr uint32_t LeadCarList = 1; // number of the list with the second kind of car

// The traffic's pointer to its lists of drivers, built like those of the cars. The first one is for cars that go along a
// road: the traffic's own and the second kind.
constexpr uint32_t TrafficDrivers = 0x212C;
constexpr uint32_t CarListNode = 4; // where in a car the list's links are

constexpr uint32_t CarSize = 3600;

// The game puts the number of things in front of an array of them.
constexpr uint32_t ArrayHead = 0x10;
constexpr uint32_t ArrayCount = 0xC;

// What the game hands to the preparation lies on its stack: 40 bytes, by the room there is for it.
constexpr uint32_t WishesSize = 40;

// A stack frame of ours, with room for the saved registers of what we call.
constexpr uint32_t FrameSize = 0x200;
constexpr uint32_t FrameWishes = 0x100;

struct Preparation
{
	bool wanted; // while the game makes its lists
	bool seen;
	std::array<uint8_t, WishesSize> wishes; // as in guest memory
	uint64_t mostBones;
};

// Only for the thread that starts and ends levels.
Preparation preparation{};
uint32_t ourCars = 0; // guest address of our array, 0 = there is none

std::atomic<uint32_t> &
Limit()
{
	// Made on first use. That is after the menu's settings file was read into the environment.
	static std::atomic<uint32_t> limit{[]()
		{
			const char *const text = getenv("MNC_MAX_CARS");
			const uint32_t asked = text != nullptr ? static_cast<uint32_t>(strtoul(text, nullptr, 10)) : 0;
			return asked != 0 ? std::min(asked, TrafficLimitMost) : TrafficLimitOriginal;
		}()};
	return limit;
}

// Calls a lifted function with up to four values and gives its result.
uint32_t
Call(const ppu_context &from, void (*function)(ppu_context *), const std::array<uint64_t, 4> &values)
{
	ppu_context registers = from;
	std::copy(values.begin(), values.end(), registers.gpr + 3);
	function(&registers);
	RunQueuedTailCalls(&registers);
	return static_cast<uint32_t>(registers.gpr[3]);
}

// Makes our cars and adds them to the game's list. traffic: guest address.
// mnc: EBOOT 0x000106C0 gives memory, 0x003650A8 is a car's constructor, 0x003382D0 adds to the end of a list.
void
MakeOurCars(const ppu_context &ctx, const uint32_t traffic)
{
	constexpr uint32_t Count = TrafficLimitMost - TrafficLimitOriginal;
	const uint32_t list = vm_read32(traffic + TrafficLists);
	const uint32_t memory = Call(ctx, func_000106C0, {ArrayHead + Count * CarSize});
	if (list == 0 || memory == 0)
	{
		return;
	}
	vm_write32(memory + ArrayCount, Count);
	ourCars = memory + ArrayHead;

	ppu_context below = ctx;
	below.gpr[1] -= FrameSize;
	const uint32_t stack = static_cast<uint32_t>(below.gpr[1]);
	vm_write64(stack, ctx.gpr[1]);
	const uint32_t wishes = stack + FrameWishes;
	for (uint32_t i = 0; i < Count; i++)
	{
		const uint32_t car = ourCars + i * CarSize;
		Call(below, func_003650A8, {car});
		std::copy(preparation.wishes.begin(), preparation.wishes.end(), vm_base + wishes);
		Call(below, LiftedPrepareCar, {car, wishes, 0, preparation.mostBones});
		Call(below, func_003382D0, {list, car + CarListNode});
	}
	vm_write32(list + ListFreeCount, vm_read32(list + ListFreeCount) + Count);
}

// How many cars of a list are not free.
uint32_t
CarsInUse(const uint32_t list)
{
	return vm_read32(list + ListActiveCount) + vm_read32(list + ListLeavingCount) + vm_read32(list + ListNewCount);
}

// Is there a driver for one more car of the traffic? The game has 128, which is 30 more than its own number of traffic cars.
// Those 30 are for the cars of the second kind, which lead the rival racers and the police through the city. One of
// them without a driver is never given back by the game, and a racer without a lead car jumps from one place of
// its way to the next.
bool
HasDriverToSpare(const uint32_t traffic)
{
	const uint32_t drivers = vm_read32(traffic + TrafficDrivers);
	if (drivers == 0)
	{
		return true;
	}
	const uint32_t leadCarsInUse = CarsInUse(vm_read32(traffic + TrafficLists) + LeadCarList * ListSize);
	const uint32_t free = vm_read32(drivers + ListFreeCount);
	const uint32_t forLeadCars = CarsInUse(drivers) + free - std::min(CarsInUse(drivers) + free, TrafficLimitOriginal);
	return free > forLeadCars - std::min(forLeadCars, leadCarsInUse);
}

// MNC_MAX_CARS_LOG=1: how many of the list are in use and free. Runs on the game's main thread.
void
LogUse(const uint32_t traffic, const uint32_t list)
{
	using Clock = std::chrono::steady_clock;
	static const bool wanted = getenv("MNC_MAX_CARS_LOG") != nullptr;
	static Clock::time_point due;
	if (!wanted || Clock::now() < due)
	{
		return;
	}
	due = Clock::now() + std::chrono::seconds(5);
	const uint32_t drivers = vm_read32(traffic + TrafficDrivers);
	fprintf(stderr, "[traffic limit] %u cars in use, %u free, at most %u; %u lead cars in use, %u free; drivers in use/free %u/%u %u/%u %u/%u\n", CarsInUse(list),
		vm_read32(list + ListFreeCount), Limit().load(std::memory_order_relaxed), CarsInUse(list + LeadCarList * ListSize),
		vm_read32(list + LeadCarList * ListSize + ListFreeCount), CarsInUse(drivers), vm_read32(drivers + ListFreeCount),
		CarsInUse(drivers + ListSize), vm_read32(drivers + ListSize + ListFreeCount), CarsInUse(drivers + 2 * ListSize), vm_read32(drivers + 2 * ListSize + ListFreeCount));
}

} // namespace

// mnc: EBOOT 0x0033A610, once for each level.
void
MakeAmbientLists(ppu_context *ctx)
{
	const uint32_t traffic = static_cast<uint32_t>(ctx->gpr[3]);
	const ppu_context before = *ctx;
	preparation = Preparation{};
	preparation.wanted = true;
	LiftedMakeAmbientLists(ctx);
	RunQueuedTailCalls(ctx);
	preparation.wanted = false;
	// None of the first kind: the game was told to go without traffic.
	if (preparation.seen)
	{
		MakeOurCars(before, traffic);
	}
}

// mnc: EBOOT 0x0033BF00, at the end of a level. It empties the lists first, so nothing points to our cars then.
// 0x00363D30 is a car's destructor, 0x00010748 gives memory back.
void
FreeAmbientLists(ppu_context *ctx)
{
	const ppu_context before = *ctx;
	LiftedFreeAmbientLists(ctx);
	if (ourCars == 0)
	{
		return;
	}
	RunQueuedTailCalls(ctx);
	for (uint32_t left = vm_read32(ourCars - ArrayHead + ArrayCount); left > 0; left--)
	{
		Call(before, func_00363D30, {ourCars + (left - 1) * CarSize});
	}
	Call(before, func_00010748, {ourCars - ArrayHead});
	ourCars = 0;
}

// mnc: EBOOT 0x003384B0. Whoever asks takes 0 for an answer: it is what an empty list gives.
void
TakeAmbient(ppu_context *ctx)
{
	const uint32_t traffic = static_cast<uint32_t>(ctx->gpr[3]);
	const uint32_t list = vm_read32(traffic + TrafficLists);
	const bool fromCars = ctx->gpr[4] == 0 && (ctx->gpr[5] & 0xFF) == 0;
	if (list != 0 && fromCars)
	{
		LogUse(traffic, list);
		if (CarsInUse(list) >= Limit().load(std::memory_order_relaxed) || !HasDriverToSpare(traffic))
		{
			ctx->gpr[3] = 0;
			return;
		}
	}
	LiftedTakeAmbient(ctx);
}

// mnc: EBOOT 0x00363BF8, virtual function 4 of mcAmbientCar.
void
PrepareCar(ppu_context *ctx)
{
	if (preparation.wanted && !preparation.seen && ctx->gpr[5] == 0)
	{
		const uint8_t *const wishes = vm_base + static_cast<uint32_t>(ctx->gpr[4]);
		std::copy(wishes, wishes + WishesSize, preparation.wishes.begin());
		preparation.mostBones = ctx->gpr[6];
		preparation.seen = true;
	}
	LiftedPrepareCar(ctx);
}

uint32_t
TrafficLimit_Get()
{
	return Limit().load(std::memory_order_relaxed);
}

void
TrafficLimit_Set(const uint32_t cars)
{
	Limit().store(std::clamp(cars, 1u, TrafficLimitMost), std::memory_order_relaxed);
}
