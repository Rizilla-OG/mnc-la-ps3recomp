// mnc: native triangle cull for the Edge geometry job (SPU job 0x91DB): the hooks.
//
// What the game does. Every mesh it draws goes through a geometry job on an SPU. The job
// unpacks the mesh, then culls it: it works out where each vertex lands on screen and drops
// the triangles that cannot be seen. Only the indexes of the triangles that are left go on to
// the RSX. The cull is one function of the job (job LS 0x83E0..0x92F4, called from the job's
// main function at LS 0x1144 and 0x18B4).
//
// Why replace it. In this port the job runs as machine-translated SPU code. The cull is a
// quarter of all the time the geometry threads work, and almost none of that is the cull's
// arithmetic: the translation spends it on moving the SPU's 128 registers through 16 host
// registers, on rebuilding SPU byte shuffles and on keeping the SPU's float rounding. The
// same cull written for the host needs a small fraction of that.
//
// How it is hooked. Nobody edits the translated code. The lifter is told to put two calls
// into the cull function (tools/spu_lifter.py --native-entry / --native-exit):
//   mnc_edge_cull_entry   first thing in the function. A nonzero result means "done": the
//                         function returns to the job's main function at once.
//   mnc_edge_cull_exit    just before the function returns, when the translated code ran.
//
// MNC_EDGE_CULL picks what the hooks do. Unset or 0: nothing, the translated cull runs
// (mnc_runtime_defaults.cpp sets "native" when the user set nothing).
//   native               the native cull runs in place of the translated one.
//   shadow               the translated cull runs and is what the game gets. The native cull
//                        runs on a copy of the same inputs and the two results are compared:
//                        the value returned and every byte of the local store outside the
//                        cull's own stack. Totals go to stderr every few seconds.
//   trace[:calls]        the translated cull runs; for the first calls (default 12) its
//                        arguments, its result and the local store ranges it changed are
//                        printed. This is how the description the native code is written
//                        from gets checked.
//   dump:dir[:every[:max]]  the translated cull runs; every "every"th call (default 97), up
//                        to "max" calls (default 300), the registers and the local store
//                        before and after it are written to dir/call_NNNNNN.bin, for
//                        checking the native cull offline. Those files are game data: they
//                        stay out of the repository.

#include "mnc_edge_cull_native.h"
#include "mnc_mesh_view.h"

#include <spu_context.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>

// The two hooks the translated job calls.
extern "C" int mnc_edge_cull_entry(spu_context *ctx);
extern "C" void mnc_edge_cull_exit(const spu_context *ctx);

// ps3recomp's in-run comparison (libs/spurs/cellSpurs.c, SPURS_AB=ncull) flips this while a
// run is measured: nonzero = let the translated cull run although MNC_EDGE_CULL=native.
extern "C" volatile int g_spu_native_cull_off;

