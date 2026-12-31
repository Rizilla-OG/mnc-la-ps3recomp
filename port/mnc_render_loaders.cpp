// mnc: native loaders for the render job (SPU job 0x7D4D): material values and shader effects.
//
// What the game does. The render job draws from data the PPU leaves in main memory. Before a draw it
// copies what it needs into its local store, and since that data is full of pointers into itself,
// it walks through the copy and turns every pointer into a local store address. Two functions do that:
//   job LS 0x4BF8   the values of a material: colors, factors and, for textures, the RSX words of each
//   job LS 0x5EB8   a shader effect: its techniques, passes and the tables of its parameters
//
// Why replace them. They run for nearly every draw, and the render job's thread is what the frame rate
// hangs on. The work is a copy and some additions. As translated SPU code every one of those additions
// loads a 16-byte register, turns it, adds, and merges the word back, and every copy is a DMA command
// written channel by channel.
//
// How they are hooked. The lifter puts two calls into each translated function (tools/spu_lifter.py
// --native-entry / --native-exit), as for the geometry submit (mnc_geometry_submit.cpp). An entry
// hook that returns nonzero has done the work. Everything unusual (a record that is not aligned, more
// than the scratch area holds, a pointer that leads out of the data) is found before anything the
// job still needs has been changed, and is left to the translated function.
//
// MNC_RENDER_LOADERS picks what the hooks do. Unset or 0: nothing, the translated code runs
// (mnc_runtime_defaults.cpp may set another default).
//   native   the native loaders run in place of the translated ones.
//   shadow   the translated code runs and is what the game gets. Every few calls the native loader
//            runs too, on a copy of the same local store, and both are compared byte for byte.
//            Totals go to stderr every few seconds.
// MNC_RENDER_LOADERS_TIME=1 measures how long the loads take, native and translated apart, and prints
// that every few seconds. With SPURS_AB=rload both kinds happen in one run.

#include "mnc_render_job.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iterator>
#include <memory>
#include <x86intrin.h>

// The hooks the translated job calls.
extern "C" int mnc_load_material_entry(spu_context *ctx);
extern "C" void mnc_load_material_exit(const spu_context *ctx);
extern "C" int mnc_load_effect_entry(spu_context *ctx);
extern "C" void mnc_load_effect_exit(const spu_context *ctx);

// ps3recomp's in-run comparison (libs/spurs/cellSpurs.c, SPURS_AB=rload) flips this while a run is
// measured: nonzero = let the translated code run although MNC_RENDER_LOADERS=native.
extern "C" volatile int g_spu_render_loaders_off;

using namespace RenderJob;

namespace
{

// A material record, 24 bytes in local store.
constexpr uint32_t MaterialValues = 0x0u; // address of the value table: a word for every value
constexpr uint32_t MaterialValueCount = 0x8u; // u16
constexpr uint32_t MaterialBytes = 0xAu; // u16: size of the block that holds table, types and values; 0 = no values
constexpr uint32_t MaterialTypes = 0xCu; // address of the types: a byte for every value, 0 = texture
constexpr uint32_t MaterialRecordBytes = 0x18u;

// A texture as the game keeps it in main memory: the word at 0x10 has the address of its RSX words.
constexpr uint32_t TextureRsxWords = 0x10u;
constexpr uint32_t TextureRsxBytes = 32u;
constexpr uint32_t MaxTextures = 16u; // the translated code keeps this many on its stack

// A shader effect: a 48-byte header, then the data all its pointers lead into.
constexpr uint32_t EffectHeaderBytes = 0x30u;
constexpr uint32_t EffectTechniques = 0x00u; // -> techniques, 16 bytes each, count (u16) at 0x04
constexpr uint32_t EffectParameters = 0x08u; // -> 32 bytes each, count at 0x0C
constexpr uint32_t EffectVertexPrograms = 0x10u; // -> 44 bytes each, count at 0x14
constexpr uint32_t EffectPixelPrograms = 0x18u; // -> 52 bytes each, count at 0x1C
constexpr uint32_t EffectData = 0x20u; // main memory address of the data, 0 once it is loaded
constexpr uint32_t EffectDataBytes = 0x24u;

// How far below the caller's stack pointer the translated code leaves bytes behind. Dead once it has returned.
constexpr uint32_t DeadStackBytes = 0x1000u;
constexpr uint32_t LinkAreaBytes = 0x20u; // it stores its return address above the stack pointer

// The free part of the job's scratch area.
struct Scratch
{
	uint32_t next;
	uint32_t limit;

