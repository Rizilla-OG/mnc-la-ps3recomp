// mnc: which stores of the game's PPU code are special from the start.
//
// Converted PPU code (tools/ppu_registers, ppu_memory_ops.h) stores to guest memory directly, unless a
// table of bits, one for each 128 byte line, says that a store there has to do more. The runtime sets the
// bit of every line an SPU reserves (spu_coherency.c). This file sets the ones that are known before the
// game runs:
//
// - The line of the RSX's control block. Storing its put word starts the RSX thread.
// - The first 4 KB. The game has nothing there; the runtime drops such a store, so that a stray one
//   through a null pointer cannot make later reads through one see anything but zeros.

#include <ppu_context.h>

#include "ppu_memory_ops.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>

// Where the runtime puts what it needs in guest memory; the control block is 0x2000 bytes in.
extern "C" uint32_t ppu_hle_inject_base;

namespace
{

constexpr uint32_t ControlBlockOffset = 0x2000;
constexpr uint32_t LineBytes = 128;
constexpr uint32_t DroppedBytes = 0x1000; // from address 0: the runtime drops stores there

// Makes stores to the line that holds this address take the long way.
void
MarkSpecial(uint32_t address)
{
	const uint32_t line = address / LineBytes;
	ppu_specialStoreLines[line / 32] |= 1u << (line % 32);
}

// Runs before main. No other thread is there yet, so the table needs no lock.
__attribute__((constructor)) void
MarkKnownSpecialLines()
{
	if (ppu_hle_inject_base + ControlBlockOffset != MEM_RSX_CONTROL)
	{
		fprintf(stderr, "[mnc] the RSX control block is at 0x%08X, but ppu_memory_ops.h was made for 0x%08X\n", ppu_hle_inject_base + ControlBlockOffset, MEM_RSX_CONTROL);
		abort();
	}
	MarkSpecial(MEM_RSX_CONTROL);
	for (uint32_t address = 0; address < DroppedBytes; address += LineBytes)
	{
		MarkSpecial(address);
	}
}

} // namespace

void
ppu_UnlistedJump(const ppu_context *context)
{
	static std::atomic<int> said{0};
	constexpr int SayMost = 20;
	if (said++ < SayMost)
	{
		fprintf(stderr, "[mnc] jump table without a case for 0x%08X: registers may be wrong from here on\n", static_cast<uint32_t>(context->ctr));
	}
}
