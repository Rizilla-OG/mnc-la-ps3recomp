// mnc: tests what blocks the sounds as often per second as on the console, not as often per frame.
//
// What the game does. mcOcclusionMgr knows every sound source that something may stand in front of. Each
// call of its update takes the next four of them in turn and shoots two rays through the city for each,
// one from the ear and one from the source, to find out how much is in between. The main loop calls it
// once a frame. On the console that is 120 sources a second.
//
// Why that matters here. At 140 frames a second it is 560 sources a second, and the main thread, which
// sets the frame rate, spends 6% of its time on it. A sound source does not need that.
//
// What this file does. It lets a call through only when enough time has passed since the last one. The
// manager remembers where it was in its list, so nothing is left out.
//
// MNC_SOUND_OCCLUSION_HZ=<n> sets the most calls a second. Unset: 30, as on the console. 0: every call goes
// through.
//
// How it gets called: the linker's --wrap option (mnc_sound_occlusion.cmake) sends every call to the
// lifted function, the function table's entry included, to UpdateSoundOcclusion below.

// The lifted code's own header (ppu_context), from the build's RECOMP_DIR.
#include <ppu_recomp.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>

// The names the linker's --wrap option gives the two sides: calls to the lifted function land in the
// first, and the second is the lifted function itself. r3 is the manager, r4 and r5 the list of sources
// and its length.
void UpdateSoundOcclusion(ppu_context *ctx) __asm__("__wrap__Z13func_002F10A8P11ppu_context");
void LiftedUpdateSoundOcclusion(ppu_context *ctx) __asm__("__real__Z13func_002F10A8P11ppu_context");

// ps3recomp's in-run comparison (libs/spurs/cellSpurs.c, SPURS_AB=pace) flips this while a run is
// measured: nonzero = every call goes through although MNC_SOUND_OCCLUSION_HZ is set.
extern "C" volatile int g_ppu_paced_updates_off;

namespace
{

// The console's frames, and so calls, in a second.
constexpr double ConsoleCallsPerSecond = 30.0;

// Reads MNC_SOUND_OCCLUSION_HZ. Returns the least time between two calls in nanoseconds, 0 = none.
int64_t
LeastGapNs()
{
	const char *setting = getenv("MNC_SOUND_OCCLUSION_HZ");
	const double callsPerSecond = setting != nullptr ? strtod(setting, nullptr) : ConsoleCallsPerSecond;
	if (!(callsPerSecond > 0.0))
	{
		return 0;
	}
	fprintf(stderr, "[mnc] sound occlusion: at most %.0f updates a second\n", callsPerSecond);
	return static_cast<int64_t>(1e9 / callsPerSecond);
}

int64_t
NowNs()
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
}

} // namespace

// mnc: EBOOT 0x002F10A8, mcOcclusionMgr's update: the next four sound sources. The game has one manager,
// and only its main thread calls this.
void
UpdateSoundOcclusion(ppu_context *ctx)
{
	static const int64_t leastGapNs = LeastGapNs();

	if (leastGapNs > 0 && g_ppu_paced_updates_off == 0)
	{
		static int64_t dueNs;
		const int64_t nowNs = NowNs();
		if (nowNs < dueNs)
		{
			return;
		}
		// The next one is due one gap after this one was, not after it came: the frames do not fit the
		// gap, and the rate would fall behind. After a pause there is nothing to catch up on.
		dueNs = dueNs + leastGapNs > nowNs ? dueNs + leastGapNs : nowNs + leastGapNs;
	}
	LiftedUpdateSoundOcclusion(ctx);
}