	explicit Scratch(const uint8_t *localStore)
		: next(Load32(localStore + LsScratchNext)), limit(Load32(localStore + LsScratchLimit))
	{
	}

	// True when the area is inside the local store and that many more bytes fit.
	bool
	HasRoom(uint32_t bytes) const
	{
		return (next & 15u) == 0 && limit <= LocalStoreBytes && next <= limit && bytes <= limit - next;
	}
};

// True for a main memory address a DMA can start at without shifting the data.
bool
IsPlainSource(uint32_t address)
{
	return address >= FirstMainMemoryAddress && (address & 15u) == 0;
}

// mnc: job 0x7D4D LS 0x4BF8, loads the values of a material into the scratch area.
//
// localStore: the job's local store. material: address of the material's record in it.
// Result: false when the translated code has to do it; then only free scratch bytes have changed.
} // namespace

bool
RenderJob::LoadMaterial(uint8_t *localStore, uint32_t material)
{
	if ((material & 3u) != 0 || material > LocalStoreBytes - MaterialRecordBytes)
	{
		return false;
	}
	uint8_t *record = localStore + material;
	const uint32_t blockBytes = Load16(record + MaterialBytes);
	if (blockBytes == 0)
	{
		Store32(record + MaterialValues, 0);
		Store32(record + MaterialTypes, 0);
		return true;
	}

	const uint32_t blockAddress = Load32(record + MaterialValues);
	const uint32_t valueCount = Load16(record + MaterialValueCount);
	const uint32_t typesInBlock = Load32(record + MaterialTypes) - blockAddress;
	Scratch scratch(localStore);
	if (!IsPlainSource(blockAddress) || (blockBytes & 15u) != 0 || !scratch.HasRoom(blockBytes) || valueCount * 4u > blockBytes || typesInBlock > blockBytes || valueCount > blockBytes - typesInBlock)
	{
		return false;
	}
	const uint32_t blockStart = scratch.next;
	uint8_t *values = localStore + blockStart;
	const uint8_t *types = values + typesInBlock;
	memcpy(values, vm_base + blockAddress, blockBytes);
	scratch.next += blockBytes;

	// The original fetches the textures with two DMA lists, all first words and then all RSX words.
	// Main memory can be read directly here, so each texture is done at once.
	uint32_t textureCount = 0;
	for (uint32_t i = 0; i < valueCount; i++)
	{
		uint8_t *value = values + i * 4u;
		const uint32_t address = Load32(value);
		if (types[i] != 0)
		{
			Store32(value, address - blockAddress + blockStart);
			continue;
		}
		if (address == 0)
		{
			continue; // no texture set
		}
		if (++textureCount > MaxTextures || !IsPlainSource(address))
		{
			return false;
		}
		const uint32_t rsxWords = Load32(vm_base + address + TextureRsxWords);
		if (rsxWords == 0)
		{
			Store32(value, 0);
			continue;
		}
		if (!IsPlainSource(rsxWords) || !scratch.HasRoom(TextureRsxBytes))
		{
			return false;
		}
		memcpy(localStore + scratch.next, vm_base + rsxWords, TextureRsxBytes);
		Store32(value, scratch.next);
		scratch.next += TextureRsxBytes;
	}

	Store32(record + MaterialValues, blockStart);
	Store32(record + MaterialTypes, blockStart + typesInBlock);
	Store32(localStore + LsScratchNext, scratch.next);
	return true;
}

namespace
{

// The data of an effect while its pointers are turned into local store addresses.
class EffectBlock
{
  public:
	// blockStart, blockBytes: where the data is in the local store. blockAddress: where it came from.
	EffectBlock(uint8_t *localStoreBytes, uint32_t blockStart, uint32_t blockBytes, uint32_t blockAddress)
		: localStore(localStoreBytes), start(blockStart), bytes(blockBytes), delta(blockStart - blockAddress)
	{
	}

	// Turns the pointer at that place into a local store address; 0 stays 0.
	void
	Relocate(uint8_t *pointer) const
	{
		const uint32_t address = Load32(pointer);
		if (address != 0)
		{
			Store32(pointer, address + delta);
		}
	}

