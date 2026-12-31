// mnc: the rival drivers plan as much per second as on the console, not as much per frame.
//
// What the game does. In a race every rival driver has a planner that looks for a smooth line through the
// next stretch of road. Once a frame the main thread starts an SPU job for each of them (EBOOT 0x006A7E60
// starts it, its program is at 0x00A85080) and at the start of the next frame waits for the answer (EBOOT
// 0x0016DE10). The job improves the line a little at a time: it moves one point, looks whether the line got
// better, goes on with the next point, and starts over at the end. It keeps its place and its step size
// between the runs. A run ends after 100 such steps, or earlier, after 1200, 400 or 5000 of the parts they
// are made of (three counters). On the console that is 100 steps every 1/30 s.
//
// Why that matters here. At 130 frames a second the same rule gives a driver over 400 steps every 1/30 s.
// Nobody asked for the extra work, and it is what the main thread waited for: a run takes about 5 ms, the
// frame could not get shorter than that.
//
// What this file does. It scales the four limits with the length of the frame. A frame of 1/30 s or more
// gets the whole run; one of 1/120 s a quarter of it. Per second the drivers think as much as they always
// did, in smaller portions.
//
// MNC_DRIVER_PLAN_HZ=<n> sets how many whole runs a second a driver gets (30 = the console); 0 or unset
// leaves the game's limits alone. MNC_DRIVER_PLAN_LOG=1 prints what the runs did, every LogRuns of them.
//
// How it gets called: the job was lifted with
//   spu_lifter.py ... --native-entry 0x7F20=mnc_driver_planner_begin,0x8078=mnc_driver_planner_step
// 0x7F20 is where the search loop is set up, and 0x8078 is where it decides after each step whether to go
// on. Both functions return 0: the lifted code always does its own work as well.

// The SPU runtime's header (spu_context: registers and local store).
#include <spu_context.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

extern "C"
{
	int mnc_driver_planner_begin(spu_context *);
	int mnc_driver_planner_step(spu_context *ctx);

	// ps3recomp's in-run comparison (libs/spurs/cellSpurs.c, SPURS_AB=plan) flips this while a run is
	// measured: nonzero = the game's own limits although MNC_DRIVER_PLAN_HZ is set.
	extern volatile int g_spu_driver_plan_off;

	// Start of guest memory, for the game's clock.
	extern uint8_t *vm_base;
}

