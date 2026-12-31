// mnc: runtime settings this port turns on by default (Linux).
//
// ps3recomp keeps several of its faster code paths behind environment variables, off by
// default, so every title opts in after testing. This file is where Midnight Club: Los
// Angeles opts in. Each default is set when the program loads, before the runtime reads it,
// and only if the user has not set the variable already: VK_DRAW_BATCH=0 on the command line
// still turns batching off for a comparison run.
//
// Every entry here changes how the host does the work, not what the game sees. Each one
// says why it is safe and what it measured.

#include <sched.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iterator>
#include <string>
#include <system_error>

namespace
{

// One environment default: the variable, its value, and why it is on.
struct RuntimeDefault
{
	const char *name;
	const char *value;
};

const RuntimeDefault runtimeDefaults[] = {
	// Vulkan draw batching. Without it the Vulkan backend submits every RSX draw as its own
	// command buffer and waits for the GPU to finish it before the FIFO walker reads the
	// next command. In gameplay (city, traffic, peds) that wait held the walker most of each
	// frame, the RSX ring drained one draw at a time, and the SPU jobs that write the ring
	// (render job 0x7D4D, Edge geometry job 0x91DB) spun waiting for ring space.
	// Batched, up to 512 draws go out in one submission with a full barrier between draws,
	// so draw order and render-to-texture reads stay as before.
	// Measured 2026-12-22 in gameplay: 3.2 fps -> about 18 fps.
	{"VK_DRAW_BATCH", "1"},

	// A frame goes to the window without being read back: the RSX thread used to wait for all of the
	// frame's GPU work twice a frame. PS3RECOMP_VK_DIRECT_PRESENT=0 goes back to that.
	{"PS3RECOMP_VK_DIRECT_PRESENT", "1"},

	// Wake the FIFO walker as soon as put moves. The RSX sees put the moment anyone writes it;
	// without these the walker only looks again when its 4 ms idle wait runs out. The SPU
	// render job advances put by DMA, the PPU by a plain store, so both are turned on.
	// Measured 2026-12-22 in gameplay with batching on: about 18 fps -> about 20 fps.
	{"PS3RECOMP_GCM_SPU_PUT_KICK", "1"},
	{"PS3RECOMP_GCM_PPU_PUT_KICK", "1"},

	// The Edge geometry chain (SPURS job chain 0x111A6280, job 0x91DB) on a pool of host threads.
	// The chain may use two SPUs, each with its own output ring, and as such it was the stage that
	// set the frame rate. A geometry job spends 87% of its run decompressing and culling in its own
	// local store before it claims ring space with its first GETLLAR. Threads on the same ring run
	// that part side by side, and from the first GETLLAR to the job's end they take turns in the
	// order the jobs came off the chain, so each ring gets the same claims in the same order as
	// before. ":put" lets the next job in as soon as this one has stored its claim (its one
	// PUTLLUC), instead of at its end: what is left by then is copying its own output and filling
	// its own command buffer hole.
	// Value: the chain's address, the threads per SPU, then ":put". One thread per SPU, because
	// MNC_EDGE_RINGS below gives the chain five SPUs. SPURS_JC_SHARE=0 turns it off.
	// mnc: guess, the chain is at this address on every boot (it has been on every run so
	// far). At another address the setting does nothing and the chain runs as before.
	// Measured 2026-12-23 with the game's own two rings, switched every two seconds within one
	// run (SPURS_AB): two threads per SPU +25.7% geometry jobs a second over one, a third +1.8%
	// more, ":put" +1.1% more.
	{"SPURS_JC_SHARE", "111A6280:1:put"},

	// Five output rings for that chain instead of two, 1400 KB each instead of 1 MB, in the part of
	// the RSX's memory that the console keeps for itself (mnc_edge_rings.cpp). Jobs on different
	// rings claim side by side, and bigger rings let them run further ahead of the RSX thread.
	// In use for all measurements from 2026-12-27 on; not measured on its own against two rings
	// with the rest of today's settings.
	// MNC_EDGE_RINGS=0 (with SPURS_JC_SHARE=111A6280:3:put) goes back to the game's own rings.
	{"MNC_EDGE_RINGS", "5"},
	{"MNC_EDGE_RING_KB", "1400"},

	// Geometry jobs may start while the small job that ends the slot before theirs still waits for
	// that slot's jobs. The chain is fed in slots of up to 128 jobs with a barrier after each, and
	// all threads ran dry there about 60 times a frame. The slot's own end job still waits for every
	// job before it, so the render job is never told too early that a slot is free (cellSpurs.c).
	// Value: the geometry job's binary, then the end job's. An empty value turns it off.
	// Measured 2026-12-27, switched every two seconds within one run (SPURS_AB=ahead): geometry
	// jobs a second +2.58% +-0.16 in a light parked scene, -0.46% +-0.24 in a heavy one.
	{"SPURS_JC_AHEAD", "A58880:AE2D00"},

	// Each job of the chain at this address starts on a thread of its own as soon as the game has
	// queued it. The chain runs only in races: three jobs a frame of about 8 ms each, queued one
	// after another, and the game's main thread waits for their answers. They used to run in two
	// rounds, the second one starting only when the first job had ended.
	// Value: the chain's address, then the threads. The game allows it four SPUs, one of which goes
	// to the thread that reads the chain.
	// mnc: guess, the chain is at this address on every boot (it has been on every run so far). At
	// another address the setting does nothing. SPURS_JC_SPREAD=0 turns it off.
	// Measured 2026-12-27 in a race with three opponents, switched every two seconds within one run
	// (SPURS_AB=spread): geometry jobs a second +39% +-1.
	//
	// The second chain is the one of rage::sysTaskManager: traffic, particles, animation, about 65 short
	// jobs a frame, and now and then the paint of a car, one job of 60 to 370 ms. In turn, everything
	// behind the paint had to wait for it and the game stood still while a race was loaded.
	// Measured 2026-12-28, race with five opponents, one run each: frames over 22 ms from the menu to the
	// end of the race 2085 ms together, 1007 ms with this, 543 ms with room for more unfinished jobs too
	// (JC_SPREAD_MAX in the runtime).
	{"SPURS_JC_SPREAD", "CFA880:4,CF4E80:4"},

	// No event for a SPURS job that has ended. SPURS sends none by itself; the runtime does, for titles that
	// wait for one. Here the only queues it could go to belong to the two threads that print what SPU programs
	// have to say (EBOOT 0x004BE580): each job woke both, and both looked for a line that was not there.
	// Lines an SPU program really sends take another way and still arrive. SPURS_JC_DONE_EVENTS=1 sends them again.
	{"SPURS_JC_DONE_EVENTS", "0"},

	// Every read of a controller gets a whole report. The runtime else answers "nothing new" when the title reads again
	// before the controller could have sent another report, as some titles read until then. This one reads once a frame (EBOOT
	// 0x0055C5B8) and takes such an answer for a controller without pressure-sensitive buttons: for that frame, L2 or R2
	// pressed a little counted as pressed all the way. PAD_ALWAYS_CHANGE= (empty) does not turn it off, any value is on.
	{"PAD_ALWAYS_CHANGE", "1"},

	// Leave the local stores as the last job or task left them, as an SPU does, and keep a job's program in them when the
	// same one follows. Clearing and copying those 40 to 80 KB before each of 200 jobs a frame was 3 % of all CPU time.
	// Measured 2026-12-30 on eight threads of a PC in two races (SPURS_AB=jobls): frames a second +4.0 % +-1.1 and
	// +2.5 % +-1.3, CPU time a frame -4.8 % +-1.3 and -2.8 % +-1.4. A race with the stores full of a pattern
	// instead (both =poison) had no lost task and no gap in the sound.
	{"SPURS_JOB_LS_CLEAR", "0"},
	{"SPURS_TASK_LS_CLEAR", "0"},
	{"SPURS_JOB_KEEP_BINARY", "1"},

	// The render job's function that starts one geometry job runs as our own host code
	// (mnc_geometry_submit.cpp) instead of the translated SPU code; calls it does not cover still
	// run translated.
	// Measured 2026-12-27, switched every two seconds within one run (SPURS_AB=nsub): geometry jobs
	// a second +7.39% +-0.22.
	// MNC_GEOMETRY_SUBMIT=0 turns it off, =shadow compares both.
	{"MNC_GEOMETRY_SUBMIT", "native"},
	{"MNC_GEOMETRY_GPU", "1"},

	// The render job's loaders for material values and shader effects as our own code
	// (mnc_render_loaders.cpp): 12 and 6 times faster a call, about 1.5 ms of that job's time a frame.
	// MNC_RENDER_LOADERS=0 turns them off, =shadow compares both.
	{"MNC_RENDER_LOADERS", "native"},

	// The commands of the render job run as our own code (mnc_render_commands.cpp).
	// Checked 2026-12-27 with =shadow, which runs both and compares what they leave in local store and
	// main memory. MNC_RENDER_COMMANDS=0 turns them off.
	{"MNC_RENDER_COMMANDS", "native"},

	// Vertices are decoded on a thread of their own, in draw order, while the RSX thread goes on
	// with the next commands. Label and GET writes go through the same queue, so the game never
	// sees a draw reported as done before its vertices are read.
	// Measured 2026-12-27, switched every two seconds within one run (SPURS_AB=dhelp): geometry jobs
	// a second +6.25% +-0.23 in a light parked scene.
	// With 2 that thread also records the draws into the Vulkan command buffer. Measured 2026-12-28
	// (SPURS_AB=drec), with the RSX thread as the one the others wait for: +12.2% +-0.7 frames a
	// second parked in a race, +5.2% +-1.9 driving.
	// PS3RECOMP_ENG_DRAW_HELPER=1 only decodes, 0 turns it off.
	{"PS3RECOMP_ENG_DRAW_HELPER", "2"},

	// A condition variable of its own for each idle SPURS policy worker. The render job
	// (0x7D4D) writes the SPURS request line for every geometry kick, about 9,000 times a
	// second, and each write woke all five idle workers along with the coordinator: a fifth
	// of the render job's thread went into that wake. The workers are still woken when they
	// are given work; only the needless wake-ups go.
	// Measured 2026-12-23 on top of the setting above, switched every two seconds within one
	// run (SPURS_AB=wake): geometry jobs a second +23.9% parked, +26.4% driving. Alone, with
	// geometry still the limit, it changed nothing.
	{"PS3RECOMP_SPURS_WORKER_WAKE", "1"},

	// A lane of the geometry chain that has just run its part of a batch looks for the next
	// batch for this many microseconds before it goes to sleep, and the chain's walker looks
	// that long for the last lane to end. While the chain is behind the render job it runs
	// one 64-job batch after another, a few hundred microseconds each, and the sleep and
	// wake between two of them cost tens of microseconds on both sides. Only a thread that
	// has just worked spins, so an idle chain costs nothing.
	// Measured 2026-12-23 in free roam, switched every two seconds within one run
	// (SPURS_AB=spin): geometry jobs a second +2.4% (16 pairs of windows, every pair higher).
	// SPURS_JC_SPIN_US=0 turns it off.
	{"SPURS_JC_SPIN_US", "150"},

	// The Edge geometry job's triangle cull runs as our own host code (mnc_edge_cull_native.cpp)
	// instead of the translated SPU code; calls it does not cover still run translated.
	// Checked 2026-12-23 with MNC_EDGE_CULL=shadow, which runs both and compares every byte
	// the job can see: 19 million calls in free roam, no difference.
	// Measured the same day, switched every two seconds within one run (SPURS_AB=ncull):
	// geometry jobs a second +4.5% (160 pairs of windows).
	// MNC_EDGE_CULL=0 turns it off.
	{"MNC_EDGE_CULL", "native"},

	// Vertical blanks a second. The game asks for a flip and gets it at the next blank, so this many
	// frames a second are the most there can be. Its speed comes from its clock, not from the blanks
	// (mnc_game_clock.cpp).
	// Measured 2026-12-29 in a race with six cars, switched every two seconds within one run
	// (SPURS_AB=vblank): 1000 against 240, +7.0% +-2.0 frames a second parked, +4.1% +-2.1 driving; the
	// game's clock kept to real time, and 324 seconds of its sound had no gap.
	{"PS3RECOMP_VBLANK_HZ", "1000"},

	// Show a frame when the RSX side has drawn it, not when the game asks for it. The game
	// records its frame, flip included, in main memory and an SPU job turns it into RSX
	// commands later, so at the time of the call the buffer still holds an old frame or half
	// of the new one. Shown at once, the mission log lost its panel in about every other
	// present. With this on the flip travels in the game's list and is shown in its place.
	{"PS3RECOMP_GCM_FLIP_IN_LIST", "1"},

	// ---- What the game needs to run as it should. Without these it starts, but not as a game to play. ----

	// A window with our name on it, and the game's own shaders in it.
	{"PS3_TITLE", "mnc-la-ps3recomp"},
	{"PS3RECOMP_VK_WINDOW", "1"},
	{"PS3RECOMP_VK_GUEST_PROGRAMS", "1"},

	// SPU code that nobody has translated runs in an interpreter instead of being left out.
	{"SPU_INTERP_UNLIFTED", "1"},

	// SPU tasks on threads that stay, instead of a new thread for each.
	{"PS3RECOMP_SPU_TASK_POOL", "1"},

	// A plain store to the SPURS request line wakes the workers too, not only an SPU's.
	{"PS3RECOMP_SPURS_STORE_WAKE", "1"},

	// The game's speed comes from real time, so it is the same at any frame rate (mnc_game_clock.cpp). The next two
	// belong to it: one physics step for frames up to 20 ms (mnc_physics_steps.cpp), and as many plans a second for the
	// other drivers as on the console (mnc_driver_planner.cpp).
	{"MNC_GAME_CLOCK", "real"},
	{"MNC_PHYSICS_STEP_MS", "20"},
	{"MNC_DRIVER_PLAN_HZ", "30"},
};

// These take the place of the ones above where the game has few CPUs, FewCpus or less: a Steam Deck has four cores with
// two threads each. The settings above let threads look for their next piece of work for a while before
// they sleep, which saves the time to wake them up. That is right where a CPU is free for it. On a Deck there is none: such
// looking took 12 % of all its CPU time in a race (measured 2026-12-30), from the sound's thread, which then came too
// late for its blocks, and from the GPU, which shares one limit of power with the CPU.
constexpr int FewCpus = 8;
const RuntimeDefault fewCpuDefaults[] = {
	// Measured 2026-12-30 on a Deck in a race, switched every two seconds within one run (SPURS_AB=spin): 150
	// against 0, -4.3 % +-1.9 frames a second.
	{"SPURS_JC_SPIN_US", "0"},

	// The planner's jobs over four threads, as above, but the task manager's only while it paints a car (job
	// 0x00A69C00). All the time, that made the frames no faster here (-2.9 % +-1.7) and there was twice as much
	// silence in the sound, 6.9 against 3.4 of 160 seconds (one race each). Never, the paint held up the other jobs
	// while a race loaded: frames of up to 954 ms against 243 ms.
	{"SPURS_JC_SPREAD", "CFA880:4,CF4E80:4:A69C00"},

	// The same measurement (SPURS_AB=look) found no difference in frames a second for these two, -0.2 % +-2.1.
	{"SPURS_JC_SPREAD_SPIN_US", "0"},
	{"PS3RECOMP_ENG_DRAW_HELPER_SPINS", "0"},

	// Nor for this one (SPURS_AB=twait), -0.6 % +-1.7 between 200 and 0. Many tasks end within the first
	// moments, so a little of it stays.
	{"MNC_TASK_WAIT_SPIN_US", "30"},

	// How long a thread of the geometry chain looks for the next job before it gives up: 20 and 60 microseconds
	// usually. Measured 2026-12-30 on eight threads of a PC (SPURS_AB=calm): -1.5 % +-1.3 CPU time a frame, frames a
	// second +0.8 % +-1.2.
	{"SPURS_JC_AHEAD_IDLE_US", "5"},
	{"SPURS_JC_STREAM_IDLE_US", "15"},
};

// Sets one default unless the user already set the variable. True when it was set here.
bool
ApplyRuntimeDefault(const RuntimeDefault &entry)
{
	// The last argument 0 leaves a value the user set alone.
	return getenv(entry.name) == nullptr && setenv(entry.name, entry.value, 0) == 0;
}

// How many CPUs the game may use. 0 when the system does not say.
int
CountCpus()
{
	cpu_set_t allowed;
	return sched_getaffinity(0, sizeof allowed, &allowed) == 0 ? CPU_COUNT(&allowed) : 0;
}

// Sets each default the user has not already set. Runs once, at program load. Returns how many
// were set here.
long
ApplyRuntimeDefaults()
{
	const int cpus = CountCpus();
	const long forFewCpus = cpus > 0 && cpus <= FewCpus
								? std::count_if(std::begin(fewCpuDefaults), std::end(fewCpuDefaults), ApplyRuntimeDefault)
								: 0;
	return forFewCpus + std::count_if(std::begin(runtimeDefaults), std::end(runtimeDefaults), ApplyRuntimeDefault);
}

// Our own folder in the user's cache folder ($XDG_CACHE_HOME, else ~/.cache). Empty when neither
// variable is set.
std::string
CacheFolder()
{
	const char *cacheHome = getenv("XDG_CACHE_HOME");
	if (cacheHome != nullptr && *cacheHome != '\0')
	{
		return std::string(cacheHome) + "/mnc-la-ps3recomp";
	}
	const char *home = getenv("HOME");
	if (home != nullptr && *home != '\0')
	{
		return std::string(home) + "/.cache/mnc-la-ps3recomp";
	}
	return {};
}

// Keeps translated shaders from one launch to the next. The first time the game draws with a
// shader, the RSX thread turns it into SPIR-V, which takes 20 to 150 ms and holds the whole frame.
// The runtime can store the result, but only in a folder that exists already, and without one
// every launch stuttered through the same few hundred shaders again. PS3RECOMP_SPIRV_CACHE names
// another folder; an empty value turns the disk cache off. True when the default was set here.
bool
ApplyShaderCacheDefault()
{
	if (getenv("PS3RECOMP_SPIRV_CACHE") != nullptr)
	{
		return false;
	}
	const std::string cache = CacheFolder();
	if (cache.empty())
	{
		return false;
	}
	const std::string folder = cache + "/spirv";
	// A folder that cannot be made only costs the cache: the runtime then translates as before.
	std::error_code failed;
	std::filesystem::create_directories(folder, failed);
	return !failed && setenv("PS3RECOMP_SPIRV_CACHE", folder.c_str(), 0) == 0;
}

// Keeps the list of the pipelines the game has needed so far, pipelines.bin next to the shaders. The
// next launch makes them all behind the logos; without it each one is made at the first draw that
// needs it, and the first frame of a new scene needs up to 80. PS3RECOMP_PIPELINE_STORE names another
// file; an empty value turns it off. True when the default was set here.
bool
ApplyPipelineListDefault()
{
	const std::string cache = CacheFolder();
	if (getenv("PS3RECOMP_PIPELINE_STORE") != nullptr || cache.empty())
	{
		return false;
	}
	std::error_code failed;
	std::filesystem::create_directories(cache, failed);
	return !failed && setenv("PS3RECOMP_PIPELINE_STORE", (cache + "/pipelines.bin").c_str(), 0) == 0;
}

// Static initialisation runs before main(), so the runtime sees these values on its first
// getenv(). The results are kept only so the calls cannot be dropped.
const long appliedDefaults = ApplyRuntimeDefaults();
const bool appliedShaderCache = ApplyShaderCacheDefault();
const bool appliedPipelineList = ApplyPipelineListDefault();

} // namespace
