// mnc: notices the end of a task at once instead of up to a tenth of a millisecond later.
//
// What the game does. Its task manager (rage::sysTaskManager) hands jobs to the SPUs. Whoever needs a
// result calls Wait, which looks at a word in the task's description and sleeps 30 microseconds between
// looks. On the console such a sleep is close to 30 microseconds.
//
// Why that matters here. A Linux thread sleeps longer than it asks: up to 50 microseconds by default
// (the timer slack), and then its core has to wake. A look every 90 microseconds means that the main
// thread loses half of that for every task it waits for, and it waits for a dozen in a frame. The main
// thread sets the frame rate.
//
// What this file does. Before the game's own Wait runs, it watches the same word without sleeping, for
// as long as MNC_TASK_WAIT_SPIN_US says (200 unless set; 0 = never). Most tasks end in that time, and
// Wait then finds its word set at the first look. If not, the game's own way goes on from there, with
// the thread's timer slack taken down to one microsecond. The sleeps have to stay for the long waits:
// the runtime delivers the RSX callbacks in them.
//
// The animation scheduler (rage::crmtScheduler) has a wait of its own. Its thread turns the motion trees of
// a frame into tasks, six at a time, each tree several in a row, and sleeps 50 microseconds between looks at
// them: 100 on Linux, about ten times in a frame. The main thread starts the trees at the end of its frame
// and then waits until all are done, so every one of those sleeps was part of the frame. Here that thread
// watches its six tasks, and the list of trees that wait for a place, in the same way.
//
// A task that never ends. Seen on a Steam Deck: the main thread waited for good for one of the traffic's probe
// tasks. After MNC_LOST_TASK_SECONDS (1.5 unless set; 0 = never) of waiting for a single task the runtime is asked
// about it (libs/spurs/spurs_task_record.h). It leaves a task alone that is at work or still has its turn to come.
// Any other it describes in the log, in lines that start with [lost task], and runs it again, so that the game
// goes on.
//
// How it gets called: the linker's --wrap option (mnc_task_wait.cmake) sends every call to the lifted
// functions, the function table's entries included, to the ones below. The scheduler's sleep is a system
// call; the runtime asks g_sys_timer_instead_of_usleep before it sleeps.

// The lifted code's own header (ppu_context and guest memory access), from the build's RECOMP_DIR.
#include <ppu_recomp.h>

#include <sys/prctl.h>

#include <cstdint>
#include <cstdlib>
#include <ctime>

// The names the linker's --wrap option gives the two sides: calls to the lifted functions land in ours,
// and the second name of each is the lifted function itself.
void WaitForTask(ppu_context *ctx) __asm__("__wrap__Z13func_004BDB00P11ppu_context");
void LiftedWaitForTask(ppu_context *ctx) __asm__("__real__Z13func_004BDB00P11ppu_context");
void WaitForTasks(ppu_context *ctx) __asm__("__wrap__Z13func_004BDB78P11ppu_context");
void LiftedWaitForTasks(ppu_context *ctx) __asm__("__real__Z13func_004BDB78P11ppu_context");
void RunAnimationScheduler(ppu_context *ctx) __asm__("__wrap__Z13func_009C17D8P11ppu_context");
void LiftedRunAnimationScheduler(ppu_context *ctx) __asm__("__real__Z13func_009C17D8P11ppu_context");

// ps3recomp's in-run comparison (libs/spurs/cellSpurs.c, SPURS_AB=twait) flips this while a run is
// measured: nonzero = the game's own way only.
extern "C" volatile int g_ppu_task_spin_off;

// The runtime's sys_timer_usleep (runtime/syscalls/sys_timer.c) asks this first, once it is set: nonzero =
// that sleep is over, the thread goes on.
extern "C" int (*g_sys_timer_instead_of_usleep)(ppu_context *ctx);

// The runtime's record of the tasks (libs/spurs/spurs_task_record.h): where their descriptions lie and the offset of
// the word that says a task has ended; and what to do about one that does not end, nonzero = it has now.
extern "C" void spurs_task_watch(uint32_t first, uint32_t end, uint32_t endWord);
extern "C" int spurs_task_rescue(uint32_t task);