	// The records an already relocated pointer leads to. Result: null when they are not all inside
	// the data.
	uint8_t *
	Records(const uint8_t *pointer, uint32_t count, uint32_t recordBytes) const
	{
		const uint32_t offset = Load32(pointer) - start;
		if ((offset & 3u) != 0 || offset > bytes || count * recordBytes > bytes - offset)
		{
			return nullptr;
		}
		return localStore + start + offset;
	}

  private:
	uint8_t *localStore;
	uint32_t start;
	uint32_t bytes;
	uint32_t delta;
};

// The techniques of an effect and their passes. header: the effect's header in local store.
bool
RelocateTechniques(const EffectBlock &block, uint8_t *header)
{
	constexpr uint32_t TechniqueBytes = 16u;
	constexpr uint32_t PassBytes = 48u;

	block.Relocate(header + EffectTechniques);
	const uint32_t techniqueCount = Load16(header + EffectTechniques + 4u);
	if (techniqueCount == 0)
	{
		return true;
	}
	uint8_t *technique = block.Records(header + EffectTechniques, techniqueCount, TechniqueBytes);
	if (technique == nullptr)
	{
		return false;
	}
	for (uint32_t i = 0; i < techniqueCount; i++, technique += TechniqueBytes)
	{
		Store32(technique + 0x4, 0);
		block.Relocate(technique + 0x8);
		const uint32_t passCount = Load16(technique + 0xC);
		if (passCount == 0)
		{
			continue;
		}
		uint8_t *pass = block.Records(technique + 0x8, passCount, PassBytes);
		if (pass == nullptr)
		{
			return false;
		}
		for (uint32_t k = 0; k < passCount; k++, pass += PassBytes)
		{
			block.Relocate(pass + 0x04);
			block.Relocate(pass + 0x0C);
			block.Relocate(pass + 0x18);
			block.Relocate(pass + 0x20);
			block.Relocate(pass + 0x28);
		}
	}
	return true;
}

// One of the effect's three plain tables: records of one size, each with up to two pointers and
// maybe a word that starts as 0.
struct EffectTable
{
	uint32_t headerOffset; // the table's pointer in the header, its count (u16) is 4 bytes on
	uint32_t recordBytes;
	int clearedWord; // offset in the record, -1 = none
	int pointers[2]; // offsets in the record, -1 = none
};

constexpr EffectTable EffectTables[] = {
	{EffectParameters, 32u, -1, {0x18, -1}},
	{EffectVertexPrograms, 44u, 0x8, {0x4, -1}},
	{EffectPixelPrograms, 52u, 0x8, {0x4, 0x14}},
};

bool
RelocateTable(const EffectBlock &block, uint8_t *header, const EffectTable &table)
{
	uint8_t *tablePointer = header + table.headerOffset;
	block.Relocate(tablePointer);
	const uint32_t count = Load16(tablePointer + 4u);
	if (count == 0)
	{
		return true;
	}
	uint8_t *record = block.Records(tablePointer, count, table.recordBytes);
	if (record == nullptr)
	{
		return false;
	}
	for (uint32_t i = 0; i < count; i++, record += table.recordBytes)
	{
		if (table.clearedWord >= 0)
		{
			Store32(record + table.clearedWord, 0);
		}
		for (const int pointer : table.pointers)
		{
			if (pointer >= 0)
			{
				block.Relocate(record + pointer);
			}
		}
	}
	return true;
}

// mnc: job 0x7D4D LS 0x5EB8, loads a shader effect to the scratch position (the caller has set that
// to a slot of the job's effect cache).
//
// localStore: the job's local store. effectWord: address in it of the word with the effect's address.
// loadedAddress: receives the effect's local store address, which goes into that word too.
// Result: false when the translated code has to do it; then only free scratch bytes have changed.
} // namespace

