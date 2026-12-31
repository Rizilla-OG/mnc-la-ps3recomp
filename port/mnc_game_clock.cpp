// mnc: game speed from real time instead of from the frame rate, opt-in.
//
// What the game does. All game time comes from one clock object, rage::sysTimeManager. Once a
// frame its Update (EBOOT 0x004C5DD0) decides how many seconds this frame is worth. The game
// runs it in "fixed frame" mode: every frame counts as 1/30 s, however long it really took.
// On the console that is right, because the frame limiter holds the game at 30 frames a
// second. Here the limiter is off, so the game runs too fast above 30 fps and in slow motion
// below it: speed = fps / 30.
//
// What this file does. It sits in front of Update. Just before the call it puts the time that
// really passed since the last call where Update looks for the fixed step, and puts the fixed
// step back afterwards. The rest of Update runs as it always did: the time scale (slow
// motion), the limits on the step, the running totals and the frame counters are the game's.
//
// Two kinds of call keep the game's own step:
// - The first frame after the clock was reset (a flag in the clock says so). The time since
//   the last call covers the loading screen there and means nothing.
// - A call that hands Update its frame time (replay playback). That time is used as the step.
//   mnc: guess, it is the frame time stored when the replay was recorded. In fixed frame mode
//   the original ignores it, as every frame is worth the same there.
//
// One more place has to know. The camera zooms between the car, the GPS map and the mission log are
// made of parts that run side by side. The game rounds the length of each to whole frames, using the
// step of the frame in which the length is set. With one fixed step all lengths agree. With real
// steps the zoom as a whole can come out shorter than its parts: it stops handing out time before
// they are done, waits for them for good, and the HUD and the controls never come back. So lengths
// are always rounded to the console's fixed frames here (RoundToFrames below).
//
// And one more. A cutscene that follows the GPS map waits until the camera has flown down. The game
// gives it the go in the frame before that zoom ends: when the zoom's length is less than one more
// step like the current one away. But a zoom ends as soon as its parts are done, and they are done
// up to 16 ms before their length is over, as they slow down so much at their end that nothing moves
// any more. On the console's steps of 33 ms that makes no difference. With real steps the zoom is
// often over before the game expects it, the go is never given and the cutscene waits for good.
// WarperUpdate below gives the go a little earlier.
//
// The same rule goes wrong at the other end too. A part of a zoom counts as done once it has moved at
// all and then gets a step of less than 0.1 ms. Many zooms start slowly, and hand their parts only a
// small share of the frame's time at first. For the zoom up to the GPS map the first share is 0.9 ms on
// the console. At 200 frames a second the third one is about 0.07 ms: every part ends right there, and
// the zoom with them. The map then opened with the camera still behind the car. ZoomEnds below keeps a zoom going
// that has most of its time still ahead.
//
// MNC_GAME_CLOCK=real turns it on. Unset, or "frame", leaves the game's own fixed step.
// MNC_GAME_CLOCK_LOG=1 prints every five seconds how game time and real time compare, in
// either mode.
// MNC_GAME_CLOCK_LONG_MS=<ms> prints a line for every frame that took longer than that, in either
// mode: when it ended on the host's monotonic clock, and how long it took. A profiler that records with
// the same clock (perf record -k CLOCK_MONOTONIC) then shows what each thread did in those frames.
// MNC_WARPER_TEST=late withholds the go until the zoom is over, to test how that is made up for.
// MNC_WARPER_TEST=original switches our part off: some cutscenes then hang.
// MNC_GAME_CLOCK_MIN_MS and MNC_GAME_CLOCK_MAX_MS limit the real step, in milliseconds. For tests:
// the same number in both gives every frame that step, whatever the frame rate.
//
// How it gets called: the linker's --wrap option (mnc_game_clock.cmake) sends every call to
// the lifted Update, the function table's entry included, to ClockUpdate below. The lifted
// code itself is not touched. RoundToFrames gets its calls the same way, and replaces the lifted
// function. So do WarperUpdate and ZoomEnds, which call the lifted one.

// The lifted code's own header (ppu_context and guest memory access), from the build's
// RECOMP_DIR.
#include <ppu_recomp.h>