namespace
{

// Registers of the lifted loop.
constexpr int RegState = 84; // local-store address of the planner's state (it goes back to main memory)
constexpr int RegInput = 85; // local-store address of what the planner looks at
constexpr int RegStepsPlus1 = 86; // steps done so far, plus one
constexpr int RegStop = 7; // at 0x8078: nonzero = the 100 steps are done
constexpr int RegLastPoint = 90; // the point the search turns round at

// Fields of the state, offsets from its start; 32-bit, big-endian.
constexpr uint32_t StatePoint = 0x14C4; // the point the next step moves
constexpr uint32_t StateStepSize = 0x14C8; // float, how far it is moved
constexpr uint32_t StateFirstPoint = 0x14D0; // the first point that may still move: the car has passed the others
constexpr uint32_t StateCounterA = 0x14D4; // the three counters, zero at the start of a run
constexpr uint32_t StateCounterB = 0x14D8;
constexpr uint32_t StateCounterC = 0x14DC;

constexpr uint32_t StateCost = 0x14C0; // float, how bad the line was at the end of the last pass; lower is better

// Fields of the input: a byte, nonzero = every run starts at the first point instead of where the last
// ended; and the car's velocity, three floats in meters a second.
constexpr uint32_t InputStartOver = 0x62C8;
constexpr uint32_t InputVelocity = 0x6260;

// The game's own limits for a run: steps, and the three counters.
constexpr float GameSteps = 100.0f;
constexpr float GameCounterA = 1200.0f;
constexpr float GameCounterB = 400.0f;
constexpr float GameCounterC = 5000.0f;

// mnc: the game's one clock object, rage::sysTimeManager (EBOOT data), as in mnc_physics_steps.cpp. Times
// are 32-bit big-endian floats in seconds.
constexpr uint32_t GameClockAddress = 0x00D07C58u;
constexpr uint32_t ClockCurrentStep = 0x04; // +0x04: the frame's time, or one step's while physics steps run
constexpr uint32_t ClockInSteps = 0x49; // +0x49: byte, nonzero while the frame is split into steps
constexpr uint32_t ClockWholeFrame = 0x50; // +0x50: the frame's time, kept here while steps run

// How many runs one line of MNC_DRIVER_PLAN_LOG covers.
constexpr uint32_t LogRuns = 500;

// The limits of the run on this thread, set at its start.
struct RunLimits
{
	uint32_t steps;
	uint32_t counterA;
	uint32_t counterB;
	uint32_t counterC;
};
thread_local RunLimits limits;

uint32_t
LoadLocal32(const spu_context *ctx, const uint32_t address)
{
	uint32_t value;
	memcpy(&value, ctx->ls + (address & 0x3FFFFu), sizeof(value));
	return __builtin_bswap32(value);
}

float
LoadLocalFloat(const spu_context *ctx, const uint32_t address)
{
	const uint32_t bits = LoadLocal32(ctx, address);
	float value;
	memcpy(&value, &bits, sizeof(value));
	return value;
}

float
ReadGuestFloat(const uint32_t address)
{
	uint32_t bits;
	memcpy(&bits, vm_base + address, sizeof(bits));
	bits = __builtin_bswap32(bits); // the game's memory is big endian
	float value;
	memcpy(&value, &bits, sizeof(value));
	return value;
}

// Reads MNC_DRIVER_PLAN_HZ: whole runs a second for each driver, 0 = the game's limits.
float
PlansPerSecond()
{
	const char *setting = getenv("MNC_DRIVER_PLAN_HZ");
	const float plansPerSecond = setting != nullptr ? strtof(setting, nullptr) : 0.0f;
	if (!(plansPerSecond > 0.0f))
	{
		return 0.0f;
	}
	fprintf(stderr, "[mnc] rival drivers: %.0f whole planning runs a second\n", static_cast<double>(plansPerSecond));
	return plansPerSecond;
}

// The part of a whole run that this frame is worth: 0 < part <= 1.
float
PartOfRun()
{
	static const float plansPerSecond = PlansPerSecond();
	if (plansPerSecond <= 0.0f || g_spu_driver_plan_off != 0)
	{
		return 1.0f;
	}

	// Asked while the physics steps run, the clock shows the time of one step and keeps the frame's elsewhere.
	const bool inSteps = vm_base[GameClockAddress + ClockInSteps] != 0;
	const float frameSeconds = ReadGuestFloat(GameClockAddress + (inSteps ? ClockWholeFrame : ClockCurrentStep));
	const float part = frameSeconds * plansPerSecond;

	// No sensible time (a paused game's 0, or a clock not running yet): a whole run, as the game would.
	return part > 0.001f && part < 1.0f ? part : 1.0f;
}

uint32_t
Scale(const float gameLimit, const float part)
{
	return static_cast<uint32_t>(std::ceil(gameLimit * part));
}

// True when MNC_DRIVER_PLAN_LOG is set to anything but 0.
bool
WantLog()
{
	const char *setting = getenv("MNC_DRIVER_PLAN_LOG");
	return setting != nullptr && strcmp(setting, "0") != 0;
}

// What the runs since the last line of the log did. Several drivers' jobs run at once.
struct RunLog
{
	std::mutex lock;
	uint32_t runs = 0;
	uint32_t steps = 0;
	uint32_t endedBySteps = 0;
	uint32_t endedByA = 0;
	uint32_t endedByB = 0;
	uint32_t endedByC = 0;
	uint32_t startOver = 0;
	uint64_t counterA = 0;
	uint64_t counterB = 0;
	uint64_t counterC = 0;
	double speed = 0.0;
	double cost = 0.0;
};
RunLog runLog;

// Adds the run that has just been told to stop, and prints the line when enough have come together.
void
LogRun(const spu_context *ctx, const uint32_t steps, const uint32_t counterA, const uint32_t counterB, const uint32_t counterC)
{
	const uint32_t state = ctx->gpr[RegState]._u32[0];
	const std::lock_guard<std::mutex> hold(runLog.lock);
	runLog.runs++;
	runLog.steps += steps;
	runLog.endedBySteps += steps >= limits.steps ? 1 : 0;
	runLog.endedByA += counterA >= limits.counterA ? 1 : 0;
	runLog.endedByB += counterB >= limits.counterB ? 1 : 0;
	runLog.endedByC += counterC >= limits.counterC ? 1 : 0;
	runLog.startOver += ctx->ls[(ctx->gpr[RegInput]._u32[0] + InputStartOver) & 0x3FFFFu] != 0 ? 1 : 0;
	runLog.counterA += counterA;
	runLog.counterB += counterB;
	runLog.counterC += counterC;
	const uint32_t velocity = ctx->gpr[RegInput]._u32[0] + InputVelocity;
	runLog.speed += std::hypot(LoadLocalFloat(ctx, velocity), LoadLocalFloat(ctx, velocity + 4), LoadLocalFloat(ctx, velocity + 8));
	runLog.cost += LoadLocalFloat(ctx, state + StateCost);
	if (runLog.runs < LogRuns)
	{
		return;
	}

	const double runs = runLog.runs;
	fprintf(stderr,
		"[mnc-plan] runs=%u steps=%.1f counters=%.0f/%.0f/%.0f ended by steps=%u counters=%u/%u/%u start_over=%u speed=%.1f cost=%.1f | "
		"last: limit=%u point=%u first=%u last=%u step_size=%.3f\n",
		runLog.runs, runLog.steps / runs, static_cast<double>(runLog.counterA) / runs, static_cast<double>(runLog.counterB) / runs,
		static_cast<double>(runLog.counterC) / runs, runLog.endedBySteps, runLog.endedByA, runLog.endedByB, runLog.endedByC, runLog.startOver,
		runLog.speed / runs, runLog.cost / runs,
		limits.steps, LoadLocal32(ctx, state + StatePoint), LoadLocal32(ctx, state + StateFirstPoint), ctx->gpr[RegLastPoint]._u32[0],
		static_cast<double>(LoadLocalFloat(ctx, state + StateStepSize)));
	runLog.runs = runLog.steps = runLog.endedBySteps = runLog.endedByA = runLog.endedByB = runLog.endedByC = runLog.startOver = 0;
	runLog.counterA = runLog.counterB = runLog.counterC = 0;
	runLog.speed = runLog.cost = 0.0;
}

} // namespace

