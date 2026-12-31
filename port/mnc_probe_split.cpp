// mnc: shares the traffic's probes out evenly over the jobs that work on them.
//
// What the game does. Cars and people of the traffic ask for probes, "what is the ground like there" and the like.
// Once a frame the main thread hands all of them to eight SPU jobs, goes on with other work, and later waits until
// all eight are done. Each job gets an eighth of the probes, rounded down, and the last one also gets what is
// left over: of 15 probes seven jobs do one each and the last one does eight. So seven jobs are soon done and the main
// thread waits for the last, which took 1.0 to 1.6 ms at 200 frames a second.
//
// What we do. No job gets more than one probe more than another. The probes, their order in memory and what is
// done with each stay the same; every probe has its own place for the answer, and the game already lets
// eight jobs work at the same time. There are two kinds of probes, each with its own list, and what is left over of
// the second kind goes to the jobs that got nothing extra of the first.
//
// MNC_PROBE_SPLIT=0 leaves the game's own split.
//
// How it gets called: the linker's --wrap option (mnc_probe_split.cmake) sends every call to the lifted function
// below to ours.

#include "mnc_lifted_calls.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>

// Starts the eight jobs.
void StartProbeJobs(ppu_context *ctx) __asm__("__wrap__Z13func_005FB568P11ppu_context");
void LiftedStartProbeJobs(ppu_context *ctx) __asm__("__real__Z13func_005FB568P11ppu_context");

// For SPURS_AB=probes, a comparison in one run: nonzero = the game's own split. In the runtime (cellSpurs.c).
extern "C" volatile int g_ppu_probe_split_off;

namespace
{

// The eight jobs' descriptions lie one after the other at the start of the object that keeps the probes.
constexpr uint32_t Jobs = 8;
constexpr uint32_t JobBytes = 0xB0;

// One kind of probes: where a job's description has its share, and the size of a probe.
struct ProbeKind
{
	uint32_t first; // offset of the address of the job's first probe
	uint32_t count; // offset of the number of its probes
	uint32_t bytes; // from one probe to the next
};
constexpr ProbeKind FirstKind = {0x48, 0x98, 0x9D0};
constexpr ProbeKind SecondKind = {0x4C, 0x9C, 0x9E0};

// Shares one kind out again. extraFrom is the job that gets the first of the probes left over; the result is the job
// after the last one that got one. A list that is not in one piece stays as it is.
uint32_t
ShareOut(const uint32_t jobs, const ProbeKind &kind, const uint32_t extraFrom)
{
	const uint32_t list = vm_read32(jobs + kind.first);
	uint32_t total = 0;
	for (uint32_t job = 0; job < Jobs; job++)
	{
		const uint32_t description = jobs + job * JobBytes;
		const uint32_t count = vm_read32(description + kind.count);
		if (count != 0 && vm_read32(description + kind.first) != list + total * kind.bytes)
		{
			return extraFrom;
		}
		total += count;
	}

	const uint32_t leftOver = total % Jobs;
	uint32_t next = 0;
	for (uint32_t job = 0; job < Jobs; job++)
	{
		const uint32_t description = jobs + job * JobBytes;
		const uint32_t count = total / Jobs + ((job + Jobs - extraFrom) % Jobs < leftOver ? 1 : 0);
		vm_write32(description + kind.first, list + next * kind.bytes);
		vm_write32(description + kind.count, count);
		next += count;
	}
	return (extraFrom + leftOver) % Jobs;
}

bool
IsWanted()
{
	const char *const setting = getenv("MNC_PROBE_SPLIT");
	return setting == nullptr || strcmp(setting, "0") != 0;
}

} // namespace

// mnc: EBOOT 0x005FB568, starts the eight probe jobs. r3 = the object that keeps the probes.
void
StartProbeJobs(ppu_context *ctx)
{
	static const bool isWanted = IsWanted();
	if (isWanted && g_ppu_probe_split_off == 0)
	{
		const uint32_t jobs = static_cast<uint32_t>(ctx->gpr[3]);
		const uint32_t nextJob = ShareOut(jobs, FirstKind, 0);
		ShareOut(jobs, SecondKind, nextJob);
	}
	LiftedStartProbeJobs(ctx);
}
