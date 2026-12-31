// mnc: lets the frame rate go past the pace of the game's audio engine (Linux).
//
// The game's main thread hands its sound settings (volumes and so on, by category) to the audio
// engine's thread once a frame, through a ring of three buffers. When the engine has not taken the
// frame before yet, main waits for it. The engine takes them at the start of a pass, and sleeps at the
// end of each pass until 15 ms are over, in whole milliseconds: 14.6 ms or so on a PC. The console,
// with its 33 ms a frame, never waited there. Here it held every scene at 68 fps that could run faster.
//
// Two things change here. Main no longer waits: while the engine has not taken the frame before, main
// does not hand over the next one, but goes on writing to the same buffer (HandOverSounds). The settings in
// it are those of the newest frame then. A second ring, of commands for the category controllers, has the
// same wait and gets the same treatment (HandOverCommands): the commands of both frames are in one buffer.
//
// And a pass starts at a better moment. For 2 to 5 ms from its start, the engine holds the locks of all
// sounds, while an SPU task updates them, and main needs one of those locks to start a sound. Most of
// main's sounds are the cars', which it updates after each physics step, in the first third of its frame. A
// pass that began when a frame was handed over held the locks right then, and main lost 2 to 4 ms in every
// second frame. Now a pass starts when main is just past the last physics step (AfterCarSounds), and is
// over before the next frame gets to the cars.
//
// It also gives back a lock that the engine would keep while it sleeps (CollectCategoryTask below).
// Main needs that lock to start or stop some sounds, such as those of the map, and lost up to 15 ms
// each time.
//
// MNC_AUDIO_PACE=console goes back to the game's own sleep and to main's wait.
// MNC_AUDIO_PACE=follow starts a pass as soon as main has handed over a frame.
// MNC_AUDIO_PACE=alternate changes between "follow" and the usual way every ten seconds and prints each
// change, to compare them within one run.
//
// How it gets called: the linker's --wrap option (mnc_audio_pacing.cmake) sends every call to the lifted
// functions to ours, which call the lifted ones. The lifted code itself is not touched.

#include "mnc_lifted_calls.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

// One pass of the audio engine's thread: ours and the lifted one. r3 is the engine.
void AudioPass(ppu_context *ctx) __asm__("__wrap__Z13func_006FDD88P11ppu_context");
void LiftedAudioPass(ppu_context *ctx) __asm__("__real__Z13func_006FDD88P11ppu_context");

// Main hands over the settings of all sounds. r3 is the audio controller, r4 the time.
void HandOverSounds(ppu_context *ctx) __asm__("__wrap__Z13func_00703280P11ppu_context");
void LiftedHandOverSounds(ppu_context *ctx) __asm__("__real__Z13func_00703280P11ppu_context");

// Main hands over the commands for the category controllers. r3 is their manager.
void HandOverCommands(ppu_context *ctx) __asm__("__wrap__Z13func_00703C60P11ppu_context");
void LiftedHandOverCommands(ppu_context *ctx) __asm__("__real__Z13func_00703C60P11ppu_context");

// The main loop's first step after the physics steps, in which it also updates the sounds of all cars.
void AfterCarSounds(ppu_context *ctx) __asm__("__wrap__Z13func_00131870P11ppu_context");
void LiftedAfterCarSounds(ppu_context *ctx) __asm__("__real__Z13func_00131870P11ppu_context");

// ps3recomp's in-run comparison (libs/spurs/cellSpurs.c, SPURS_AB=pace) flips this while a run is
// measured: nonzero = the pace of MNC_AUDIO_PACE=follow.
extern "C" volatile int g_ppu_paced_updates_off;