namespace
{

// mnc: offset in a task's description of the 8 byte word that is zero until the task has ended.
constexpr uint32_t TaskEnded = 0xF8;

// How often the word is looked at between two looks at the clock.
constexpr int LooksPerClock = 32;

constexpr int64_t DefaultSpinUs = 200;
constexpr unsigned long ShortTimerSlackNs = 1000;

// mnc: rage::crmtScheduler, offset of the number of motion trees that wait for a place.
constexpr uint32_t SchedulerWaiting = 0x302C;

// mnc: the stack frame of its thread's function: six places, for each the tree that has it (0 = free) and
// the description of the task that works on the tree now.
constexpr uint32_t SchedulerPlaces = 6;
constexpr uint32_t PlaceTrees = 0x74;
constexpr uint32_t PlaceTasks = 0x8C;

// The guest address of the scheduler whose thread this is, 0 on every other thread.
thread_local uint32_t thisScheduler;

// mnc: rage::sysTaskManager. Its address is in the first word of the table that the word at ManagerTable + 0x8000 points to
// the middle of; its descriptions, 512 of 256 bytes, lie one after the other.
constexpr uint32_t ManagerTable = 0x00B889CC;
constexpr uint32_t ManagerTableMiddle = 0x8000;
constexpr uint32_t ManagerDescriptions = 0x480;
constexpr uint32_t ManagerDescriptionsEnd = 0x20480;

// The task this thread waits for and has not seen end in the first moment, 0 = none, and since when.
thread_local uint32_t slowTask;
thread_local int64_t slowTaskSinceNs;
constexpr double DefaultLostSeconds = 1.5;

// Reads MNC_TASK_WAIT_SPIN_US. Returns the time to watch a task without sleeping, in nanoseconds.
int64_t
SpinNs()
{
	const char *setting = getenv("MNC_TASK_WAIT_SPIN_US");
	const int64_t microseconds = setting != nullptr ? strtol(setting, nullptr, 10) : DefaultSpinUs;
	return microseconds > 0 ? microseconds * 1000 : 0;
}

int64_t
NowNs()
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return static_cast<int64_t>(now.tv_sec) * 1000000000 + now.tv_nsec;
}

// Tells the CPU that this is a waiting loop, so that the core's other thread gets more of it.
void
Pause()
{
#if defined(__x86_64__) || defined(__i386__)
	__builtin_ia32_pause();
#endif
}

// True once the task with its description at this guest address has ended. The word is written by the
// thread that ran the job, with the job's results before it.
bool
HasEnded(uint32_t task)
{
	return __atomic_load_n(reinterpret_cast<const uint64_t *>(vm_base + task + TaskEnded), __ATOMIC_ACQUIRE) != 0;
}

// Makes this thread's sleeps end close to when they should. Once is enough for a thread.
void
ShortenTimerSlack()
{
	static thread_local bool done;
	if (!done)
	{
		prctl(PR_SET_TIMERSLACK, ShortTimerSlackNs, 0, 0, 0);
		done = true;
	}
}

// Watches until ended() says yes or the time is up.
template <typename Ended>
void
Watch(const Ended &ended)
{
	static const int64_t spinNs = SpinNs();
	if (spinNs == 0 || g_ppu_task_spin_off != 0 || ended())
	{
		return;
	}
	const int64_t giveUpNs = NowNs() + spinNs;
	do
	{
		for (int look = 0; look < LooksPerClock; look++)
		{
			Pause();
			if (ended())
			{
				return;
			}
		}
	} while (NowNs() < giveUpNs);
	ShortenTimerSlack();
}

// True when the animation scheduler's thread has something to do: one of its tasks has ended, or a tree
// waits and a place is free. `frame` is the guest address of its stack frame.
bool
SchedulerHasWork(uint32_t scheduler, uint32_t frame)
{
	bool placeFree = false;
	for (uint32_t place = 0; place < SchedulerPlaces; place++)
	{
		if (vm_read32(frame + PlaceTrees + place * 4) == 0)
		{
			placeFree = true;
		}
		else if (HasEnded(vm_read32(frame + PlaceTasks + place * 4)))
		{
			return true;
		}
	}
	return placeFree && __atomic_load_n(reinterpret_cast<const uint32_t *>(vm_base + scheduler + SchedulerWaiting), __ATOMIC_ACQUIRE) != 0;
}

