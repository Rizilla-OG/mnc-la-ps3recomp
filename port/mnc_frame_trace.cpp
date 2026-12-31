// mnc: a short, exact record of who works and who waits, for all threads of the running port.
//
// The game's frame passes through many threads: its main thread, its render thread, the SPU job and
// task threads, the RSX walker and its helpers. Which of them sets the pace shows only when their
// work and waits are laid side by side. "trace <milliseconds>" in the command file of
// mnc_thread_dump.cpp records that long and appends one line for each event to <file>.out:
//   t <thread> <kind> <from us> <to us> <a> <b> <frame> <frame> ...
// The times count from the start of the record. The kinds:
//   w  the thread waited (a condition variable or a sleep); its call stack follows, innermost first,
//      each frame as module+offset
//   j  an SPU job ran: a = the address of its program, b = its chain
//   k  a SPURS task ran: a = the number of its image
//   f  the walker handed a frame to the screen (no length)
//   m  the main thread started a frame (no length)
// Waits shorter than MinWaitNs are left out.
//
// The other way to record is for a stutter that nobody can foresee: FrameTrace_KeepOn records all the time
// and keeps the last few seconds, and FrameTrace_WriteSpan writes the part that turned out to matter. The
// watcher of mnc_thread_dump.cpp does that for long frames (MNC_FRAME_WATCH_TRACE=1). Jobs shorter than
// MinKeptJobNs are left out then: there are more than 100,000 of them a second.
//
// The waits are caught at the C library calls that our own code makes: the linker sends them here
// (--wrap in mnc_frame_trace.cmake). Libraries that are loaded at run time, the video driver for one,
// are not covered. While nothing is recorded, a wait costs one more look at a flag.

#include "mnc_frame_trace.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <execinfo.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>

// The runtime's measuring aid that keeps a thread busy for a set time.
#include <ps3emu/ps3_hold.h>

extern "C"
{
	// ps3recomp's test of which thread the others wait for (libs/spurs/cellSpurs.c, SPURS_AB=slow): the
	// time-stamp counter cycles that the main thread is held for at the start of each frame, 0 = not.
	extern volatile unsigned int g_ppu_main_frame_slow;

	// The C library's own functions, under the names the linker gives them.
	int __real_pthread_cond_wait(pthread_cond_t *condition, pthread_mutex_t *mutex);
	int __real_pthread_cond_timedwait(pthread_cond_t *condition, pthread_mutex_t *mutex, const struct timespec *deadline);
	int __real_nanosleep(const struct timespec *time, struct timespec *left);
	int __real_usleep(useconds_t microseconds);

	int __wrap_pthread_cond_wait(pthread_cond_t *condition, pthread_mutex_t *mutex);
	int __wrap_pthread_cond_timedwait(pthread_cond_t *condition, pthread_mutex_t *mutex, const struct timespec *deadline);
	int __wrap_nanosleep(const struct timespec *time, struct timespec *left);
	int __wrap_usleep(useconds_t microseconds);

	// The runtime reports jobs, tasks and flips here while it is set (ps3emu/ps3_frame_trace.h).
	extern void (*ps3_frame_trace)(char what, uint32_t a, uint32_t b, long long fromNs);
}

namespace
{

// Frames kept of a waiting thread's stack; the first is this file's own and is not written.
constexpr int MaxFrames = 14;
constexpr int OwnFrames = 1;

// Most events in a record. A race makes about 60,000 a second.
constexpr unsigned int MaxEvents = 200000;

constexpr int64_t MinWaitNs = 5000;
constexpr int64_t MinKeptJobNs = 200000;

struct TraceEvent
{
	int64_t fromNs;
	int64_t toNs;
	int32_t threadId;
	uint32_t a;
	uint32_t b;
	char what;
	uint8_t frameCount;
	void *frames[MaxFrames];
};

TraceEvent *events; // MaxEvents of them, allocated by the first record
std::atomic<unsigned int> eventCount; // events claimed in the record, may run past MaxEvents
std::atomic<bool> recording;
bool keepsOn; // FrameTrace_KeepOn was called: the events' places are used again

int64_t
NowNs()
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
}

int32_t
ThreadId()
{
	static thread_local int32_t threadId;
	if (threadId == 0)
	{
		threadId = static_cast<int32_t>(syscall(SYS_gettid));
	}
	return threadId;
}

// Claims the next event and fills in what every kind has; null when the record is full.
TraceEvent *
NewEvent(const char what, const int64_t fromNs)
{
	const unsigned int index = eventCount.fetch_add(1, std::memory_order_relaxed);
	if (index >= MaxEvents && !keepsOn)
	{
		return nullptr;
	}
	TraceEvent &event = events[index % MaxEvents];
	event.fromNs = fromNs;
	event.toNs = NowNs();
	event.threadId = ThreadId();
	event.a = 0;
	event.b = 0;
	event.what = what;
	event.frameCount = 0;
	return &event;
}

// Keeps a wait that began at fromNs and has just ended. The stack is taken now, after the wait, so
// that the thread did not start to wait later than it would have.
void
AddWait(const int64_t fromNs)
{
	if (NowNs() - fromNs < MinWaitNs)
	{
		return;
	}
	TraceEvent *event = NewEvent('w', fromNs);
	if (event)
	{
		event->frameCount = static_cast<uint8_t>(backtrace(event->frames, MaxFrames));
	}
}

