// mnc: on-demand call stacks of every thread in the running port (Linux).
//
// ps3recomp's debug console ("threads") only exists on Windows. This is our Linux version.
// Run the port with MNC_THREAD_DUMP=<file>. Whenever that file holds the word "dump", every
// thread of the process records its own call stack, and the stacks are appended to
// <file>.out as module+offset addresses. Resolve them offline, for example:
//   llvm-symbolizer --obj=MyGameRecomp 0x1234 0x5678
// Lifted guest functions are named func_XXXXXXXX after their EBOOT address, so a host stack
// reads straight as a guest call chain.
//
// How it works: a watcher thread polls the command file. On "dump" it lists /proc/self/task
// and sends each thread a real-time signal. The signal handler runs on that thread and calls
// backtrace() into its own slot of a fixed table. The watcher waits for the slots to fill,
// then writes them out. Nothing runs unless MNC_THREAD_DUMP is set.
//
// MNC_FRAME_WATCH_MS=<ms> next to MNC_THREAD_DUMP finds out what a stutter waits for: a frame of the
// game (mnc_game_clock.cpp reports each start) that runs longer than that gets dumps while it
// is still running, the first at the limit and then two more, each half the limit later. Its length follows
// when it is over, and with MNC_FRAME_WATCH_TRACE=1 also the record of mnc_frame_trace.cpp for it.
//
// The same file also takes "sample <thread> <count> <microseconds>" (decimal): that one thread's stack,
// that often with so much time between, one line each in <file>.out. Unlike a profiler that samples running
// code, this counts the time the thread waits as well, and it follows the lifted code's calls.
//
// "trace <milliseconds>" records who works and who waits for that long (mnc_frame_trace.cpp).
//
// And it takes "peek <ea> <length>" (hex): the watcher appends that many bytes of
// guest memory, starting at guest address <ea>, to <file>.out as hex. That lets a script walk
// game structures in a stalled run without a debugger (ptrace may be blocked for non-children).
//
// "poke <ea> <value>" (hex) writes one 32 bit number to guest address <ea>, big endian like the game stores it. For
// tests only: the online trace uses it to switch a menu option the PS3 menu does not offer.

#include "mnc_frame_trace.h"
#include "mnc_thread_dump.h"
#include "port_extension.h"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>

// The runtime maps guest address A at host address vm_base + A (ppu_memory.h).
extern "C" uint8_t *vm_base;