bool
RenderJob::LoadEffect(uint8_t *localStore, uint32_t effectWord, uint32_t &loadedAddress)
{
	if ((effectWord & 3u) != 0 || effectWord >= LocalStoreBytes)
	{
		return false;
	}
	const uint32_t effectAddress = Load32(localStore + effectWord);
	if (effectAddress < FirstMainMemoryAddress)
	{
		loadedAddress = effectAddress;
		return true;
	}
	Scratch scratch(localStore);
	if (!IsPlainSource(effectAddress) || !scratch.HasRoom(EffectHeaderBytes))
	{
		return false;
	}
	const uint32_t headerStart = scratch.next;
	uint8_t *header = localStore + headerStart;
	memcpy(header, vm_base + effectAddress, EffectHeaderBytes);
	scratch.next += EffectHeaderBytes;

	const uint32_t dataAddress = Load32(header + EffectData);
	const uint32_t dataBytes = Load32(header + EffectDataBytes);
	if (!IsPlainSource(dataAddress) || dataBytes > LocalStoreBytes || !scratch.HasRoom((dataBytes + 15u) & ~15u))
	{
		return false;
	}
	const uint32_t copiedBytes = (dataBytes + 15u) & ~15u;
	memcpy(localStore + scratch.next, vm_base + dataAddress, copiedBytes);
	const EffectBlock block(localStore, scratch.next, copiedBytes, dataAddress);
	scratch.next += copiedBytes;

	if (!RelocateTechniques(block, header))
	{
		return false;
	}
	const auto relocate = [&block, header](const EffectTable &table)
	{ return RelocateTable(block, header, table); };
	if (!std::all_of(std::begin(EffectTables), std::end(EffectTables), relocate))
	{
		return false;
	}
	Store32(header + EffectData, 0);
	Store32(header + EffectDataBytes, 0);

	Store32(localStore + effectWord, headerStart);
	Store32(localStore + LsScratchNext, scratch.next);
	loadedAddress = headerStart;
	return true;
}

