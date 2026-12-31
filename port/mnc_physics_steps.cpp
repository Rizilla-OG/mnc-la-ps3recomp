// mnc: fewer physics steps for short frames, opt-in.
//
// What the game does. The main loop (EBOOT 0x0014E840) moves cars and loose objects in small steps: it
// asks the game state how many steps this frame gets, splits the frame's time evenly between them, and
// runs the physics (collisions included) once for each. After them comes one more pass for the work
// that is done once a frame. The answer is always two. On the console a frame is 1/30 s, so one step is
// 1/60 s. Above 30 frames a second the steps only get shorter: at 105 fps the physics runs 210 times a
// second, and the main thread spends about a quarter of the frame on it.
//
// What this file does. It answers the question instead of the game: one step when the whole frame is
// no longer than a set limit, the game's own number otherwise. The game copes with one step by design:
// one of its start options asks for exactly that. In network races it adds a step whenever one would
// be longer than 20 ms, which makes 20 ms the natural limit here too. At 60 fps one step is as long as
// it always was on the console.
//
// MNC_PHYSICS_STEP_MS=<ms> turns it on and sets the limit: the longest frame, in milliseconds, that gets
// one step. Unset or 0 leaves the game's two steps. It only makes sense with MNC_GAME_CLOCK=real
// (mnc_game_clock.cpp): the game's own fixed frames of 33 ms are all longer than the limit.
// MNC_PHYSICS_STEP_LOG=1 prints every 1000 frames how many of them got one step.
//
// How it gets called: the linker's --wrap option (mnc_physics_steps.cmake) sends every call to the
// lifted function, the function table's entry included, to StepsPerFrame below.

// The lifted code's own header (ppu_context and guest memory access), from the build's RECOMP_DIR.
#include <ppu_recomp.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// The names the linker's --wrap option gives the two sides: calls to the lifted function land in the
// first, and the second is the lifted function itself. r3 is the object asked, and the answer.
void StepsPerFrame(ppu_context *ctx) __asm__("__wrap__Z13func_00152FB8P11ppu_context");
void LiftedStepsPerFrame(ppu_context *ctx) __asm__("__real__Z13func_00152FB8P11ppu_context");

// ps3recomp's in-run comparison (libs/spurs/cellSpurs.c, SPURS_AB=pstep) flips this while a run is
// measured: nonzero = the game's own number of steps although MNC_PHYSICS_STEP_MS is set.
extern "C" volatile int g_ppu_physics_steps_off;

namespace
{

// mnc: where the EBOOT keeps the pointer to the game state that the main loop asks (its data).
constexpr uint32_t GameStatePointer = 0x00E4ACF0u;

// mnc: the game's one clock object, rage::sysTimeManager (EBOOT data), and the fields used here,
// offsets from its start. Times are 32-bit big-endian floats in seconds, after the time scale.
constexpr uint32_t GameClockAddress = 0x00D07C58u;
constexpr uint32_t ClockCurrentStep = 0x04; // +0x04: the frame's time, or one step's while steps run
constexpr uint32_t ClockInSteps = 0x49; // +0x49: byte, nonzero while the frame is split into steps
constexpr uint32_t ClockWholeFrame = 0x50; // +0x50: the frame's time, kept here while steps run

// How many frames one line of MNC_PHYSICS_STEP_LOG covers.
constexpr uint32_t LogFrames = 1000;

// Reads a 32-bit big-endian float from guest memory.
float
ReadGuestFloat(uint32_t address)
{
	const uint32_t bits = vm_read32(address);
	float value;
	memcpy(&value, &bits, sizeof(value));
	return value;
}

// Reads MNC_PHYSICS_STEP_MS. Returns the longest frame that gets one step, in seconds; 0 = none does.
float
LongestSingleStep()
{
	const char *setting = getenv("MNC_PHYSICS_STEP_MS");
	const float milliseconds = setting != nullptr ? strtof(setting, nullptr) : 0.0f;
	if (!(milliseconds > 0.0f))
	{
		return 0.0f;
	}
	fprintf(stderr, "[mnc] physics: one step for frames of up to %.1f ms\n", static_cast<double>(milliseconds));
	return milliseconds / 1000.0f;
}

// True when MNC_PHYSICS_STEP_LOG is set to anything but 0.
bool
WantLog()
{
	const char *setting = getenv("MNC_PHYSICS_STEP_LOG");
	return setting != nullptr && strcmp(setting, "0") != 0;
}

// Counts one frame for the log and prints the line when enough have come together. singleStep says
// whether it got one step.
void
LogFrame(bool singleStep)
{
	static uint32_t frames;
	static uint32_t singleStepFrames;

	frames++;
	singleStepFrames += singleStep ? 1 : 0;
	if (frames == LogFrames)
	{
		fprintf(stderr, "[mnc-steps] frames=%u one_step=%u\n", frames, singleStepFrames);
		frames = 0;
		singleStepFrames = 0;
	}
}

} // namespace

// mnc: EBOOT 0x00152FB8, returns the word at +0x10 of the object in r3. For the game state that is the
// number of physics steps in a frame. The linker folded several classes' identical functions into this
// one, so every object but the game state gets its own answer.
void
StepsPerFrame(ppu_context *ctx)
{
	static const float longestSingleStep = LongestSingleStep();
	static const bool logging = WantLog();

	const uint32_t object = static_cast<uint32_t>(ctx->gpr[3]);
	LiftedStepsPerFrame(ctx);
	if (object != vm_read32(GameStatePointer))
	{
		return;
	}

	// Asked while the steps run, the clock shows the time of one step and keeps the frame's elsewhere.
	const bool inSteps = vm_read8(GameClockAddress + ClockInSteps) != 0;
	if (longestSingleStep <= 0.0f || g_ppu_physics_steps_off != 0)
	{
		return;
	}
	const float frameSeconds = ReadGuestFloat(GameClockAddress + (inSteps ? ClockWholeFrame : ClockCurrentStep));
	const bool singleStep = static_cast<int32_t>(ctx->gpr[3]) > 1 && frameSeconds <= longestSingleStep;
	if (singleStep)
	{
		ctx->gpr[3] = 1;
	}
	if (logging)
	{
		LogFrame(singleStep);
	}
}
