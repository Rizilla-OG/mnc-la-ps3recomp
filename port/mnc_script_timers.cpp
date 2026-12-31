// mnc: keeps the timers of the game's scripts right at high frame rates.
//
// What the game does. Races, missions and their countdowns are run by scripts. Each script has two timers, TIMERA
// and TIMERB, that count milliseconds in whole numbers. Once a frame, just before the script runs, the game
// adds the time of the frame to both (EBOOT 0x006A1318), and drops what is left of a millisecond.
//
// Why that matters here. On the console, a frame is 33.37 ms and counts as 33: the timers run 1% slow. At 144
// frames a second it is 6.94 ms and counts as 6: 14% slow.
//
// What this file does. It adds up what was dropped, and once that makes a millisecond, the timers get it too.
//
// How it gets called: the linker's --wrap option (mnc_script_timers.cmake) sends every call to the lifted
// function to ours, the function table's entry included. Ours calls the lifted one.

// The lifted code's own header (ppu_context and guest memory access), from the build's RECOMP_DIR.
#include <ppu_recomp.h>

#include <cmath>
#include <cstdint>
#include <cstring>

// Runs one script for one frame (scrThread::Update). r3 = the script's thread object.
void UpdateScript(ppu_context *ctx) __asm__("__wrap__Z13func_006A1318P11ppu_context");
void LiftedUpdateScript(ppu_context *ctx) __asm__("__real__Z13func_006A1318P11ppu_context");

namespace
{

// Fields of a script's thread object: its two timers, in milliseconds.
constexpr uint32_t ScriptTimerA = 0x1C;
constexpr uint32_t ScriptTimerB = 0x20;

// The state all scripts share.
constexpr uint32_t ScriptsPaused = 0x00E0D4ECu; // byte, nonzero while the game is paused
constexpr uint32_t ScriptStep = 0x00BBDB58u; // float, the frame's time in seconds
constexpr uint32_t ScriptsRunPaused = 0x00BBDB5Cu; // byte, nonzero = the timers go on in a pause

// The game's clock counts its updates here (+0x28), one a frame.
constexpr uint32_t ClockFrameCount = 0x00D07C58u + 0x28u;

// The whole milliseconds that the timers are owed in this frame, on top of what the game adds: nearly always 0 or 1.
// mnc: guess, scripts only run on the game's main thread, so nothing here is locked.
uint32_t
OwedMilliseconds()
{
	static uint32_t lastFrame = 0;
	static uint32_t owed = 0;

	const uint32_t frame = vm_read32(ClockFrameCount);
	if (frame != lastFrame)
	{
		// The first script of this frame. All of them get the same.
		static double dropped = 0.0; // what the game has dropped and the timers have not had yet, below 1
		lastFrame = frame;
		const uint32_t bits = vm_read32(ScriptStep);
		float step;
		memcpy(&step, &bits, sizeof(step));
		// In single precision, as the game does it, so that the same part is cut off.
		const float milliseconds = step * 1000.0f;
		dropped += static_cast<double>(milliseconds - std::trunc(milliseconds));
		owed = static_cast<uint32_t>(dropped);
		dropped -= owed;
	}
	return owed;
}

} // namespace

// mnc: EBOOT 0x006A1318, once a frame for every script. The original adds the frame's whole milliseconds to both timers,
// unless the game is paused, and then runs the script. So ours come first.
void
UpdateScript(ppu_context *ctx)
{
	const uint32_t owed = OwedMilliseconds();
	if (owed != 0 && (vm_read8(ScriptsPaused) == 0 || vm_read8(ScriptsRunPaused) != 0))
	{
		const uint32_t script = static_cast<uint32_t>(ctx->gpr[3]);
		vm_write32(script + ScriptTimerA, vm_read32(script + ScriptTimerA) + owed);
		vm_write32(script + ScriptTimerB, vm_read32(script + ScriptTimerB) + owed);
	}
	LiftedUpdateScript(ctx);
}