#include "mnc_frame_hooks.h"
#include "mnc_lifted_calls.h"
#include "mnc_thread_dump.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

// The guest's timebase (runtime/syscalls/sys_timer.c): 79.8 million ticks a second, from the
// host's monotonic clock. Update reads the same one.
extern "C" uint64_t ppu_timebase_now(void);

// The names the linker's --wrap option gives the two sides: calls to the lifted Update land in
// the first, and the second is the lifted Update itself. ctx is the caller's register context:
// r3 the clock, f1 the frame time to use or a negative number to measure it, r5 a flag.
void ClockUpdate(ppu_context *ctx) __asm__("__wrap__Z13func_004C5DD0P11ppu_context");
void LiftedClockUpdate(ppu_context *ctx) __asm__("__real__Z13func_004C5DD0P11ppu_context");

// The same for the rounding of zoom lengths. f1 is the length in seconds, and the result.
void RoundToFrames(ppu_context *ctx) __asm__("__wrap__Z13func_00285BE0P11ppu_context");

// The camera flights over the city: ours and the lifted one. r3 is the mcWarper that flies, f1 the
// frame's step in seconds.
void WarperUpdate(ppu_context *ctx) __asm__("__wrap__Z13func_0029AF18P11ppu_context");
void LiftedWarperUpdate(ppu_context *ctx) __asm__("__real__Z13func_0029AF18P11ppu_context");

// The end of a zoom or of one of its parts: ours and the lifted one. r3 is the zoom, r4 nonzero when it
// is done and 0 when it starts anew.
void ZoomEnds(ppu_context *ctx) __asm__("__wrap__Z13func_00287B28P11ppu_context");
void LiftedZoomEnds(ppu_context *ctx) __asm__("__real__Z13func_00287B28P11ppu_context");