namespace
{

constexpr uint32_t LocalStoreBytes = SPU_LS_SIZE;
constexpr uint32_t RegisterCount = 128u;

// How far below the caller's stack pointer the cull and what it calls may leave bytes behind
// (the cull's frame is 512 bytes; mnc: guess, the job keeps 8 KB of stack free below its
// main function, the vertex records of the captured calls end exactly there). Whatever lies
// in it is dead once the cull has returned, so it is left out of every comparison.
constexpr uint32_t DeadStackBytes = 0x2000u;
// The SPU ABI's link register slot in the caller's frame (stack pointer + 16): the lifted
// cull stores its return address there, the native one has no use for it.
constexpr uint32_t LinkAreaBytes = 0x20u;

enum class CullMode
{
	Off,
	Trace,
	Dump,
	Shadow,
	Native
};

// What MNC_EDGE_CULL asked for, read once.
struct CullSettings
{
	CullMode mode = CullMode::Off;
	uint32_t traceCalls = 12u;
	char dumpDirectory[512] = "";
	uint32_t dumpEvery = 97u;
	uint32_t dumpMax = 300u;
};

// A call of the translated cull that the exit hook will look at: the registers and the local
// store as they were on entry. One per thread, because every geometry thread runs its own job.
struct CallSnapshot
{
	bool pending = false;
	uint32_t callNumber = 0;
	std::unique_ptr<uint8_t[]> localStore; // LocalStoreBytes, allocated on first use
	u128 registers[RegisterCount];
};

thread_local CallSnapshot t_snapshot;

std::atomic<uint32_t> s_calls; // calls of the cull seen by the entry hook
std::atomic<uint32_t> s_dumped; // files written in dump mode
std::atomic<uint32_t> s_compared; // shadow: calls the native cull took
std::atomic<uint32_t> s_notHandled; // shadow: calls the native cull handed back
std::atomic<uint32_t> s_resultMismatches; // shadow: different return value
std::atomic<uint32_t> s_storeMismatches; // shadow: same return value, different local store
std::atomic<uint32_t> s_detailsPrinted; // shadow: mismatches described so far
std::atomic<uint64_t> s_nextTotalsNs; // shadow: when the totals are printed next

// Parses MNC_EDGE_CULL (see the top of this file).
CullSettings
ParseSettings()
{
	CullSettings settings;
	const char *text = getenv("MNC_EDGE_CULL");
	if (!text || !*text || !strcmp(text, "0"))
	{
		return settings;
	}
	if (!strcmp(text, "native"))
	{
		settings.mode = CullMode::Native;
	}
	else if (!strcmp(text, "shadow"))
	{
		settings.mode = CullMode::Shadow;
	}
	else if (!strncmp(text, "trace", 5))
	{
		settings.mode = CullMode::Trace;
		if (text[5] == ':')
		{
			settings.traceCalls = (uint32_t)strtoul(text + 6, nullptr, 0);
		}
	}
	else if (!strncmp(text, "dump:", 5))
	{
		settings.mode = CullMode::Dump;
		const char *directory = text + 5;
		const char *colon = strchr(directory, ':');
		const size_t length = colon ? (size_t)(colon - directory) : strlen(directory);
		if (length == 0 || length >= sizeof(settings.dumpDirectory))
		{
			fprintf(stderr, "[mnc-edge-cull] MNC_EDGE_CULL=dump: no usable directory, hooks off\n");
			settings.mode = CullMode::Off;
			return settings;
		}
		memcpy(settings.dumpDirectory, directory, length);
		settings.dumpDirectory[length] = 0;
		if (colon)
		{
			char *rest = nullptr;
			const uint32_t every = (uint32_t)strtoul(colon + 1, &rest, 0);
			settings.dumpEvery = every ? every : 1u;
			if (rest && *rest == ':')
			{
				settings.dumpMax = (uint32_t)strtoul(rest + 1, nullptr, 0);
			}
		}
	}
	else
	{
		fprintf(stderr, "[mnc-edge-cull] MNC_EDGE_CULL=%s not understood, hooks off\n", text);
		return settings;
	}
	fprintf(stderr, "[mnc-edge-cull] MNC_EDGE_CULL=%s\n", text);
	return settings;
}

const CullSettings &
Settings()
{
	static const CullSettings settings = ParseSettings();
	return settings;
}

// The arguments of a cull call, from the caller's registers.
EdgeCullCall
CallFromRegisters(const u128 *registers)
{
	EdgeCullCall call;
	for (uint32_t i = 0; i < 8u; i++)
	{
		call.argument[i] = registers[3u + i]._u32[0];
	}
	call.stackPointer = registers[1]._u32[0];
	return call;
}

// Keeps the registers and the local store of the call that is starting.
void
TakeSnapshot(const spu_context *ctx, uint32_t callNumber)
{
	CallSnapshot &snapshot = t_snapshot;
	if (!snapshot.localStore)
	{
		snapshot.localStore.reset(new uint8_t[LocalStoreBytes]);
	}
	memcpy(snapshot.localStore.get(), ctx->ls, LocalStoreBytes);
	memcpy(snapshot.registers, ctx->gpr, sizeof(snapshot.registers));
	snapshot.callNumber = callNumber;
	snapshot.pending = true;
}

// True for a local store address inside the stack the cull may have used and left behind,
// or in the link area just above it.
bool
IsDeadStack(uint32_t address, uint32_t stackPointer)
{
	const uint32_t lowest = stackPointer > DeadStackBytes ? stackPointer - DeadStackBytes : 0u;
	return address >= lowest && address < stackPointer + LinkAreaBytes;
}

// Walks the ranges in which two local stores differ, dead stack left out. Ranges closer than
// 32 bytes count as one. Calls report( first, bytes ) for each, at most maxRanges times.
// Result: the number of ranges found (it goes on counting past maxRanges).
template <typename Report>
uint32_t
ForEachDifference(const uint8_t *before, const uint8_t *after, uint32_t stackPointer, uint32_t maxRanges, Report report)
{
	// The usual case first, and fast: nothing differs outside the dead stack.
	const uint32_t deadFirst = stackPointer > DeadStackBytes ? stackPointer - DeadStackBytes : 0u;
	const uint32_t deadEnd = stackPointer + LinkAreaBytes < LocalStoreBytes ? stackPointer + LinkAreaBytes : LocalStoreBytes;
	if (deadFirst <= deadEnd && memcmp(before, after, deadFirst) == 0 && memcmp(before + deadEnd, after + deadEnd, LocalStoreBytes - deadEnd) == 0)
	{
		return 0;
	}
	uint32_t ranges = 0;
	uint32_t address = 0;
	while (address < LocalStoreBytes)
	{
		if (before[address] == after[address] || IsDeadStack(address, stackPointer))
		{
			address++;
			continue;
		}
		const uint32_t first = address;
		uint32_t last = address;
		for (uint32_t next = address + 1u; next < LocalStoreBytes && next - last <= 32u; next++)
		{
			if (before[next] != after[next] && !IsDeadStack(next, stackPointer))
			{
				last = next;
			}
		}
		if (ranges < maxRanges)
		{
			report(first, last - first + 1u);
		}
		ranges++;
		address = last + 1u;
	}
	return ranges;
}

// trace: prints what one call of the translated cull was given and what it changed.
void
ReportTrace(const spu_context *ctx, const CallSnapshot &snapshot)
{
	const EdgeCullCall call = CallFromRegisters(snapshot.registers);
	fprintf(stderr, "[mnc-edge-cull] trace call %u: r3..r10 = %08X %08X %08X %08X %08X %08X %08X %08X sp=%05X lr=%05X -> r3=%08X\n",
		snapshot.callNumber, call.argument[0], call.argument[1], call.argument[2], call.argument[3], call.argument[4],
		call.argument[5], call.argument[6], call.argument[7], call.stackPointer, snapshot.registers[0]._u32[0], ctx->gpr[3]._u32[0]);
	const uint8_t *after = ctx->ls;
	const uint32_t ranges = ForEachDifference(snapshot.localStore.get(), after, call.stackPointer, 24u,
		[after](uint32_t first, uint32_t bytes)
		{
			char head[3 * 16 + 1] = "";
			for (uint32_t i = 0; i < bytes && i < 16u; i++)
			{
				snprintf(head + 3u * i, 4, "%02X ", after[first + i]);
			}
			fprintf(stderr, "[mnc-edge-cull]   changed %05X +%u: %s\n", first, bytes, head);
		});
	fprintf(stderr, "[mnc-edge-cull]   %u changed range(s) outside the stack\n", ranges);
}

// dump: writes one call to a file. Layout: 8 bytes "MNCCULL1", then the 128 registers and the
// local store before the call, then the same after it; registers as the runtime keeps them.
void
WriteDump(const spu_context *ctx, const CallSnapshot &snapshot, const CullSettings &settings)
{
	const uint32_t number = s_dumped.fetch_add(1u);
	if (number >= settings.dumpMax)
	{
		return;
	}
	char path[640];
	snprintf(path, sizeof(path), "%s/call_%06u.bin", settings.dumpDirectory, number);
	FILE *file = fopen(path, "wb");
	if (!file)
	{
		fprintf(stderr, "[mnc-edge-cull] cannot write %s\n", path);
		return;
	}
	bool written = fwrite("MNCCULL1", 1, 8, file) == 8;
	written = written && fwrite(snapshot.registers, sizeof(snapshot.registers), 1, file) == 1;
	written = written && fwrite(snapshot.localStore.get(), LocalStoreBytes, 1, file) == 1;
	written = written && fwrite(ctx->gpr, sizeof(snapshot.registers), 1, file) == 1;
	written = written && fwrite(ctx->ls, LocalStoreBytes, 1, file) == 1;
	fclose(file);
	if (!written)
	{
		fprintf(stderr, "[mnc-edge-cull] short write on %s\n", path);
	}
}

// A clock for the shadow totals.
uint64_t
NowNs()
{
	timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
}

// shadow: runs the native cull on the snapshot and compares it with what the translated
// cull has just left in the real local store.
void
CompareWithNative(const spu_context *ctx, CallSnapshot &snapshot)
{
	const EdgeCullCall call = CallFromRegisters(snapshot.registers);
	uint8_t *nativeStore = snapshot.localStore.get();
	uint32_t nativeCount = 0;
	if (!EdgeCull_Run(nativeStore, call, &nativeCount))
	{
		s_notHandled.fetch_add(1u);
	}
	else
	{
		s_compared.fetch_add(1u);
		const uint32_t liftedCount = ctx->gpr[3]._u32[0];
		const uint8_t *liftedStore = ctx->ls;
		uint32_t firstAddress = 0, firstBytes = 0;
		const uint32_t ranges = ForEachDifference(nativeStore, liftedStore, call.stackPointer, 1u,
			[&firstAddress, &firstBytes](uint32_t first, uint32_t bytes)
			{
				firstAddress = first;
				firstBytes = bytes;
			});
		if (nativeCount != liftedCount)
		{
			s_resultMismatches.fetch_add(1u);
		}
		else if (ranges)
		{
			s_storeMismatches.fetch_add(1u);
		}
		if ((nativeCount != liftedCount || ranges) && s_detailsPrinted.fetch_add(1u) < 20u)
		{
			fprintf(stderr, "[mnc-edge-cull] MISMATCH call %u: returned %u, translated code %u; %u differing range(s), first %05X +%u; r3..r8 = %08X %08X %08X %08X %08X %08X\n",
				snapshot.callNumber, nativeCount, liftedCount, ranges, firstAddress, firstBytes, call.argument[0],
				call.argument[1], call.argument[2], call.argument[3], call.argument[4], call.argument[5]);
		}
	}
	const uint64_t now = NowNs();
	uint64_t due = s_nextTotalsNs.load();
	if (now >= due && s_nextTotalsNs.compare_exchange_strong(due, now + 5000000000ull))
	{
		fprintf(stderr, "[mnc-edge-cull] shadow: %u calls compared, %u wrong result, %u wrong local store, %u not handled\n",
			s_compared.load(), s_resultMismatches.load(), s_storeMismatches.load(), s_notHandled.load());
	}
}

} // namespace