namespace
{

// Most frames kept per thread. Deeper stacks are cut at the caller end.
constexpr int MaxFrames = 48;

// Most threads captured per dump. The port runs a few dozen host threads.
constexpr int MaxThreads = 256;

// How often the watcher looks at the command file, and how often at the running frame with
// MNC_FRAME_WATCH_MS set, in milliseconds.
constexpr int CommandPollMs = 200;
constexpr int FramePollMs = 1;

// Most dumps for one long frame.
constexpr int DumpsPerFrame = 3;

// How long the watcher waits for every thread to answer, in milliseconds.
// A thread blocking the signal never answers; it is reported as missing.
constexpr int AnswerTimeoutMs = 1000;

// The same for the dumps of a long frame. There are always a few threads that do not answer, and the watcher
// sees nothing while it waits for them.
constexpr int FrameAnswerTimeoutMs = 4;

// One thread's captured stack. The thread itself writes it from the signal handler;
// the watcher reads it only after ready is set.
struct ThreadStack
{
	pid_t threadId = 0;
	int frameCount = 0;
	void *frames[MaxFrames] = {};
	std::atomic<bool> ready{false};
};

ThreadStack threadStacks[MaxThreads];

// Next free slot in threadStacks. Reset by the watcher before each dump.
std::atomic<int> nextSlot{0};

// The real-time signal used to ask a thread for its stack. ps3recomp uses SIGRTMIN+4 to
// suspend threads and glibc owns the first ones, so we stay clear of both.
int dumpSignal = 0;

// The command file named by MNC_THREAD_DUMP, and the answer file next to it.
char commandPath[1024];
char answerPath[1040];

// When the current frame began, in nanoseconds of the monotonic clock. 0 = no frame yet. The main thread
// writes it, the watcher reads it.
std::atomic<int64_t> frameStartNs{0};

// MNC_FRAME_WATCH_MS in nanoseconds, 0 = off.
int64_t frameLimitNs = 0;

// MNC_FRAME_WATCH_TRACE=1: a long frame's record of who worked and who waited is written too, from this much
// before its start.
bool frameTraceKept = false;
constexpr int64_t TraceBeforeNs = 20000000;

// Nanoseconds of the monotonic clock.
int64_t
MonotonicNs()
{
	timespec now = {};
	clock_gettime(CLOCK_MONOTONIC, &now);
	return static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
}

// Returns the calling thread's kernel id (what /proc/self/task lists).
pid_t
CurrentThreadId()
{
	return (pid_t)syscall(SYS_gettid);
}

// Sleeps the calling thread for the given number of milliseconds.
void
SleepMilliseconds(long milliseconds)
{
	struct timespec duration;
	duration.tv_sec = milliseconds / 1000;
	duration.tv_nsec = (milliseconds % 1000) * 1000000L;
	nanosleep(&duration, nullptr);
}

// Signal handler: runs on the thread being sampled and only writes that thread's slot.
// backtrace() was called once at startup, so it does not load anything here.
void
CaptureOwnStack(int)
{
	const int slot = nextSlot.fetch_add(1);
	if (slot >= MaxThreads)
	{
		return;
	}

	ThreadStack &stack = threadStacks[slot];
	stack.threadId = CurrentThreadId();
	stack.frameCount = backtrace(stack.frames, MaxFrames);
	stack.ready.store(true, std::memory_order_release);
}

// Copies the kernel's name for a thread into name (empty on failure).
void
ReadThreadName(pid_t threadId, char *name, size_t nameSize)
{
	char path[64];
	snprintf(path, sizeof(path), "/proc/self/task/%d/comm", (int)threadId);

	name[0] = '\0';
	FILE *file = fopen(path, "r");
	if (!file)
	{
		return;
	}
	if (fgets(name, (int)nameSize, file))
	{
		name[strcspn(name, "\n")] = '\0';
	}
	fclose(file);
}

// Writes one frame as module+offset, the form llvm-symbolizer and addr2line take.
void
WriteFrame(FILE *out, int index, void *address)
{
	Dl_info info;
	if (dladdr(address, &info) && info.dli_fname)
	{
		const char *moduleName = strrchr(info.dli_fname, '/');
		moduleName = moduleName ? moduleName + 1 : info.dli_fname;
		const unsigned long offset = (unsigned long)(reinterpret_cast<const char *>(address) - static_cast<const char *>(info.dli_fbase));
		fprintf(out, "  #%-2d %s+0x%lx\n", index, moduleName, offset);
	}
	else
	{
		fprintf(out, "  #%-2d %p\n", index, address);
	}
}

// Asks every thread for its stack, waits up to that many milliseconds for the answers, and writes them to out.
void
DumpAllThreads(FILE *out, const int answerTimeoutMs)
{
	for (ThreadStack &stack : threadStacks)
	{
		stack.ready.store(false, std::memory_order_relaxed);
	}
	nextSlot.store(0);

	DIR *taskDir = opendir("/proc/self/task");
	if (!taskDir)
	{
		fprintf(out, "cannot list /proc/self/task: %s\n", strerror(errno));
		return;
	}

	// Signal every thread except this one (the watcher has nothing interesting on its stack).
	const pid_t processId = getpid();
	const pid_t watcherId = CurrentThreadId();
	int signalled = 0;
	const struct dirent *entry;
	while ((entry = readdir(taskDir)) != nullptr)
	{
		const pid_t threadId = (pid_t)atoi(entry->d_name);
		if (threadId <= 0 || threadId == watcherId)
		{
			continue;
		}
		if (syscall(SYS_tgkill, processId, threadId, dumpSignal) == 0)
		{
			signalled++;
		}
	}
	closedir(taskDir);

	// Wait until every signalled thread filled a slot, or the timeout runs out.
	const int expected = signalled < MaxThreads ? signalled : MaxThreads;
	int answered = 0;
	for (int waitedMs = 0; waitedMs < answerTimeoutMs; waitedMs++)
	{
		answered = 0;
		for (int slot = 0; slot < expected; slot++)
		{
			if (threadStacks[slot].ready.load(std::memory_order_acquire))
			{
				answered++;
			}
		}
		if (answered >= expected)
		{
			break;
		}
		SleepMilliseconds(1);
	}

	fprintf(out, "%d thread(s) signalled, %d answered\n", signalled, answered);
	for (int slot = 0; slot < expected; slot++)
	{
		const ThreadStack &stack = threadStacks[slot];
		if (!stack.ready.load(std::memory_order_acquire))
		{
			continue;
		}

		char name[64];
		ReadThreadName(stack.threadId, name, sizeof(name));
		fprintf(out, "thread %d \"%s\"\n", (int)stack.threadId, name);
		for (int frame = 0; frame < stack.frameCount; frame++)
		{
			WriteFrame(out, frame, stack.frames[frame]);
		}
	}
}

// Does "sample <thread> <count> <microseconds>": a line "s <frame> <frame> ..." for each stack, innermost
// frame first, each as module+offset. A stack the thread did not hand in within the time limit is left out.
void
SampleThread(FILE *out, const char *command)
{
	int threadId = 0;
	int count = 0;
	int gapUs = 0;
	if (sscanf(command, "sample %d %d %d", &threadId, &count, &gapUs) != 3 || threadId <= 0 || gapUs <= 0)
	{
		fprintf(out, "sample: need <thread> <count> <microseconds>\n");
		return;
	}

	const pid_t processId = getpid();
	ThreadStack &stack = threadStacks[0];
	for (int sample = 0; sample < count; sample++)
	{
		stack.ready.store(false, std::memory_order_relaxed);
		nextSlot.store(0);
		if (syscall(SYS_tgkill, processId, threadId, dumpSignal) != 0)
		{
			break;
		}

		struct timespec gap;
		gap.tv_sec = gapUs / 1000000;
		gap.tv_nsec = (gapUs % 1000000) * 1000L;
		nanosleep(&gap, nullptr);
		for (int waitedMs = 0; waitedMs < AnswerTimeoutMs && !stack.ready.load(std::memory_order_acquire); waitedMs++)
		{
			SleepMilliseconds(1);
		}
		if (!stack.ready.load(std::memory_order_acquire))
		{
			continue;
		}

		fputc('s', out);
		for (int frame = 0; frame < stack.frameCount; frame++)
		{
			Dl_info info;
			if (dladdr(stack.frames[frame], &info) && info.dli_fname)
			{
				const char *moduleName = strrchr(info.dli_fname, '/');
				const uintptr_t offset = reinterpret_cast<uintptr_t>(stack.frames[frame]) - reinterpret_cast<uintptr_t>(info.dli_fbase);
				fprintf(out, " %s+0x%lx", moduleName ? moduleName + 1 : info.dli_fname, static_cast<unsigned long>(offset));
			}
		}
		fputc('\n', out);
	}
}

// Returns true (and empties the file) when the command file asks for a dump.
bool
ReadCommand(char *command, const size_t size)
{
	FILE *file = fopen(commandPath, "r");
	if (!file)
	{
		return false;
	}
	const bool hasLine = fgets(command, static_cast<int>(size), file) != nullptr;
	fclose(file);
	if (!hasLine || (strncmp(command, "dump", 4) != 0 && strncmp(command, "peek", 4) != 0 && strncmp(command, "poke", 4) != 0 && strncmp(command, "sample", 6) != 0 &&
						strncmp(command, "trace", 5) != 0))
	{
		return false;
	}

	// Empty the file so the command runs once.
	file = fopen(commandPath, "w");
	if (file)
	{
		fclose(file);
	}
	return true;
}

// Writes "peek <ea> <length>" as hex lines of 16 bytes, guest memory as stored (big endian).
// The guest address space is fully reserved, but an unmapped page still faults, so the
// caller should only peek addresses the game uses.
void
PeekGuestMemory(FILE *out, const char *command)
{
	unsigned int guestAddress = 0;
	unsigned int length = 0;
	if (sscanf(command + 4, "%x %x", &guestAddress, &length) != 2 || !vm_base)
	{
		fprintf(out, "=== peek: bad command ===\n");
		return;
	}
	if (length > 0x10000)
	{
		length = 0x10000;
	}
	fprintf(out, "=== peek %08x %x ===\n", guestAddress, length);
	const uint8_t *bytes = vm_base + guestAddress;
	for (unsigned int offset = 0; offset < length; offset += 16)
	{
		fprintf(out, "%08x:", guestAddress + offset);
		for (unsigned int i = offset; i < offset + 16 && i < length; i++)
		{
			fprintf(out, " %02x", bytes[i]);
		}
		fputc('\n', out);
	}
}

// Runs "poke <ea> <value>": writes one 32 bit number, big endian, and notes the old one in <file>.out.
// Like peek, it trusts the caller to name an address the game uses.
void
PokeGuestMemory(FILE *out, const char *command)
{
	unsigned int guestAddress = 0;
	unsigned int newValue = 0;
	if (sscanf(command + 4, "%x %x", &guestAddress, &newValue) != 2 || !vm_base || (guestAddress & 3) != 0)
	{
		fprintf(out, "=== poke: bad command ===\n");
		return;
	}
	uint8_t *bytes = vm_base + guestAddress;
	const unsigned int oldValue = static_cast<unsigned int>(bytes[0]) << 24 | static_cast<unsigned int>(bytes[1]) << 16 |
								  static_cast<unsigned int>(bytes[2]) << 8 | static_cast<unsigned int>(bytes[3]);
	bytes[0] = static_cast<uint8_t>(newValue >> 24);
	bytes[1] = static_cast<uint8_t>(newValue >> 16);
	bytes[2] = static_cast<uint8_t>(newValue >> 8);
	bytes[3] = static_cast<uint8_t>(newValue);
	fprintf(out, "=== poke %08x: %08x -> %08x ===\n", guestAddress, oldValue, newValue);
}

// Dumps every thread when the running frame is over the limit. Called once per FramePollMs.
void
WatchFrame()
{
	static int64_t watchedFrame; // start of the frame the count below belongs to
	static int dumps; // dumps made for it

	const int64_t started = frameStartNs.load(std::memory_order_acquire);
	const int64_t now = MonotonicNs();
	if (started != watchedFrame)
	{
		if (dumps > 0)
		{
			FILE *out = fopen(answerPath, "a");
			if (out)
			{
				fprintf(out, "=== that frame took %.1f ms ===\n", static_cast<double>(started - watchedFrame) / 1e6);
				if (frameTraceKept)
				{
					FrameTrace_WriteSpan(out, watchedFrame - TraceBeforeNs, started);
				}
				fclose(out);
			}
		}
		watchedFrame = started;
		dumps = 0;
	}
	if (started == 0 || dumps >= DumpsPerFrame || now - started < frameLimitNs + dumps * frameLimitNs / 2)
	{
		return;
	}
	dumps++;

	FILE *out = fopen(answerPath, "a");
	if (!out)
	{
		return;
	}
	fprintf(out, "=== dump at %.6f, frame running for %.1f ms, dump %d of it ===\n", static_cast<double>(now) / 1e9, static_cast<double>(now - started) / 1e6, dumps);
	DumpAllThreads(out, FrameAnswerTimeoutMs);
	fclose(out);
}

// The watcher thread: polls the command file five times a second for the life of the process, and
// the running frame every millisecond when that is asked for.
void *
WatchCommandFile(void *)
{
	const time_t startTime = time(nullptr);
	const int pollMs = frameLimitNs > 0 ? FramePollMs : CommandPollMs;
	int sinceCommandMs = 0;
	for (;;)
	{
		SleepMilliseconds(pollMs);
		if (frameLimitNs > 0)
		{
			WatchFrame();
		}
		sinceCommandMs += pollMs;
		if (sinceCommandMs < CommandPollMs)
		{
			continue;
		}
		sinceCommandMs = 0;
		char command[64] = {0};
		if (!ReadCommand(command, sizeof(command)))
		{
			continue;
		}

		FILE *out = fopen(answerPath, "a");
		if (!out)
		{
			continue;
		}
		if (strncmp(command, "poke", 4) == 0)
		{
			PokeGuestMemory(out, command);
		}
		else if (command[0] == 'p')
		{
			PeekGuestMemory(out, command);
		}
		else if (command[0] == 's')
		{
			SampleThread(out, command);
		}
		else if (command[0] == 't')
		{
			FrameTrace_Record(out, atoi(command + 5));
		}
		else
		{
			fprintf(out, "=== dump at %lds ===\n", static_cast<long>(time(nullptr) - startTime));
			DumpAllThreads(out, AnswerTimeoutMs);
		}
		fclose(out);
	}
	return nullptr;
}

// Runs on the game's main thread at the start of each frame: notes when it began.
void
NoteFrameStart()
{
	frameStartNs.store(MonotonicNs(), std::memory_order_release);
	FrameTrace_FrameStart();
}

// Extension start hook: installs the signal handler and starts the watcher when
// MNC_THREAD_DUMP names a command file.
void
StartThreadDump(const char *)
{
	const char *path = getenv("MNC_THREAD_DUMP");
	if (!path || !path[0])
	{
		return;
	}
	snprintf(commandPath, sizeof(commandPath), "%s", path);
	snprintf(answerPath, sizeof(answerPath), "%s.out", path);

	const char *frameLimit = getenv("MNC_FRAME_WATCH_MS");
	const double frameLimitMs = frameLimit ? strtod(frameLimit, nullptr) : 0.0;
	frameLimitNs = frameLimitMs > 0.0 ? static_cast<int64_t>(frameLimitMs * 1e6) : 0;

	// backtrace() loads the unwinder on first use; do that now, not inside a signal handler.
	void *warmUp[2];
	backtrace(warmUp, 2);

	const char *keepTrace = getenv("MNC_FRAME_WATCH_TRACE");
	frameTraceKept = frameLimitNs > 0 && keepTrace && keepTrace[0] == '1';
	if (frameTraceKept)
	{
		FrameTrace_KeepOn();
	}

	dumpSignal = SIGRTMIN + 6;
	struct sigaction action;
	memset(&action, 0, sizeof(action));
	action.sa_handler = CaptureOwnStack;
	action.sa_flags = SA_RESTART;
	sigemptyset(&action.sa_mask);
	if (sigaction(dumpSignal, &action, nullptr) != 0)
	{
		fprintf(stderr, "[mnc] thread dump: sigaction failed: %s\n", strerror(errno));
		return;
	}

	pthread_t watcher;
	if (pthread_create(&watcher, nullptr, WatchCommandFile, nullptr) != 0)
	{
		fprintf(stderr, "[mnc] thread dump: cannot start the watcher thread\n");
		return;
	}
	pthread_detach(watcher);
	mncFrameStarted.store(NoteFrameStart, std::memory_order_release);
	fprintf(stderr, "[mnc] thread dump on: write \"dump\" to %s, read %s\n", commandPath, answerPath);
}

// Registers the start hook when the program loads.
const int registered = []()
{
	PortExtensionCallbacks callbacks{};
	callbacks.start = StartThreadDump;
	return port_extension_register(&callbacks);
}();

} // namespace