namespace
{

// Byte, nonzero = a pass sleeps at its end. Nothing but the pass reads it. The game leaves it at 1.
constexpr uint32_t EngineSleepsFlag = 0x00BBDBB8u;

// The ring of sound settings: words with a buffer number, 0 to 2.
constexpr uint32_t RingWriteIndex = 0x00E10150u; // the buffer main fills now, moves on once a frame
constexpr uint32_t RingReadIndex = 0x00E10154u; // the buffer the engine reads, always the one before
constexpr uint32_t RingBuffers = 3;

// The category controllers: they fade the volume and pitch of whole categories of sounds. Pointer to
// their manager, 0 before the engine has started, and what we need of it, as offsets in bytes.
constexpr uint32_t ControllersPointer = 0x00E11CE4u;
constexpr uint32_t ControllersResults = 0xE800u; // pointer to one result for each category, see below
constexpr uint32_t ControllersTask = 0xE804u; // the SPU task that works on them, 0 = none
constexpr uint32_t ControllersLock = 0xE884u; // held while that task runs
constexpr uint32_t ControllersWriteIndex = 0xE878u; // their own ring: the buffer main fills now
constexpr uint32_t ControllersReadIndex = 0xE87Cu; // and the one the engine reads

// One result: a float and three halfwords.
constexpr uint32_t ResultBytes = 12;
constexpr uint32_t ResultVolume = 0; // float
constexpr uint32_t ResultPitch = 4; // signed. mnc: guess, the meaning of this one and the next two
constexpr uint32_t ResultLowPass = 6;
constexpr uint32_t ResultHighPass = 8;

// The sound categories, and how many there are.
constexpr uint32_t CategoriesPointer = 0x00E11CE8u;
constexpr uint32_t CategoryBytes = 0x90;
constexpr uint32_t CategoryCount = 0x00E10238u;

using Clock = std::chrono::steady_clock;

// The time between the starts of two passes. The game's own is 15 ms; a pass may come a little later, so
// that it can start at the right moment of a frame at 60 frames a second and more.
constexpr std::chrono::milliseconds LongestPass(17);
constexpr std::chrono::milliseconds ShortestPass(9);

// The same for MNC_AUDIO_PACE=follow, where main waits for every pass.
constexpr std::chrono::milliseconds LongestFollowingPass(15);
constexpr std::chrono::milliseconds ShortestFollowingPass(4);

// One nap while waiting for main.
constexpr std::chrono::microseconds Nap(200);

// Set by the engine's thread: main leaves out a hand-over that it would have to wait for.
std::atomic<bool> mainSkipsHandOver{false};

// Counts the frames in which main is past the cars' sounds.
std::atomic<uint32_t> framesPastSounds{0};

// How long MNC_AUDIO_PACE=alternate stays with one of the two.
constexpr std::chrono::seconds AlternateTime(10);

// What MNC_AUDIO_PACE asks for.
enum class AudioPace
{
	PastCars, // a pass starts when main is past the cars' sounds
	Follow, // a pass starts as soon as main has handed over a frame
	Console, // the game's own sleep
	Alternate // the first two in turn
};

// Reads MNC_AUDIO_PACE.
AudioPace
WantedAudioPace()
{
	const char *setting = getenv("MNC_AUDIO_PACE");
	if (setting != nullptr && strcmp(setting, "console") == 0)
	{
		return AudioPace::Console;
	}
	if (setting != nullptr && strcmp(setting, "follow") == 0)
	{
		return AudioPace::Follow;
	}
	if (setting != nullptr && strcmp(setting, "alternate") == 0)
	{
		return AudioPace::Alternate;
	}
	return AudioPace::PastCars;
}

// The pace of the pass that starts now. For MNC_AUDIO_PACE=alternate, prints a line whenever it changes.
AudioPace
PaceNow(Clock::time_point now)
{
	static const AudioPace pace = WantedAudioPace();
	if (pace != AudioPace::Alternate)
	{
		return pace == AudioPace::PastCars && g_ppu_paced_updates_off != 0 ? AudioPace::Follow : pace;
	}
	static int64_t lastTurn = -1;
	const int64_t turn = now.time_since_epoch() / AlternateTime;
	const bool follow = turn % 2 != 0;
	if (turn != lastTurn)
	{
		lastTurn = turn;
		fprintf(stderr, "[mnc-audio] pace=%s\n", follow ? "follow" : "past cars");
	}
	return follow ? AudioPace::Follow : AudioPace::PastCars;
}

// Naps until isDue() is true, but not past the deadline.
template <typename Condition>
void
NapUntil(Clock::time_point deadline, Condition isDue)
{
	while (!isDue() && Clock::now() + Nap <= deadline)
	{
		std::this_thread::sleep_for(Nap);
	}
}

// Calls a lifted function and what it leaves behind. Its arguments are in ctx already.
void
CallLifted(ppu_context *ctx, void (*function)(ppu_context *))
{
	function(ctx);
	RunQueuedTailCalls(ctx);
}

// mnc: EBOOT 0x007047C8, its first half: waits for the SPU task of the category controllers, copies the
// task's results into the categories and gives back the controllers' lock.
//
// The original does this in the next pass, just before it starts the next task, so that the lock stays
// taken while the engine sleeps. Done at the end of the pass that started the task, the lock is taken
// only for as long as the task runs. The original finds no task then, and goes straight to its second
// half. The lock belongs to this thread: the same one has taken it.
void
CollectCategoryTask(ppu_context *ctx)
{
	const uint32_t controllers = vm_read32(ControllersPointer);
	const uint32_t task = controllers != 0 ? vm_read32(controllers + ControllersTask) : 0;
	if (task == 0)
	{
		return;
	}

	// EBOOT 0x004BDB00, rage::sysTaskManager::Wait: r3 = task.
	ctx->gpr[3] = task;
	CallLifted(ctx, func_004BDB00);
	vm_write32(controllers + ControllersTask, 0);

	const uint32_t count = vm_read32(CategoryCount);
	const uint32_t categories = vm_read32(CategoriesPointer);
	const uint32_t results = vm_read32(controllers + ControllersResults);
	for (uint32_t i = 0; i < count; i++)
	{
		const uint32_t category = categories + i * CategoryBytes;
		const uint32_t result = results + i * ResultBytes;

		// The categories' own setters: r3 = category, the value in f1 or r4.
		const uint32_t volumeBits = vm_read32(result + ResultVolume);
		float volume = 0.0f;
		memcpy(&volume, &volumeBits, sizeof volume);
		ctx->gpr[3] = category;
		ctx->fpr[1] = volume;
		CallLifted(ctx, func_00706A68);

		ctx->gpr[3] = category;
		ctx->gpr[4] = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int16_t>(vm_read16(result + ResultPitch))));
		CallLifted(ctx, func_007067A8);