namespace
{

// mnc: the game's one clock object (EBOOT data). Other clocks, if any, are left alone.
constexpr uint32_t GameClockAddress = 0x00D07C58u;

// Fields of the clock, offsets from its start. Times are 32-bit big-endian floats in seconds.
constexpr uint32_t ClockFixedStep = 0x1C; // +0x1C: what a frame is worth in fixed frame mode, before the time scale
constexpr uint32_t ClockLongestStep = 0x20; // +0x20: the most a frame may be worth
constexpr uint32_t ClockResetFlag = 0x34; // +0x34: byte, set by a reset until the first Update after it
constexpr uint32_t ClockForceFixed = 0x36; // +0x36: byte, nonzero = fixed step whatever the mode says
constexpr uint32_t ClockMode = 0x38; // +0x38: word, 0 = real time, 1 = fixed frame
constexpr uint32_t ClockStep = 0x58; // +0x58: this frame's step after the limits, before the time scale

// Fields of mcWarper, which flies the camera up to the GPS map and down again, also into cutscenes.
constexpr uint32_t WarperRequest = 0x44; // +0x44: pointer to the flight it was asked for, see below
constexpr uint32_t WarperHandedOver = 0x114; // +0x114: byte, the cutscene has its go: finish when the zoom ends
constexpr uint32_t WarperState = 0x120; // +0x120: word, one of the states below
constexpr uint32_t WarperZoom = 0x128; // +0x128: pointer to the zoom it plays, or 0

// Its states, as far as they matter here.
constexpr uint32_t WarperStateWaitForZoomEnd = 0x14; // waits for the frame before the zoom ends
constexpr uint32_t WarperStateDone = 0x1D; // nothing left to do

// Fields of the request.
constexpr uint32_t RequestLoaded = 0x00; // +0x00: byte, nonzero once the place to fly to is ready
constexpr uint32_t RequestToCutscene = 0x03; // +0x03: byte, nonzero = the flight leads into a cutscene

// Fields of a zoom (UITransition). Times are 32-bit big-endian floats in seconds.
constexpr uint32_t ZoomFlags = 0x10; // +0x10: word of flags
constexpr uint32_t ZoomFlagRunning = 0x80; // the flag that is set while the zoom plays
constexpr uint32_t ZoomDone = 0x43; // +0x43: byte, nonzero once it has ended
constexpr uint32_t ZoomEaseIn = 0x46; // +0x46: byte, nonzero = starts slowly
constexpr uint32_t ZoomEaseOut = 0x47; // +0x47: byte, nonzero = ends slowly
constexpr uint32_t ZoomEaseBoth = 0x48; // +0x48: byte, nonzero = both
constexpr uint32_t ZoomLength = 0x4C; // +0x4C: how long it plays
constexpr uint32_t ZoomEasedTime = 0x50; // +0x50: how far it is, after the slow start or end. Set to delay + length when it ends
constexpr uint32_t ZoomEasedStep = 0x54; // +0x54: what the last frame added to that
constexpr uint32_t ZoomDelay = 0x58; // +0x58: how long it waits before it plays
constexpr uint32_t ZoomTime = 0x60; // +0x60: how long it has played, 0 again once it has ended

// A part that has come further than this ends when a step is shorter than this (EBOOT 0x00B48870).
constexpr double ZoomSmallestStep = 0.0001;

// A zoom with less than this to go may end. Far more than a slow end leaves over (a few ms), and than the
// longest step.
constexpr double ZoomMayEndSeconds = 0.2;

// The cutscene manager (mcCineScript): where the EBOOT keeps the pointer to it, and the field used here.
constexpr uint32_t CutsceneManagerPointer = 0x00E55DBCu;
constexpr uint32_t CutsceneHeldByWarper = 0x135; // +0x135: byte, nonzero = has to wait for mcWarper

constexpr double TimebaseTicksPerSecond = 79800000.0;

// The longest step one frame may take. The game's own limit is 0.1 s, but its physics never
// saw a step longer than 1/30 s. Below 15 fps the game slows down instead.
// mnc: guess, that the physics copes with twice its usual step.
constexpr double LongestStepSeconds = 1.0 / 15.0;

// How often MNC_GAME_CLOCK_LOG prints.
constexpr double LogIntervalSeconds = 5.0;

// What the log line covers: everything since the last one.
struct ClockLog
{
	uint64_t startTimebase; // timebase when this stretch began, 0 = not started
	uint32_t frames; // Updates in it
	uint32_t resetFrames; // of those, first frames after a reset
	uint32_t givenFrames; // of those, calls that came with a frame time
	double gameSeconds; // sum of the steps the game took, before the time scale
	double shortestStep; // seconds
	double longestStep; // seconds
};

// What MNC_WARPER_TEST asks for.
enum class WarperTest
{
	Off, // play as normal
	Late, // withhold the go until the zoom is over
	Original // leave everything to the game
};

// Reads a 32-bit big-endian float from guest memory.
float
ReadGuestFloat(uint32_t address)
{
	const uint32_t bits = vm_read32(address);
	float value;
	memcpy(&value, &bits, sizeof(value));
	return value;
}

// Writes a 32-bit big-endian float to guest memory.
void
WriteGuestFloat(uint32_t address, float value)
{
	uint32_t bits;
	memcpy(&bits, &value, sizeof(bits));
	vm_write32(address, bits);
}

// True when MNC_GAME_CLOCK asks for real time.
bool
WantRealTime()
{
	const char *setting = getenv("MNC_GAME_CLOCK");
	if (setting == nullptr || strcmp(setting, "frame") == 0)
	{
		return false;
	}
	if (strcmp(setting, "real") != 0)
	{
		fprintf(stderr, "[mnc] game clock: MNC_GAME_CLOCK=%s is neither real nor frame, the game's fixed step stays\n", setting);
		return false;
	}
	fprintf(stderr, "[mnc] game clock: steps follow real time, up to %.1f ms a frame\n", LongestStepSeconds * 1000.0);
	return true;
}

// Reads a limit on the step from the environment variable name, in milliseconds. Returns seconds,
// or fallbackSeconds when the variable is not set or not a positive number.
double
StepLimitSeconds(const char *name, double fallbackSeconds)
{
	const char *setting = getenv(name);
	const double milliseconds = setting != nullptr ? strtod(setting, nullptr) : 0.0;
	return milliseconds > 0.0 ? milliseconds / 1000.0 : fallbackSeconds;
}

// True when MNC_GAME_CLOCK_LOG is set to anything but 0.
bool
WantLog()
{
	const char *setting = getenv("MNC_GAME_CLOCK_LOG");
	return setting != nullptr && strcmp(setting, "0") != 0;
}

// Prints the frame that has just ended if it took longer than longSeconds. elapsedSeconds is the time
// since the Update before.
void
LogLongFrame(double elapsedSeconds, double longSeconds)
{
	if (elapsedSeconds <= longSeconds)
	{
		return;
	}
	timespec now = {};
	clock_gettime(CLOCK_MONOTONIC, &now);
	fprintf(stderr, "[mnc-long] at=%lld.%06ld frame=%.1fms\n", static_cast<long long>(now.tv_sec), now.tv_nsec / 1000, elapsedSeconds * 1000.0);
}

// Adds one Update to the log and prints the line when its stretch is over. now is the timebase
// at the call, afterReset and timeGiven say which kind of call it was.
void
LogFrame(uint64_t now, bool afterReset, bool timeGiven)
{
	static ClockLog log;

	if (log.startTimebase == 0)
	{
		// The step of the call that opens a stretch belongs to the time before it.
		log.startTimebase = now;
		return;
	}

	const double step = static_cast<double>(ReadGuestFloat(GameClockAddress + ClockStep));
	log.shortestStep = log.frames == 0 ? step : std::min(log.shortestStep, step);
	log.longestStep = std::max(log.longestStep, step);
	log.gameSeconds += step;
	log.frames++;
	log.resetFrames += afterReset ? 1 : 0;
	log.givenFrames += timeGiven ? 1 : 0;

	const double realSeconds = static_cast<double>(now - log.startTimebase) / TimebaseTicksPerSecond;
	if (realSeconds < LogIntervalSeconds)
	{
		return;
	}
	fprintf(stderr, "[mnc-clock] fps=%.1f speed=%.4f game=%.3fs real=%.3fs step_ms=%.2f..%.2f reset=%u given=%u mode=%u force=%u\n", log.frames / realSeconds, log.gameSeconds / realSeconds, log.gameSeconds, realSeconds, log.shortestStep * 1000.0, log.longestStep * 1000.0, log.resetFrames, log.givenFrames, vm_read32(GameClockAddress + ClockMode), static_cast<unsigned>(vm_read8(GameClockAddress + ClockForceFixed)));
	log = ClockLog{};
	log.startTimebase = now;
}

// True when MNC_GAME_CLOCK asks for real time. Reads the setting once.
bool
RealTimeWanted()
{
	static const bool wanted = WantRealTime();
	return wanted;
}

// Reads MNC_WARPER_TEST.
WarperTest
WantedWarperTest()
{
	const char *setting = getenv("MNC_WARPER_TEST");
	if (setting != nullptr && strcmp(setting, "late") == 0)
	{
		return WarperTest::Late;
	}
	if (setting != nullptr && strcmp(setting, "original") == 0)
	{
		return WarperTest::Original;
	}
	return WarperTest::Off;
}

// True when the warper waits for the end of a zoom into a cutscene and the place it flies to is ready:
// the state in which only the end of the zoom is missing.
bool
WaitsForZoomEnd(uint32_t warper)
{
	if (vm_read32(warper + WarperState) != WarperStateWaitForZoomEnd || vm_read32(warper + WarperZoom) == 0)
	{
		return false;
	}
	const uint32_t request = vm_read32(warper + WarperRequest);
	return request != 0 && vm_read8(request + RequestLoaded) != 0 && vm_read8(request + RequestToCutscene) != 0;
}

// Tells a zoom part that was ended at its slow start from one that has played. The game has already set its
// eased time to the full time then, and its step to the part it skipped: together they give the time it
// really was at. Returns true for a part that has to go on, and in resumeAt the eased time to go on from.
bool
EndedAtItsStart(uint32_t zoom, double *resumeAt)
{
	const double fullTime = static_cast<double>(ReadGuestFloat(zoom + ZoomLength)) + static_cast<double>(ReadGuestFloat(zoom + ZoomDelay));
	const double skipped = static_cast<double>(ReadGuestFloat(zoom + ZoomEasedStep));
	const double reached = fullTime - skipped;

	// Half the smallest step is the room for rounding: these are 32-bit floats of a few seconds.
	const double rounding = ZoomSmallestStep / 2.0;
	const bool endedByTheGame = vm_read8(zoom + ZoomDone) == 0 && std::fabs(static_cast<double>(ReadGuestFloat(zoom + ZoomEasedTime)) - fullTime) < rounding;
	if (!endedByTheGame || skipped < ZoomMayEndSeconds || reached < rounding || reached > fullTime / 2.0)
	{
		return false;
	}

	// A part without a slow start of its own has two clocks that run alike, and the second one already
	// has this frame's step. Go on from there, so that the part does not fall behind the zoom. The
	// second clock is not set up before a part's first use, hence the check.
	const bool easesItself = vm_read8(zoom + ZoomEaseIn) != 0 || vm_read8(zoom + ZoomEaseOut) != 0 || vm_read8(zoom + ZoomEaseBoth) != 0;
	const double played = static_cast<double>(ReadGuestFloat(zoom + ZoomTime));
	*resumeAt = !easesItself && std::fabs(played - reached) < ZoomSmallestStep + rounding ? played : reached;
	return true;
}

} // namespace