// ps3_frame_trace while a record runs.
void
AddRuntimeEvent(const char what, const uint32_t a, const uint32_t b, const long long fromNs)
{
	if (keepsOn && what == 'j' && NowNs() - fromNs < MinKeptJobNs)
	{
		return;
	}
	TraceEvent *event = NewEvent(what, fromNs);
	if (event)
	{
		event->a = a;
		event->b = b;
	}
}

void
WriteEvent(FILE *out, const TraceEvent &event, const int64_t startNs)
{
	fprintf(out, "t %d %c %.1f %.1f %X %X", event.threadId, event.what, static_cast<double>(event.fromNs - startNs) / 1000.0,
		static_cast<double>(event.toNs - startNs) / 1000.0, event.a, event.b);
	for (int frame = OwnFrames; frame < event.frameCount; frame++)
	{
		Dl_info info;
		if (dladdr(event.frames[frame], &info) && info.dli_fname)
		{
			const char *moduleName = strrchr(info.dli_fname, '/');
			const uintptr_t offset = reinterpret_cast<uintptr_t>(event.frames[frame]) - reinterpret_cast<uintptr_t>(info.dli_fbase);
			fprintf(out, " %s+0x%lx", moduleName ? moduleName + 1 : info.dli_fname, static_cast<unsigned long>(offset));
		}
	}
	fputc('\n', out);
}

} // namespace

void
FrameTrace_Record(FILE *out, const int milliseconds)
{
	if (!events)
	{
		events = static_cast<TraceEvent *>(calloc(MaxEvents, sizeof(TraceEvent)));
	}
	if (!events || milliseconds <= 0 || keepsOn)
	{
		fprintf(out, "trace: need <milliseconds>, and not next to MNC_FRAME_WATCH_TRACE\n");
		return;
	}

	eventCount.store(0);
	const int64_t startNs = NowNs();
	recording.store(true, std::memory_order_release);
	__atomic_store_n(&ps3_frame_trace, &AddRuntimeEvent, __ATOMIC_RELEASE);
	const struct timespec length = {milliseconds / 1000, (milliseconds % 1000) * 1000000L};
	__real_nanosleep(&length, nullptr);
	recording.store(false, std::memory_order_release);
	__atomic_store_n(&ps3_frame_trace, nullptr, __ATOMIC_RELEASE);

	// Threads that were in the middle of an event finish it.
	const struct timespec settle = {0, 50000000};
	__real_nanosleep(&settle, nullptr);
	const unsigned int count = std::min(eventCount.load(), MaxEvents);
	fprintf(out, "trace %d ms, %u events\n", milliseconds, count);
	for (unsigned int index = 0; index < count; index++)
	{
		WriteEvent(out, events[index], startNs);
	}
	fprintf(out, "trace end\n");
}

void
FrameTrace_KeepOn()
{
	events = static_cast<TraceEvent *>(calloc(MaxEvents, sizeof(TraceEvent)));
	if (!events)
	{
		return;
	}
	keepsOn = true;
	recording.store(true, std::memory_order_release);
	__atomic_store_n(&ps3_frame_trace, &AddRuntimeEvent, __ATOMIC_RELEASE);
}

// The threads go on recording meanwhile. An event that one of them is just writing may come out mixed up.
void
FrameTrace_WriteSpan(FILE *out, const int64_t fromNs, const int64_t toNs)
{
	const unsigned int end = eventCount.load();
	const unsigned int count = std::min(end, MaxEvents);
	fprintf(out, "trace span %.1f ms\n", static_cast<double>(toNs - fromNs) / 1e6);
	for (unsigned int index = end - count; index != end; index++)
	{
		const TraceEvent &event = events[index % MaxEvents];
		if (event.toNs >= fromNs && event.fromNs <= toNs)
		{
			WriteEvent(out, event, fromNs);
		}
	}
	fprintf(out, "trace end\n");
}

void
FrameTrace_FrameStart()
{
	if (g_ppu_main_frame_slow != 0)
	{
		ps3_hold(g_ppu_main_frame_slow);
	}
	if (recording.load(std::memory_order_relaxed))
	{
		AddRuntimeEvent('m', 0, 0, NowNs());
	}
}

int
__wrap_pthread_cond_wait(pthread_cond_t *condition, pthread_mutex_t *mutex)
{
	if (!recording.load(std::memory_order_relaxed))
	{
		return __real_pthread_cond_wait(condition, mutex);
	}
	const int64_t fromNs = NowNs();
	const int result = __real_pthread_cond_wait(condition, mutex);
	AddWait(fromNs);
	return result;
}

int
__wrap_pthread_cond_timedwait(pthread_cond_t *condition, pthread_mutex_t *mutex, const struct timespec *deadline)
{
	if (!recording.load(std::memory_order_relaxed))
	{
		return __real_pthread_cond_timedwait(condition, mutex, deadline);
	}
	const int64_t fromNs = NowNs();
	const int result = __real_pthread_cond_timedwait(condition, mutex, deadline);
	AddWait(fromNs);
	return result;
}

int
__wrap_nanosleep(const struct timespec *time, struct timespec *left)
{
	if (!recording.load(std::memory_order_relaxed))
	{
		return __real_nanosleep(time, left);
	}
	const int64_t fromNs = NowNs();
	const int result = __real_nanosleep(time, left);
	AddWait(fromNs);
	return result;
}

int
__wrap_usleep(const useconds_t microseconds)
{
	if (!recording.load(std::memory_order_relaxed))
	{
		return __real_usleep(microseconds);
	}
	const int64_t fromNs = NowNs();
	const int result = __real_usleep(microseconds);
	AddWait(fromNs);
	return result;
}