// mnc: EBOOT 0x00A85080 (the planner's SPU program), local store 0x7F20: the search is about to start.
int
mnc_driver_planner_begin(spu_context *)
{
	const float part = PartOfRun();
	limits.steps = Scale(GameSteps, part);
	limits.counterA = Scale(GameCounterA, part);
	limits.counterB = Scale(GameCounterB, part);
	limits.counterC = Scale(GameCounterC, part);
	return 0;
}

// mnc: the same program, local store 0x8078: a step is done. The lifted code looks at a register whether the
// 100 steps are over, then at the counters; the register is ours to set when our limits come first.
int
mnc_driver_planner_step(spu_context *ctx)
{
	static const bool logging = WantLog();

	const uint32_t state = ctx->gpr[RegState]._u32[0];
	const uint32_t steps = ctx->gpr[RegStepsPlus1]._u32[0] - 1;
	const uint32_t counterA = LoadLocal32(ctx, state + StateCounterA);
	const uint32_t counterB = LoadLocal32(ctx, state + StateCounterB);
	const uint32_t counterC = LoadLocal32(ctx, state + StateCounterC);
	if (steps < limits.steps && counterA < limits.counterA && counterB < limits.counterB && counterC < limits.counterC)
	{
		return 0;
	}
	ctx->gpr[RegStop]._u32[0] = 0xFFFFFFFFu;
	if (logging)
	{
		LogRun(ctx, steps, counterA, counterB, counterC);
	}
	return 0;
}