namespace
{

enum class LoaderMode
{
	Off,
	Shadow,
	Native
};

// Reads MNC_RENDER_LOADERS (see the top of this file).
LoaderMode
ParseMode()
{
	const char *text = getenv("MNC_RENDER_LOADERS");
	if (text == nullptr || *text == 0 || strcmp(text, "0") == 0)
	{
		return LoaderMode::Off;
	}
	if (strcmp(text, "native") == 0 || strcmp(text, "shadow") == 0)
	{
		fprintf(stderr, "[mnc-loaders] MNC_RENDER_LOADERS=%s\n", text);
		return *text == 'n' ? LoaderMode::Native : LoaderMode::Shadow;
	}
	fprintf(stderr, "[mnc-loaders] MNC_RENDER_LOADERS=%s not understood, hooks off\n", text);
	return LoaderMode::Off;
}

LoaderMode
Mode()
{
	static const LoaderMode mode = ParseMode();
	return mode;
}

// Which of the two loaders a shadow comparison is about.
enum Loader
{
	MaterialLoader,
	EffectLoader,
	LoaderCount
};

const char *const LoaderNames[LoaderCount] = {"materials", "effects"};

// What the comparisons of one loader have found so far.
struct ShadowTotals
{
	std::atomic<uint32_t> compared; // calls the native loader took
	std::atomic<uint32_t> notHandled; // calls it left to the translated code
	std::atomic<uint32_t> changedMeanwhile; // right before the translated code ran, different after it
	std::atomic<uint32_t> mismatches;
};

ShadowTotals s_totals[LoaderCount];
std::atomic<uint32_t> s_detailsPrinted; // mismatches described so far
std::atomic<uint64_t> s_nextTotalsNs; // when the totals are printed next

// shadow: the call the exit hook will look at. The render job runs on one thread at a time, but not
// always on the same one.
struct ShadowState
{
	bool pending = false;
	uint32_t callCount = 0;
	uint32_t argument = 0; // the function's one argument
	uint32_t stackPointer = 0;
	std::unique_ptr<uint8_t[]> localStore; // LocalStoreBytes as they were on entry, allocated on first use
	std::unique_ptr<uint8_t[]> earlyStore; // the same after the native loader ran on it, before the translated code did
};

thread_local ShadowState t_shadow[LoaderCount];

// Runs one of the native loaders on a local store. loadedAddress: receives the effect loader's result.
bool
RunLoader(Loader loader, uint8_t *localStore, uint32_t argument, uint32_t &loadedAddress)
{
	return loader == MaterialLoader ? LoadMaterial(localStore, argument) : LoadEffect(localStore, argument, loadedAddress);
}

// shadow: keeps the local store for the exit hook, for one call in five: a copy of it takes longer
// than the loader itself. The native loader also runs right here once, on a second copy: the PPU may
// change the data while the translated code works, and then only one of the two runs sees what it saw.
void
RememberCall(const spu_context *ctx, Loader loader)
{
	ShadowState &shadow = t_shadow[loader];
	shadow.pending = shadow.callCount++ % 5u == 0;
	if (!shadow.pending)
	{
		return;
	}
	if (shadow.localStore == nullptr)
	{
		shadow.localStore.reset(new uint8_t[LocalStoreBytes]);
		shadow.earlyStore.reset(new uint8_t[LocalStoreBytes]);
	}
	memcpy(shadow.localStore.get(), ctx->ls, LocalStoreBytes);
	memcpy(shadow.earlyStore.get(), ctx->ls, LocalStoreBytes);
	shadow.argument = ctx->gpr[3]._u32[0];
	shadow.stackPointer = ctx->gpr[1]._u32[0];
	uint32_t loadedAddress = 0;
	RunLoader(loader, shadow.earlyStore.get(), shadow.argument, loadedAddress);
}

// Compares the native loader's local store with the translated code's. Left out is what holds nothing
// once the function has returned: its stack, the scratch bytes behind the position (the translated
// code uses them on the way), and three words next to the position, stored along with it.
// Result: the first address that differs, or LocalStoreBytes.
uint32_t
FirstDifference(const uint8_t *native, const uint8_t *translated, uint32_t stackPointer)
{
	const uint32_t scratchNext = Load32(translated + LsScratchNext);
	const uint32_t scratchLimit = Load32(translated + LsScratchLimit);
	for (uint32_t block = 0; block < LocalStoreBytes; block += 256u)
	{
		if (memcmp(native + block, translated + block, 256) == 0)
		{
			continue;
		}
		for (uint32_t address = block; address < block + 256u; address++)
		{
			const bool deadStack = address + DeadStackBytes >= stackPointer && address < stackPointer + LinkAreaBytes;
			const bool freeScratch = address >= scratchNext && address < scratchLimit;
			const bool besidePosition = address >= LsScratchNext + 4u && address < LsScratchNext + 16u;
			if (native[address] != translated[address] && !deadStack && !freeScratch && !besidePosition)
			{
				return address;
			}
		}
	}
	return LocalStoreBytes;
}

// True once every five seconds, for whoever asks first.
bool
IsPrintDue()
{
	timespec time;
	clock_gettime(CLOCK_MONOTONIC, &time);
	const uint64_t now = static_cast<uint64_t>(time.tv_sec) * 1000000000ull + static_cast<uint64_t>(time.tv_nsec);
	uint64_t due = s_nextTotalsNs.load();
	return now >= due && s_nextTotalsNs.compare_exchange_strong(due, now + 5000000000ull);
}

void
PrintTotalsWhenDue()
{
	if (!IsPrintDue())
	{
		return;
	}
	for (uint32_t loader = 0; loader < LoaderCount; loader++)
	{
		const ShadowTotals &totals = s_totals[loader];
		fprintf(stderr, "[mnc-loaders] shadow %s: %u compared, %u wrong, %u changed by the game meanwhile, %u left to the translated code\n", LoaderNames[loader], totals.compared.load(), totals.mismatches.load(), totals.changedMeanwhile.load(), totals.notHandled.load());
	}
}

// shadow: runs the native loader on the copy of the local store and compares the outcome with what
// the translated code has just left behind.
void
CompareWithNative(const spu_context *ctx, Loader loader)
{
	ShadowState &shadow = t_shadow[loader];
	if (!shadow.pending)
	{
		return;
	}
	shadow.pending = false;
	uint8_t *localStore = shadow.localStore.get();
	uint32_t loadedAddress = 0;
	const bool handled = RunLoader(loader, localStore, shadow.argument, loadedAddress);
	ShadowTotals &totals = s_totals[loader];
	if (!handled)
	{
		totals.notHandled.fetch_add(1u);
	}
	else
	{
		totals.compared.fetch_add(1u);
		const uint32_t difference = FirstDifference(localStore, ctx->ls, shadow.stackPointer);
		const bool wrongResult = loader == EffectLoader && loadedAddress != ctx->gpr[3]._u32[0];
		if (difference != LocalStoreBytes && !wrongResult && FirstDifference(shadow.earlyStore.get(), ctx->ls, shadow.stackPointer) == LocalStoreBytes)
		{
			totals.changedMeanwhile.fetch_add(1u);
		}
		else if (difference != LocalStoreBytes || wrongResult)
		{
			totals.mismatches.fetch_add(1u);
			if (s_detailsPrinted.fetch_add(1u) < 20u)
			{
				fprintf(stderr, "[mnc-loaders] MISMATCH %s: local store %05X, argument %05X, result %05X, translated %05X\n", LoaderNames[loader], difference, shadow.argument, loadedAddress, ctx->gpr[3]._u32[0]);
			}
		}
	}
	PrintTotalsWhenDue();
}

// MNC_RENDER_LOADERS_TIME=1: time-stamp counter cycles spent in the loads since the last print.
struct LoadTimes
{
	std::atomic<uint64_t> calls;
	std::atomic<uint64_t> cycles;
};

LoadTimes s_times[LoaderCount][2]; // [1] = the native loader, [0] = the translated code
thread_local uint64_t t_translatedStart[LoaderCount]; // counter at the entry hook, 0 = not measured

bool
MeasuresTime()
{
	static const bool wanted = []
	{
		const char *text = getenv("MNC_RENDER_LOADERS_TIME");
		return text != nullptr && strcmp(text, "1") == 0;
	}();
	return wanted;
}

void
CountTime(Loader loader, bool native, uint64_t cycles)
{
	s_times[loader][native ? 1 : 0].calls.fetch_add(1u, std::memory_order_relaxed);
	s_times[loader][native ? 1 : 0].cycles.fetch_add(cycles, std::memory_order_relaxed);
	if (!IsPrintDue())
	{
		return;
	}
	for (uint32_t kind = 0; kind < LoaderCount; kind++)
	{
		for (uint32_t way = 0; way < 2; way++)
		{
			const uint64_t calls = s_times[kind][way].calls.exchange(0u);
			const uint64_t total = s_times[kind][way].cycles.exchange(0u);
			fprintf(stderr, "[mnc-loaders] time %s %s: %llu calls, %llu cycles each\n", LoaderNames[kind], way == 1 ? "native" : "translated", static_cast<unsigned long long>(calls), static_cast<unsigned long long>(calls != 0 ? total / calls : 0));
		}
	}
}

// What both entry hooks do. loadedAddress: receives the effect loader's result.
// Result: true when the native loader has done the work.
bool
EnterLoader(spu_context *ctx, Loader loader, uint32_t &loadedAddress)
{
	const LoaderMode mode = Mode();
	if (mode == LoaderMode::Off)
	{
		return false;
	}
	if (mode == LoaderMode::Shadow)
	{
		RememberCall(ctx, loader);
		return false;
	}
	const uint64_t start = MeasuresTime() ? __rdtsc() : 0;
	if (!g_spu_render_loaders_off && RunLoader(loader, ctx->ls, ctx->gpr[3]._u32[0], loadedAddress))
	{
		if (start != 0)
		{
			CountTime(loader, true, __rdtsc() - start);
		}
		return true;
	}
	t_translatedStart[loader] = start;
	return false;
}

// What both exit hooks do, after the translated code ran.
void
LeaveLoader(const spu_context *ctx, Loader loader)
{
	if (t_translatedStart[loader] != 0)
	{
		CountTime(loader, false, __rdtsc() - t_translatedStart[loader]);
		t_translatedStart[loader] = 0;
	}
	if (Mode() == LoaderMode::Shadow)
	{
		CompareWithNative(ctx, loader);
	}
}

} // namespace

// mnc: job 0x7D4D LS 0x4BF8, the material loader's entry.
// Result: nonzero when the native loader has done the work; zero to let the translated code run.
int
mnc_load_material_entry(spu_context *ctx)
{
	uint32_t unused = 0;
	return EnterLoader(ctx, MaterialLoader, unused) ? 1 : 0;
}

// mnc: job 0x7D4D LS 0x4C64, the material loader's return, when the translated code ran.
void
mnc_load_material_exit(const spu_context *ctx)
{
	LeaveLoader(ctx, MaterialLoader);
}

// mnc: job 0x7D4D LS 0x5EB8, the effect loader's entry. The result goes back in register 3.
// Result: nonzero when the native loader has done the work; zero to let the translated code run.
int
mnc_load_effect_entry(spu_context *ctx)
{
	uint32_t loadedAddress = 0;
	if (!EnterLoader(ctx, EffectLoader, loadedAddress))
	{
		return 0;
	}
	ctx->gpr[3]._u32[0] = loadedAddress;
	return 1;
}

// mnc: job 0x7D4D LS 0x5EFC, the effect loader's return, when the translated code ran.
void
mnc_load_effect_exit(const spu_context *ctx)
{
	LeaveLoader(ctx, EffectLoader);
}