// mnc: EBOOT 0x004C5DD0, rage::sysTimeManager's Update, once a frame on the main thread. Gives
// it the real step in place of the fixed one when MNC_GAME_CLOCK=real, see the top of the file.
void
ClockUpdate(ppu_context *ctx)
{
	const bool realTime = RealTimeWanted();
	static const bool logging = WantLog();
	static const double longestStep = StepLimitSeconds("MNC_GAME_CLOCK_MAX_MS", LongestStepSeconds);
	static const double shortestStep = StepLimitSeconds("MNC_GAME_CLOCK_MIN_MS", 0.0);
	static const double longFrame = StepLimitSeconds("MNC_GAME_CLOCK_LONG_MS", 0.0); // 0 = no lines for long frames
	static uint64_t lastTimebase; // timebase at the previous call, 0 = none yet

	void (*const frameStarted)() = mncFrameStarted.load(std::memory_order_acquire);
	if (static_cast<uint32_t>(ctx->gpr[3]) == GameClockAddress)
	{
		if (frameStarted != nullptr)
		{
			frameStarted();
		}
		CallFrameHooks(ctx);
	}
	if (static_cast<uint32_t>(ctx->gpr[3]) != GameClockAddress || (!realTime && !logging && longFrame <= 0.0))
	{
		LiftedClockUpdate(ctx);
		return;
	}

	const uint64_t now = ppu_timebase_now();
	const double elapsedSeconds = static_cast<double>(now - lastTimebase) / TimebaseTicksPerSecond;
	const bool firstCall = lastTimebase == 0;
	const bool afterReset = vm_read8(GameClockAddress + ClockResetFlag) != 0;
	const bool timeGiven = ctx->fpr[1] >= 0.0;
	const double givenSeconds = ctx->fpr[1];
	// Kept on every call, so the time a reset frame skips is not added to the frame after it.
	lastTimebase = now;

	if (realTime && !firstCall && !afterReset)
	{
		// Update's own shortest step (0.1 ms) still applies to what is stored here.
		const double step = std::clamp(timeGiven ? givenSeconds : elapsedSeconds, shortestStep, longestStep);
		const uint32_t fixedStepBits = vm_read32(GameClockAddress + ClockFixedStep);
		WriteGuestFloat(GameClockAddress + ClockFixedStep, static_cast<float>(step));
		LiftedClockUpdate(ctx);
		vm_write32(GameClockAddress + ClockFixedStep, fixedStepBits);
	}
	else
	{
		LiftedClockUpdate(ctx);
	}

	if (longFrame > 0.0 && !firstCall)
	{
		LogLongFrame(elapsedSeconds, longFrame);
	}
	if (logging)
	{
		LogFrame(now, afterReset, timeGiven);
	}
}

