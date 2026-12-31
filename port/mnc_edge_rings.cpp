// mnc: more output rings for the Edge geometry job chain (SPU job 0x91DB), opt-in.
//
// What the game does. Its geometry jobs unpack and cull meshes on SPUs and write the visible
// indexes and vertexes into "output rings" in RSX memory. Each SPU that may run the chain owns
// one ring. A ring is described by a 128-byte line in a table the jobs read: where it starts
// and ends, where the next allocation goes, and the RSX label through which the RSX reports
// how far it has drawn. A job claims space in the ring of the SPU it runs on, and a ring
// serves one job at a time, in the order the jobs came off the chain.
//
// The rings are laid out once, at boot, by the geometry manager's setup function
// (EBOOT 0x00562D28). It takes an 8-byte table with one entry for each SPU and uses it twice:
// an SPU with a non-zero entry gets a ring, and the same table then goes to SPURS as the
// chain's priority table, where a non-zero entry lets that SPU run the chain. The game passes
// 00 00 06 06 00 00 00 00: two SPUs, two rings of 1 MB cut from one 2 MB block.
//
// Why change it. Two SPUs was the console's budget. In this port each SPU of the chain is a
// host thread and there are cores to spare, but threads that share a ring have to claim in
// chain order, so they queue behind each other: with three threads on each ring about a fifth
// of all the time spent in geometry jobs was that queue. More rings let more jobs claim side
// by side.
//
// What this file does. The setup function calls the import
// _cellSpursJobChainAttributeInitialize right after it has laid the rings out and before
// the chain exists, so no job has run yet. This file takes that import over. For that one call
// (recognised by its return address) it cuts the same 2 MB block into MNC_EDGE_RINGS equal
// rings for SPUs 0, 1, 2 and so on, gives each ring the RSX label the setup function had
// already reserved for that SPU, and sets those SPUs' entries in the table, so SPURS is told
// what the lines say. Then, as for every other caller, it passes the call on to ps3recomp's
// own handler. Nothing is allocated and no game code is replaced.
//
// MNC_EDGE_RINGS=<1..5> turns it on. Unset or 0 leaves the game's own layout. If anything
// about the layout is not what this file expects, it changes nothing and says so on stderr.
//
// Bigger rings. A job that finds its ring full waits until the RSX has drawn enough of it, so
// the size of the rings is how far the geometry jobs can run ahead of the RSX thread. The
// game's 2 MB is little for that: about a third of a frame. MNC_EDGE_RING_KB=<n> (with
// MNC_EDGE_RINGS) makes each ring n KB large and puts them all in the last 7 MB of the RSX's
// 256 MB of local memory. On the console the system keeps that part for itself and reports
// 249 MB to games, so nothing of the game is ever there; in this port it is ordinary memory
// that nobody uses. The game's own 2 MB block stays allocated and unused.

// The lifted code's own header (ppu_context and guest memory access), from the build's
// RECOMP_DIR.
#include <ppu_recomp.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>

// ps3recomp's import dispatcher (runtime/ppu/ppu_hle.cpp): a handler registered this way gets
// the caller's whole register context and runs in place of the plain handler of that import.
extern "C" void ps3_hle_register_ctx(uint32_t nid, const char *name, void (*handler)(ppu_context *));

// ps3recomp's handler for the import (libs/spurs/cellSpurs.c). It fills the attribute at
// attributeAddress and copies the eight priorities from priorityTableAddress. Result: 0 or
// a SPURS error code.
extern "C" int32_t _cellSpursJobChainAttributeInitialize(uint32_t jmRevision, uint32_t sdkRevision, uint64_t attributeAddress, uint64_t commandListAddress, uint32_t sizeJobDescriptor, uint32_t maxGrabbedJob, uint64_t priorityTableAddress, uint32_t maxContention);

