// mnc: the render job sleeps while a ring is full.
//
// What the game does. The render job (SPU job 0x7D4D) writes the frame's RSX commands into one ring in main memory and the
// constants of the pixel programs into another. When it is so far ahead of the RSX that a ring has no room, it counts
// to 2400 with a look at the decrementer in every pass, reads how far the RSX has come, and does that again until there is
// room: job LS 0x7C78 (commands) and 0x6C28 (pixel programs). On a PS3 the SPU has nothing else to do.
//
// Why replace it. Here the job is a thread, and that wait took 6 % of all CPU time of a race (measured 2026-12-30, eight
// threads, the car standing). Where CPU and GPU share one limit of power, as on a Steam Deck, the GPU pays for it. A ring
// that is full holds a good part of a frame, so the RSX does not run dry while this thread sleeps for a moment.
//
// How it is hooked. The lifter asks this function at the head of both loops (tools/spu_lifter.py --native-loop, see
// mnc_ring_wait.cmake). It sleeps, then sets the counter so that the translated loop makes its last pass and goes on to
// read the RSX's position.
//
// MNC_RING_WAIT_US: how long one such sleep is, in microseconds. 0: the translated loop counts, as on the PS3.
// SPURS_AB=ringwait switches between the two within one run (libs/spurs/cellSpurs.c).

#include <spu_context.h>

#include <cstdlib>
#include <ctime>
#include <sys/prctl.h>

// Nonzero while a comparison run wants the translated loop.
extern "C" volatile int g_spu_ring_wait_off;

// The hook the translated job calls.
extern "C" int mnc_ring_wait(spu_context *ctx);

namespace
{

constexpr int CounterRegister = 3; // counts the passes from 0
constexpr int LimitRegister = 4; // the loop ends when the counter gets here

constexpr long SleepMicrosecondsDefault = 50;
constexpr long SleepMicrosecondsMost = 1000; // more would be felt as a late frame
constexpr long NanosecondsPerMicrosecond = 1000;

// The system may end a sleep this much later to save wakeups. Its usual 50 microseconds would double ours.
constexpr unsigned long TimerSlackNanoseconds = 5000;

// Reads MNC_RING_WAIT_US. Returns the length of a sleep in microseconds, 0 for none.
long
ReadSleepLength()
{
	const char *const setting = getenv("MNC_RING_WAIT_US");
	const long length = setting != nullptr ? atol(setting) : SleepMicrosecondsDefault;
	return length < 0 ? 0 : length > SleepMicrosecondsMost ? SleepMicrosecondsMost
														   : length;
}

} // namespace

// mnc: job 0x7D4D LS 0x7C78 and 0x6C28, the pause between two looks at the RSX's position in a full ring.
// Returns 1 when it has slept in place of all passes but the last, 0 to let the translated loop count.
int
mnc_ring_wait(spu_context *ctx)
{
	static const long sleepMicroseconds = ReadSleepLength();
	if (sleepMicroseconds == 0 || g_spu_ring_wait_off != 0)
	{
		return 0;
	}
	// The translated loop comes here again before every pass: it is in its last one, or about to be.
	const uint32_t lastPass = ctx->gpr[LimitRegister]._u32[0] - 1;
	if (ctx->gpr[CounterRegister]._u32[0] >= lastPass)
	{
		return 0;
	}

	static thread_local bool slackSet = false;
	if (!slackSet)
	{
		prctl(PR_SET_TIMERSLACK, TimerSlackNanoseconds, 0, 0, 0);
		slackSet = true;
	}
	const timespec pause = {0, sleepMicroseconds * NanosecondsPerMicrosecond};
	nanosleep(&pause, nullptr);
	ctx->gpr[CounterRegister]._u32[0] = lastPass;
	return 1;
}
