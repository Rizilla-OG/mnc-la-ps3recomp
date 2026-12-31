// mnc: SPU task programs this port lifts its own way.
//
// ps3recomp's project template finds every SPU program inside the EBOOT, translates ("lifts") it to C
// with one set of options, and registers it by the fingerprint of its bytes. When the game starts a
// task, the runtime looks the fingerprint up and runs the C code. For a program that holds the
// frame up, this port makes its own translation with better options and registers it here in the
// place of the template's. mnc_spu_tasks.cmake builds it.
//
// The collision task (fingerprint 0x50619AB3E3BE50B7, "mctask_5061")
//
// Every physics step the main thread starts six of these tasks and writes the list of pairs of
// objects that may touch. The tasks take pairs off the list under a lock, work out where they touch,
// and end when the list is empty. The main thread waits for all six, twice a frame.
//
// The game's own number of pairs that a task takes at a time is 2, but the program rounds that up to 4. A
// step in a race has seven or eight pairs, each up to a millisecond of work here, so two tasks got
// all of them and four found nothing: a step took 2.8 ms with 5.3 ms of work to share among six.
// The port's translation leaves the rounding out (one instruction, spu_lifter.py --replace at
// 0x7A88), so that the pairs spread over all six tasks. Which task gets which pair was a matter of
// timing on the console too, and the work on a pair is the same.
//
// It also keeps SPU registers in C locals (--gpr-locals) and does float math in the SPU's own
// rounding mode (SPU_RZ_FLOAT), which is faster and gives the same bits.
//
// Measured 2026-12-27 in a race, switched every two seconds within one run (SPURS_AB=alt): geometry
// jobs a second +13.5% +-0.5, and the main thread's wait for the tasks fell from 29% of its time to 19%.
//
// The unzip task (fingerprint 0x0EF35DA8F0E075E7, "mctask_0ef3")
//
// Unpacks the data the game streams from the disc. The port's translation keeps registers in C locals and
// asks the native decoding loop first (mnc_inflate.cpp).

#include <spu_workload.h>

#include <cstdint>

// The translated programs: the entry point of each, and the function that enters its code addresses into the
// table for indirect branches of the image that is being registered.
extern "C" void mctask_5061_spu_func_00003078(spu_context *context);
extern "C" void mctask_5061_spu_recomp_register(void);
extern "C" void mctask_0ef3_spu_func_000030A8(spu_context *context);
extern "C" void mctask_0ef3_spu_recomp_register(void);

// The runtime (runtime/spu): starts the branch table of an image; 0 ends it.
extern "C" void spu_begin_image(int imageId);

namespace
{

// Numbers of our own for the images. The lifted jobs count up from 1, and the template takes numbers
// from the program's hash, which are far larger.
constexpr int CollisionTaskImage = 60;
constexpr int UnzipTaskImage = 61;

// Fingerprints of the original programs: of the whole ELF file, and of its code segment alone.
constexpr uint64_t CollisionTaskFile = 0x50619AB3E3BE50B7ull;
constexpr uint64_t CollisionTaskCode = 0xE2AED2CB36EEC4D2ull;
constexpr uint64_t UnzipTaskFile = 0x0EF35DA8F0E075E7ull;
constexpr uint64_t UnzipTaskCode = 0xF44E8B09CE7BCA19ull;

// Registers the port's own translations when the program loads, before the game starts any task.
__attribute__((constructor)) void
RegisterTasks()
{
	spu_begin_image(CollisionTaskImage);
	mctask_5061_spu_recomp_register();
	spu_workload_register_img_preferred(CollisionTaskFile, mctask_5061_spu_func_00003078, CollisionTaskImage, "mctask_5061");
	spu_workload_register_img_preferred(CollisionTaskCode, mctask_5061_spu_func_00003078, CollisionTaskImage, "mctask_5061.text");

	spu_begin_image(UnzipTaskImage);
	mctask_0ef3_spu_recomp_register();
	spu_workload_register_img_preferred(UnzipTaskFile, mctask_0ef3_spu_func_000030A8, UnzipTaskImage, "mctask_0ef3");
	spu_workload_register_img_preferred(UnzipTaskCode, mctask_0ef3_spu_func_000030A8, UnzipTaskImage, "mctask_0ef3.text");
	spu_begin_image(0);
}

} // namespace