// mnc: EBOOT 0x00285BE0, rounds the length or the delay of a zoom or one of its parts to a whole
// number of frames. The original takes the current frame's step (clock +0x58), this one the fixed
// step (+0x1C), which is what the original always got on the console.
void
RoundToFrames(ppu_context *ctx)
{
	const double fixedStep = static_cast<double>(ReadGuestFloat(GameClockAddress + ClockFixedStep));
	if (fixedStep > 0.0)
	{
		// Halves round away from zero, like in the original.
		ctx->fpr[1] = std::round(ctx->fpr[1] / fixedStep) * fixedStep;
	}
}

// mnc: EBOOT 0x0029AF18, once a frame on the main thread: steps the camera flight of mcWarper. In its
// last waiting state it lets the cutscene start when the zoom has less than this frame's step to go. A
// zoom that ends sooner than that, see the top of the file, is not running at the next look, and the
// original waits for good.
//
// This one does not wait for the last moment: the cutscene may start as soon as the zoom has no more to
// go than a frame of the console and one of ours. It has to be before the end, because the game finishes
// the flight (camera and controls back to the player) when the zoom ends, and only if the go was given
// by then. Should one long frame still skip all of that, both are made up for here.
void
WarperUpdate(ppu_context *ctx)
{
	static const WarperTest test = WantedWarperTest();
	static uint32_t watchedZoom; // the zoom that was still running at the last look, 0 = none
	static double secondsLeft; // how much of it was left then

	const uint32_t warper = static_cast<uint32_t>(ctx->gpr[3]);
	if (test == WarperTest::Original || !RealTimeWanted() || !WaitsForZoomEnd(warper))
	{
		watchedZoom = 0;
		LiftedWarperUpdate(ctx);
		return;
	}

	const uint32_t zoom = vm_read32(warper + WarperZoom);
	if ((vm_read32(zoom + ZoomFlags) & ZoomFlagRunning) != 0)
	{
		watchedZoom = zoom;
		secondsLeft = static_cast<double>(ReadGuestFloat(zoom + ZoomLength)) - static_cast<double>(ReadGuestFloat(zoom + ZoomTime));
		if (test == WarperTest::Late)
		{
			return;
		}
		const double consoleFrame = static_cast<double>(ReadGuestFloat(GameClockAddress + ClockFixedStep));
		const double thisFrame = ctx->fpr[1];
		if (secondsLeft <= consoleFrame + thisFrame)
		{
			vm_write8(vm_read32(CutsceneManagerPointer) + CutsceneHeldByWarper, 0);
			vm_write32(warper + WarperState, WarperStateDone);
			vm_write8(warper + WarperHandedOver, 1);
		}
	}
	else if (zoom == watchedZoom && secondsLeft <= static_cast<double>(ReadGuestFloat(GameClockAddress + ClockLongestStep)))
	{
		// Ended between two looks. A zoom with more left than one step can take was stopped by
		// somebody else, and is not ours to judge.
		watchedZoom = 0;
		vm_write8(vm_read32(CutsceneManagerPointer) + CutsceneHeldByWarper, 0);
		const ppu_context atEntry = *ctx;
		func_00299B20(ctx);
		RunQueuedTailCalls(ctx);
		*ctx = atEntry;
		fprintf(stderr, "[mnc] camera flight ended unnoticed with %.1f ms left at the last look, finished it\n", secondsLeft * 1000.0);
	}
	LiftedWarperUpdate(ctx);
}

// mnc: EBOOT 0x00287B28, UITransition's virtual function 140: marks a zoom, or a part of one, as done (r4
// nonzero) or as not done (r4 zero). A part that the game ends at its slow start, see the top of the file,
// is put back to where it was and plays on.
void
ZoomEnds(ppu_context *ctx)
{
	const uint32_t zoom = static_cast<uint32_t>(ctx->gpr[3]);
	double resumeAt = 0.0;
	if ((ctx->gpr[4] & 0xFF) != 0 && RealTimeWanted() && EndedAtItsStart(zoom, &resumeAt))
	{
		WriteGuestFloat(zoom + ZoomEasedTime, static_cast<float>(resumeAt));
		WriteGuestFloat(zoom + ZoomEasedStep, 0.0f);

		// A few lines for the log, to see that it happens. Zooms run on the main thread only.
		static int linesLeft = 8;
		if (linesLeft > 0)
		{
			linesLeft--;
			fprintf(stderr, "[mnc] zoom part 0x%08X was ended %.2f ms after its start, plays on (%.3f s long)\n", zoom, resumeAt * 1000.0, static_cast<double>(ReadGuestFloat(zoom + ZoomLength)));
		}
		return;
	}
	LiftedZoomEnds(ctx);
}