// mnc: job 0x91DB LS 0x83E0, the cull function's entry (see the top of this file).
// Result: nonzero when the native cull has done the work and set r3; zero to let the
// translated function run.
int
mnc_edge_cull_entry(spu_context *ctx)
{
	const CullSettings &settings = Settings();
	if (settings.mode == CullMode::Off)
	{
		return 0;
	}
	if (settings.mode == CullMode::Native)
	{
		if (g_spu_native_cull_off)
		{
			return 0;
		}
		uint32_t visibleIndexCount = 0;
		if (!EdgeCull_Run(ctx->ls, CallFromRegisters(ctx->gpr), &visibleIndexCount))
		{
			return 0;
		}
		// The job's main function keeps the address of its descriptor in r80.
		constexpr uint32_t DescriptorBytes = 256u;
		const uint32_t descriptor = ctx->gpr[80]._u32[0];
		if (descriptor <= LocalStoreBytes - DescriptorBytes)
		{
			CheckOutsideMark(ctx->ls + descriptor, visibleIndexCount);
		}
		// It reads the count from the preferred word of r3.
		ctx->gpr[3]._u32[0] = visibleIndexCount;
		return 1;
	}
	const uint32_t callNumber = s_calls.fetch_add(1u);
	if (settings.mode == CullMode::Trace && callNumber >= settings.traceCalls)
	{
		return 0;
	}
	if (settings.mode == CullMode::Dump && (callNumber % settings.dumpEvery != 0 || s_dumped.load() >= settings.dumpMax))
	{
		return 0;
	}
	TakeSnapshot(ctx, callNumber);
	return 0;
}

// mnc: job 0x91DB LS 0x92F4, the cull function's return, reached only when the translated
// code ran. Looks at the call the entry hook kept, if it kept one.
void
mnc_edge_cull_exit(const spu_context *ctx)
{
	CallSnapshot &snapshot = t_snapshot;
	if (!snapshot.pending)
	{
		return;
	}
	snapshot.pending = false;
	const CullSettings &settings = Settings();
	switch (settings.mode)
	{
		case CullMode::Trace:
			ReportTrace(ctx, snapshot);
			break;
		case CullMode::Dump:
			WriteDump(ctx, snapshot, settings);
			break;
		case CullMode::Shadow:
			CompareWithNative(ctx, snapshot);
			break;
		default:
			break;
	}
}