namespace
{

// NID of _cellSpursJobChainAttributeInitialize.
constexpr uint32_t AttributeInitializeNid = 0x3548F483u;

// mnc: EBOOT 0x005632A8, the setup function's call to that import. A PPU call leaves the
// address of the next instruction in the link register, and that is what the handler sees.
constexpr uint64_t SetupCallReturnAddress = 0x005632ACu;

// Fields of the game's geometry manager object that the setup function has filled by then.
// Offsets from the object's start; each is a 32-bit big-endian word.
constexpr uint32_t ManagerLineTable = 0x00; // +0x00: address of the line table (below)
constexpr uint32_t ManagerRingMemory = 0x08; // +0x08: address of the block the rings are cut from
constexpr uint32_t ManagerCommandList = 0x2C; // +0x2C: address of the chain's command list

// The line table: a 128-byte line for the shared buffer, then one line for each SPU.
constexpr uint32_t LineBytes = 0x80;
constexpr uint32_t FirstSpuLine = 0x80;

// Fields of an SPU's line. 32-bit big-endian words unless noted; addresses are guest addresses.
constexpr uint32_t LineStart = 0x00; // +0x00: first byte of the ring
constexpr uint32_t LineStartOffset = 0x04; // +0x04: RSX offset of that byte
constexpr uint32_t LineEnd = 0x08; // +0x08: one past the ring's last byte; equal to the start = no ring
constexpr uint32_t LineCurrent = 0x0C; // +0x0C: where the next allocation goes
constexpr uint32_t LineLocation = 0x10; // +0x10: RSX location of the ring (0 = local memory)
constexpr uint32_t LineLabelAddress = 0x14; // +0x14: address of the ring's RSX label, 0 = no ring
constexpr uint32_t LineFreePointer = 0x18; // +0x18: last label value a job read (how far the RSX has drawn), 0 = none yet
constexpr uint32_t LineBytesAllocated = 0x20; // +0x20: 64-bit count of the bytes handed out so far

// The setup function lays out lines for SPU 0..4 and reserves five RSX labels in a row, one
// for each of them.
constexpr uint32_t SetupSpuCount = 5;

// RSX labels are 16 bytes apart in guest memory.
constexpr uint32_t LabelBytes = 0x10;

// The jobs round every request up to a multiple of 128 bytes, so a ring is cut to one too.
constexpr uint32_t RingAlignment = 0x80;

// The most a single job can ask a ring for. The ring allocator turns down a request larger
// than half its ring at once, and the shared buffer it would fall back on has no bytes in
// this game, so the mesh of such a job would be missing from the frame. A job builds its
// output in its 256 KB local store before it copies it out, and the job's own image takes the
// first 0x11300 bytes of that (its last fixed buffer sits at 0x11280, 128 bytes long).
// mnc: guess, that a job stages its whole output in local store. Its output transfers are
// all PUTs from local store and it calls the allocator once.
constexpr uint32_t LargestRequestBytes = 0x40000u - 0x11300u;

// RSX local memory as the guest sees it, and the part of it above what cellGcmGetConfiguration
// reports to a game (249 MB, 0x0F900000 bytes).
constexpr uint32_t LocalMemoryStart = 0xC0000000u;
constexpr uint32_t SystemLocalMemoryStart = 0xCF900000u;
constexpr uint32_t SystemLocalMemoryBytes = 0x00700000u;

// RSX location value of local memory, for LineLocation.
constexpr uint32_t LocationLocal = 0;

// What the setup function laid out, read back from the line table.
struct RingLayout
{
	uint32_t lineTable; // address of the line table
	uint32_t memoryStart; // first byte of the block all rings are cut from
	uint32_t memoryBytes; // size of that block
	uint32_t memoryStartOffset; // RSX offset of memoryStart
	uint32_t location; // RSX location of the block
	uint32_t firstLabelAddress; // address of SPU 0's RSX label; SPU n's is n labels further
	uint32_t ringCount; // rings the game set up
	uint8_t priority; // the table entry the game gives an SPU that runs the chain
};

// Address of the line of one SPU.
uint32_t
SpuLineAddress(uint32_t lineTable, uint32_t spuNumber)
{
	return lineTable + FirstSpuLine + spuNumber * LineBytes;
}

// Reads MNC_EDGE_RINGS: the number of rings wanted, or 0 to leave the game's layout alone.
uint32_t
WantedRingCount()
{
	const char *setting = getenv("MNC_EDGE_RINGS");
	const long count = setting != nullptr ? strtol(setting, nullptr, 10) : 0;
	if (count < 1 || count > static_cast<long>(SetupSpuCount))
	{
		if (setting != nullptr && count != 0)
		{
			fprintf(stderr, "[mnc] edge rings: MNC_EDGE_RINGS=%s is not 1..%u, the game's rings stay\n", setting, SetupSpuCount);
		}
		return 0;
	}
	return static_cast<uint32_t>(count);
}

// Reads MNC_EDGE_RING_KB: the size of each ring in bytes, or 0 to divide the game's own block.
uint32_t
WantedRingBytes(uint32_t ringCount)
{
	const char *setting = getenv("MNC_EDGE_RING_KB");
	const long kilobytes = setting != nullptr ? strtol(setting, nullptr, 10) : 0;
	if (kilobytes <= 0)
	{
		return 0;
	}
	if (kilobytes > static_cast<long>(SystemLocalMemoryBytes / 1024 / ringCount))
	{
		fprintf(stderr, "[mnc] edge rings: MNC_EDGE_RING_KB=%s: %u rings that large do not fit in %u KB, using %u KB\n", setting, ringCount, SystemLocalMemoryBytes / 1024, SystemLocalMemoryBytes / 1024 / ringCount);
		return (SystemLocalMemoryBytes / ringCount) & ~(RingAlignment - 1);
	}
	return (static_cast<uint32_t>(kilobytes) * 1024) & ~(RingAlignment - 1);
}

// Reads the layout the setup function made and checks that it is the one this file knows:
// lines back to back in one block, nothing allocated yet, a label for exactly the SPUs with a
// ring, the labels 16 bytes apart in SPU order, and a table entry for exactly those SPUs.
// manager is the geometry manager object, priorityTable the 8-byte table. Fills layout and
// returns true, or names what is different and returns false.
bool
ReadRingLayout(uint32_t manager, uint32_t priorityTable, RingLayout &layout)
{
	layout = RingLayout{};
	layout.lineTable = vm_read32(manager + ManagerLineTable);
	layout.memoryStart = vm_read32(manager + ManagerRingMemory);
	if (layout.lineTable == 0 || layout.memoryStart == 0)
	{
		fprintf(stderr, "[mnc] edge rings: no line table or no ring memory, the game's rings stay\n");
		return false;
	}

	uint32_t expectedStart = layout.memoryStart;
	for (uint32_t spuNumber = 0; spuNumber < SetupSpuCount; spuNumber++)
	{
		const uint32_t line = SpuLineAddress(layout.lineTable, spuNumber);
		const uint32_t start = vm_read32(line + LineStart);
		const uint32_t end = vm_read32(line + LineEnd);
		const uint32_t labelAddress = vm_read32(line + LineLabelAddress);
		const bool hasRing = end > start;
		const bool untouched = vm_read32(line + LineCurrent) == start && vm_read32(line + LineFreePointer) == 0 && vm_read64(line + LineBytesAllocated) == 0;
		if (start != expectedStart || end < start || !untouched)
		{
			fprintf(stderr, "[mnc] edge rings: SPU %u line is not a fresh ring at 0x%08X (start 0x%08X end 0x%08X), the game's rings stay\n", spuNumber, expectedStart, start, end);
			return false;
		}
		if (hasRing != (labelAddress != 0) || hasRing != (vm_read8(priorityTable + spuNumber) != 0))
		{
			fprintf(stderr, "[mnc] edge rings: SPU %u ring, label and priority do not agree, the game's rings stay\n", spuNumber);
			return false;
		}
		if (spuNumber == 0)
		{
			layout.memoryStartOffset = vm_read32(line + LineStartOffset);
		}
		if (hasRing)
		{
			// Every ring's label must sit where "SPU 0's label plus 16 bytes an SPU" puts it.
			const uint32_t firstLabelAddress = labelAddress - spuNumber * LabelBytes;
			if (layout.ringCount != 0 && firstLabelAddress != layout.firstLabelAddress)
			{
				fprintf(stderr, "[mnc] edge rings: the labels are not 16 bytes apart in SPU order, the game's rings stay\n");
				return false;
			}
			layout.firstLabelAddress = firstLabelAddress;
			layout.location = vm_read32(line + LineLocation);
			layout.priority = vm_read8(priorityTable + spuNumber);
			layout.ringCount++;
		}
		expectedStart = end;
	}
	layout.memoryBytes = expectedStart - layout.memoryStart;
	if (layout.ringCount == 0)
	{
		fprintf(stderr, "[mnc] edge rings: the game set up no ring, nothing to divide\n");
		return false;
	}
	return true;
}

// Cuts the block into ringCount equal rings for SPU 0..ringCount-1 and writes the lines, the
// labels and the priority table the way the setup function does for an SPU with a ring: ring
// empty, nothing read from the label yet, the label holding the ring's end. SPUs past
// ringCount get an empty line at the end of the last ring, no label and priority 0, as the
// setup function leaves an SPU without a ring.
void
WriteRings(const RingLayout &layout, uint32_t priorityTable, uint32_t ringCount, uint32_t ringBytes)
{
	for (uint32_t spuNumber = 0; spuNumber < SetupSpuCount; spuNumber++)
	{
		const bool hasRing = spuNumber < ringCount;
		const uint32_t ringsBefore = hasRing ? spuNumber : ringCount;
		const uint32_t start = layout.memoryStart + ringsBefore * ringBytes;
		const uint32_t end = hasRing ? start + ringBytes : start;
		const uint32_t labelAddress = layout.firstLabelAddress + spuNumber * LabelBytes;
		const uint32_t line = SpuLineAddress(layout.lineTable, spuNumber);

		vm_write32(line + LineStart, start);
		vm_write32(line + LineStartOffset, layout.memoryStartOffset + (start - layout.memoryStart));
		vm_write32(line + LineEnd, end);
		vm_write32(line + LineCurrent, start);
		vm_write32(line + LineLocation, layout.location);
		vm_write32(line + LineLabelAddress, hasRing ? labelAddress : 0);
		vm_write32(line + LineFreePointer, 0);
		vm_write64(line + LineBytesAllocated, 0);

		// The setup function stores the line's end in each of its five labels, ring or not.
		vm_write32(labelAddress, end);
		vm_write8(priorityTable + spuNumber, hasRing ? layout.priority : 0);
	}
}

// Divides the geometry rings when this is the setup function's call and MNC_EDGE_RINGS asks
// for it. ctx is the caller's context at the import: r31 holds the geometry manager object,
// r6 the chain's command list and r9 the priority table.
void
DivideEdgeRings(const ppu_context *ctx)
{
	const uint32_t wantedRingCount = WantedRingCount();
	if (wantedRingCount == 0)
	{
		return;
	}

	const uint32_t manager = static_cast<uint32_t>(ctx->gpr[31]);
	const uint32_t commandList = static_cast<uint32_t>(ctx->gpr[6]);
	const uint32_t priorityTable = static_cast<uint32_t>(ctx->gpr[9]);
	if (manager == 0 || priorityTable == 0 || vm_read32(manager + ManagerCommandList) != commandList)
	{
		fprintf(stderr, "[mnc] edge rings: the call at 0x%08llX is not the geometry manager's, the game's rings stay\n", static_cast<unsigned long long>(ctx->lr - 4));
		return;
	}

	RingLayout layout;
	if (!ReadRingLayout(manager, priorityTable, layout))
	{
		return;
	}

	const uint32_t ownRingBytes = WantedRingBytes(wantedRingCount);
	if (ownRingBytes != 0)
	{
		if (layout.location != LocationLocal || layout.memoryStart - layout.memoryStartOffset != LocalMemoryStart)
		{
			fprintf(stderr, "[mnc] edge rings: the game's rings are not in RSX local memory, they stay\n");
			return;
		}
		// From here on the block to cut is the system's part of local memory.
		layout.memoryStart = SystemLocalMemoryStart;
		layout.memoryStartOffset = SystemLocalMemoryStart - LocalMemoryStart;
		layout.memoryBytes = ownRingBytes * wantedRingCount;
	}

	const uint32_t ringBytes = (layout.memoryBytes / wantedRingCount) & ~(RingAlignment - 1);
	if (ringBytes < 2 * LargestRequestBytes)
	{
		fprintf(stderr, "[mnc] edge rings: %u rings of %u bytes could turn a job's request down, the game's rings stay\n", wantedRingCount, ringBytes);
		return;
	}

	WriteRings(layout, priorityTable, wantedRingCount, ringBytes);
	fprintf(stderr, "[mnc] edge rings: %u rings of %u KB for SPU 0..%u in the %u KB block at 0x%08X (the game set up %u)\n", wantedRingCount, ringBytes / 1024, wantedRingCount - 1, layout.memoryBytes / 1024, layout.memoryStart, layout.ringCount);
}

// The import handler. Every job chain attribute the game initializes comes through here;
// only the geometry manager's gets its rings divided first. Arguments arrive in r3..r10 in
// the order of the handler's parameters, the result goes back in r3, sign-extended like any
// 32-bit PPU result.
void
AttributeInitialize(ppu_context *ctx)
{
	if (ctx->lr == SetupCallReturnAddress)
	{
		DivideEdgeRings(ctx);
	}

	const int32_t result = _cellSpursJobChainAttributeInitialize(static_cast<uint32_t>(ctx->gpr[3]), static_cast<uint32_t>(ctx->gpr[4]), ctx->gpr[5], ctx->gpr[6], static_cast<uint32_t>(ctx->gpr[7]), static_cast<uint32_t>(ctx->gpr[8]), ctx->gpr[9], static_cast<uint32_t>(ctx->gpr[10]));
	ctx->gpr[3] = static_cast<uint64_t>(static_cast<int64_t>(result));
}

// Takes the import over when the program loads, before any guest code runs. The dispatcher's
// table is plain zero-initialized data, so registering from a static initializer is safe.
const int registered = []()
{
	ps3_hle_register_ctx(AttributeInitializeNid, "_cellSpursJobChainAttributeInitialize", AttributeInitialize);
	return 0;
}();

} // namespace