// Reads MNC_LOST_TASK_SECONDS. Returns how long to wait for a task before asking about it, in nanoseconds, 0 = for good.
int64_t
LostNs()
{
	const char *const setting = getenv("MNC_LOST_TASK_SECONDS");
	const double seconds = setting != nullptr ? strtod(setting, nullptr) : DefaultLostSeconds;
	return seconds > 0.0 ? static_cast<int64_t>(seconds * 1e9) : 0;
}

// The game's own wait for a task is about to sleep between two looks. Returns 1 when it should look again at once.
int
LookAfterSlowTask()
{
	static const int64_t lostNs = LostNs();
	if (lostNs == 0 || NowNs() - slowTaskSinceNs < lostNs)
	{
		return 0;
	}
	return spurs_task_rescue(slowTask);
}

// Called for the system call sys_timer_usleep of any guest thread. The game's wait for a task makes it between two
// looks, see above. The animation scheduler makes it in one place only, when none of its tasks has ended: it watches
// them instead, and returns 1 when it has work. 0 = sleep after all: another thread, or the watching took too long.
int
WatchInsteadOfSleeping(ppu_context *ctx)
{
	if (slowTask != 0)
	{
		return LookAfterSlowTask();
	}
	const uint32_t scheduler = thisScheduler;
	if (scheduler == 0 || g_ppu_task_spin_off != 0)
	{
		return 0;
	}
	const uint32_t frame = static_cast<uint32_t>(ctx->gpr[1]);
	const auto hasWork = [scheduler, frame]()
	{ return SchedulerHasWork(scheduler, frame); };
	Watch(hasWork);
	return hasWork() ? 1 : 0;
}

} // namespace

// mnc: EBOOT 0x009C17D8, the main function of rage::crmtScheduler's thread: r3 is the scheduler's guest
// address. Returns when the game ends.
void
RunAnimationScheduler(ppu_context *ctx)
{
	thisScheduler = static_cast<uint32_t>(ctx->gpr[3]);
	__atomic_store_n(&g_sys_timer_instead_of_usleep, &WatchInsteadOfSleeping, __ATOMIC_RELEASE);
	LiftedRunAnimationScheduler(ctx);
	thisScheduler = 0;
}

// mnc: EBOOT 0x004BDB00, rage::sysTaskManager::Wait: r3 is the guest address of the task's description.
// Returns when the task has ended, and frees the description.
void
WaitForTask(ppu_context *ctx)
{
	const uint32_t task = static_cast<uint32_t>(ctx->gpr[3]);
	static const bool prepared = []
	{
		const uint32_t manager = vm_read32(vm_read32(ManagerTable) - ManagerTableMiddle);
		spurs_task_watch(manager + ManagerDescriptions, manager + ManagerDescriptionsEnd, TaskEnded);
		__atomic_store_n(&g_sys_timer_instead_of_usleep, &WatchInsteadOfSleeping, __ATOMIC_RELEASE);
		return true;
	}();
	static_cast<void>(prepared);
	Watch([task]()
		{ return HasEnded(task); });
	if (!HasEnded(task))
	{
		slowTask = task;
		slowTaskSinceNs = NowNs();
	}
	LiftedWaitForTask(ctx);
	slowTask = 0;
}

// mnc: EBOOT 0x004BDB78, rage::sysTaskManager::WaitMultiple: r3 is the number of tasks, r4 the guest
// address of their descriptions' addresses, r5 says whether all of them have to end or any one will do.
// For all, the lifted function calls Wait for each in turn, which comes to the function above.
void
WaitForTasks(ppu_context *ctx)
{
	const int32_t taskCount = static_cast<int32_t>(ctx->gpr[3]);
	const uint32_t tasks = static_cast<uint32_t>(ctx->gpr[4]);
	const bool waitForAll = static_cast<int32_t>(ctx->gpr[5]) != 0;
	if (!waitForAll && taskCount > 0)
	{
		Watch([taskCount, tasks]()
			{
			for (int32_t index = 0; index < taskCount; index++)
			{
				if (HasEnded(vm_read32(tasks + static_cast<uint32_t>(index) * 4)))
				{
					return true;
				}
			}
			return false; });
	}
	LiftedWaitForTasks(ctx);
}