		ctx->gpr[3] = category;
		ctx->gpr[4] = vm_read16(result + ResultLowPass);
		CallLifted(ctx, func_00706A00);

		ctx->gpr[3] = category;
		ctx->gpr[4] = vm_read16(result + ResultHighPass);
		CallLifted(ctx, func_007069D0);
	}

	// EBOOT 0x004C4860, unlock: r3 = address of the lock.
	ctx->gpr[3] = controllers + ControllersLock;
	CallLifted(ctx, func_004C4860);
}

} // namespace

// mnc: EBOOT 0x006FDD88, one pass of the audio engine, called over and over by its thread. The original
// updates the engine and then sleeps for what is left of 15 ms.
void
AudioPass(ppu_context *ctx)
{
	const Clock::time_point start = Clock::now();
	const AudioPace pace = PaceNow(start);
	vm_write8(EngineSleepsFlag, pace == AudioPace::Console ? 1 : 0);
	mainSkipsHandOver.store(pace == AudioPace::PastCars, std::memory_order_relaxed);
	LiftedAudioPass(ctx);
	if (pace == AudioPace::Console)
	{
		return;
	}
	RunQueuedTailCalls(ctx);
	CollectCategoryTask(ctx);
	if (pace == AudioPace::PastCars)
	{
		std::this_thread::sleep_until(start + ShortestPass);
		const uint32_t seenFrames = framesPastSounds.load(std::memory_order_acquire);
		NapUntil(start + LongestPass, [seenFrames]()
			{ return framesPastSounds.load(std::memory_order_acquire) != seenFrames; });
		return;
	}

	// The buffer that main was filling when this pass began.
	const uint32_t seenWriteIndex = (vm_read32(RingReadIndex) + 1) % RingBuffers;
	std::this_thread::sleep_until(start + ShortestFollowingPass);
	NapUntil(start + LongestFollowingPass, [seenWriteIndex]()
		{ return vm_read32(RingWriteIndex) != seenWriteIndex; });
}

// mnc: EBOOT 0x00131870, once a frame, called by the main loop right after the last physics step. Each step
// ends with the update of every car, sounds included.
void
AfterCarSounds(ppu_context *ctx)
{
	framesPastSounds.fetch_add(1, std::memory_order_release);
	LiftedAfterCarSounds(ctx);
}

// mnc: EBOOT 0x00703280, once a frame: copies the settings of every sound to the next buffer of the ring and
// makes that one the buffer main writes to. The original waits (EBOOT 0x006F43A0) while the engine still
// reads that buffer.
void
HandOverSounds(ppu_context *ctx)
{
	const uint32_t nextBuffer = (vm_read32(RingWriteIndex) + 1) % RingBuffers;
	if (mainSkipsHandOver.load(std::memory_order_relaxed) && nextBuffer == vm_read32(RingReadIndex))
	{
		return;
	}
	LiftedHandOverSounds(ctx);
}

// mnc: EBOOT 0x00703C60, once a frame: moves on to the next buffer of commands and empties it. The original
// waits while the engine still reads that buffer, but not when the next one is buffer 0: it compares with 3
// then. (Its index comes back to 0 because the count of commands it clears for "buffer 3" is the index.)
// The commands it lost that way are kept here.
void
HandOverCommands(ppu_context *ctx)
{
	const uint32_t manager = static_cast<uint32_t>(ctx->gpr[3]);
	const uint32_t nextBuffer = (vm_read32(manager + ControllersWriteIndex) + 1) % RingBuffers;
	if (mainSkipsHandOver.load(std::memory_order_relaxed) && nextBuffer == vm_read32(manager + ControllersReadIndex))
	{
		return;
	}
	LiftedHandOverCommands(ctx);
}
