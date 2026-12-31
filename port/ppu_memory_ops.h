/*
ppu_memory_ops.h: how translated PPU code reads and writes guest memory.

ps3recomp's own forms (ppu_recomp.h) test every access for all that can be special about an address: the
null page, the end of the mapping, the raw SPU registers, two words of the RSX's control block, a line an
SPU has reserved, several debug aids, and whether the address is aligned. That came to about 17 machine
instructions for a store the PS3 does in one.

This port can do with much less:
- All 4 GB of guest addresses are backed by host memory, so no access has to be kept from being made.
  Reading the null page gives zeros, as before (only without a line in the log).
- The game starts no raw SPUs, so no register of one is ever read.
- x86 reads and writes a misaligned address with the same instruction as an aligned one.
- What is special about storing depends on the address alone and changes rarely. One bit for each 128 byte
  line of guest memory says whether a store there has to take the long way (ppu_specialStoreLines). It
  is set for lines an SPU has reserved, the line of the RSX's put word and the null page.
- The stack holds none of these. An SPU could reserve a line there; spu_coherency.c reports it if it
  ever does.
- The only load that does more than read is one of the RSX's reference word, 32 bits wide.

A load or store goes to memory exactly once and in the order written (volatile), because other threads
and the SPUs read and write the same memory. Up to 8 bytes at an aligned address are read or written in one
piece, as on the PS3.

tools/ppu_registers includes this file in the code it converts, and names the forms: vm_plain_* for
addresses off the stack pointer (r1) and loads off the table of contents (r2), vm_*_at for a register and a
fixed distance. A register and a distance are added without wrapping at 4 GB: that would only happen within
32 KB of address 0, where the game has nothing.
*/
#ifndef PPU_MEMORY_OPS_H
#define PPU_MEMORY_OPS_H

#include <stdint.h>

#define MEM_INLINE static inline __attribute__((always_inline))

// The long way, in the runtime (runtime/ppu/ppu_loader.cpp). The names are in parentheses because the
// translator's code has macros of the same names.
extern "C"
{
	uint32_t(vm_read32)(uint64_t address);
	void(vm_write8)(uint64_t address, uint8_t value);
	void(vm_write16)(uint64_t address, uint16_t value);
	void(vm_write32)(uint64_t address, uint32_t value);
	void(vm_write64)(uint64_t address, uint64_t value);
}

// One bit for each line of guest memory: nonzero = a store there takes vm_write*. Bit n of the word
// for each 4 KB. The runtime sets it (runtime/spu/spu_coherency.c), the port adds its own at the start
// (mnc_guest_memory.cpp).
extern "C" uint32_t ppu_specialStoreLines[1u << 20];

// mnc: the RSX's control block: the runtime puts it at a fixed address. mnc_guest_memory.cpp checks that.
constexpr uint32_t MEM_RSX_CONTROL = 0x20002000u;
constexpr uint32_t MEM_RSX_REFERENCE = MEM_RSX_CONTROL + 8u; // the word that vm_read32 does more for

// Memory that may be misaligned, and may be the same as anything else.
typedef uint16_t memWord16_t __attribute__((aligned(1), may_alias));
typedef uint32_t memWord32_t __attribute__((aligned(1), may_alias));
typedef uint64_t memWord64_t __attribute__((aligned(1), may_alias));

// Where `distance` bytes after the guest address in `base` are. Only the low half of a register counts.
MEM_INLINE uint8_t *
Mem_At(uint8_t *memory, uint64_t base, int64_t distance)
{
	return memory + static_cast<uint32_t>(base) + distance;
}

// Whether a store at this address has to take the long way.
MEM_INLINE bool
Mem_IsSpecial(uint64_t base, int64_t distance)
{
	const uint32_t address = static_cast<uint32_t>(base + static_cast<uint64_t>(distance));
	const uint32_t lines = __atomic_load_n(&ppu_specialStoreLines[address >> 12], __ATOMIC_RELAXED);
	return __builtin_expect((lines >> ((address >> 7) & 31u)) & 1u, 0);
}

MEM_INLINE uint8_t
Mem_Read8(uint8_t *memory, uint64_t base, int64_t distance)
{
	return *static_cast<const volatile uint8_t *>(Mem_At(memory, base, distance));
}

MEM_INLINE uint16_t
Mem_Read16(uint8_t *memory, uint64_t base, int64_t distance)
{
	return __builtin_bswap16(*reinterpret_cast<const volatile memWord16_t *>(Mem_At(memory, base, distance)));
}

// For addresses that cannot be the RSX's reference word.
MEM_INLINE uint32_t
Mem_ReadPlain32(uint8_t *memory, uint64_t base, int64_t distance)
{
	return __builtin_bswap32(*reinterpret_cast<const volatile memWord32_t *>(Mem_At(memory, base, distance)));
}

MEM_INLINE uint32_t
Mem_Read32(uint8_t *memory, uint64_t base, int64_t distance)
{
	const uint32_t address = static_cast<uint32_t>(base + static_cast<uint64_t>(distance));
	if (__builtin_expect(address == MEM_RSX_REFERENCE, 0))
		return (vm_read32)(address);
	return Mem_ReadPlain32(memory, base, distance);
}

MEM_INLINE uint64_t
Mem_Read64(uint8_t *memory, uint64_t base, int64_t distance)
{
	return __builtin_bswap64(*reinterpret_cast<const volatile memWord64_t *>(Mem_At(memory, base, distance)));
}

// Stores to addresses that cannot be special.
MEM_INLINE void
Mem_WritePlain8(uint8_t *memory, uint64_t base, int64_t distance, uint8_t value)
{
	*static_cast<volatile uint8_t *>(Mem_At(memory, base, distance)) = value;
}

MEM_INLINE void
Mem_WritePlain16(uint8_t *memory, uint64_t base, int64_t distance, uint16_t value)
{
	*reinterpret_cast<volatile memWord16_t *>(Mem_At(memory, base, distance)) = __builtin_bswap16(value);
}

MEM_INLINE void
Mem_WritePlain32(uint8_t *memory, uint64_t base, int64_t distance, uint32_t value)
{
	*reinterpret_cast<volatile memWord32_t *>(Mem_At(memory, base, distance)) = __builtin_bswap32(value);
}

MEM_INLINE void
Mem_WritePlain64(uint8_t *memory, uint64_t base, int64_t distance, uint64_t value)
{
	*reinterpret_cast<volatile memWord64_t *>(Mem_At(memory, base, distance)) = __builtin_bswap64(value);
}

// Stores to any address.
MEM_INLINE void
Mem_Write8(uint8_t *memory, uint64_t base, int64_t distance, uint8_t value)
{
	if (Mem_IsSpecial(base, distance))
		(vm_write8)(base + static_cast<uint64_t>(distance), value);
	else
		Mem_WritePlain8(memory, base, distance, value);
}

MEM_INLINE void
Mem_Write16(uint8_t *memory, uint64_t base, int64_t distance, uint16_t value)
{
	if (Mem_IsSpecial(base, distance))
		(vm_write16)(base + static_cast<uint64_t>(distance), value);
	else
		Mem_WritePlain16(memory, base, distance, value);
}

MEM_INLINE void
Mem_Write32(uint8_t *memory, uint64_t base, int64_t distance, uint32_t value)
{
	if (Mem_IsSpecial(base, distance))
		(vm_write32)(base + static_cast<uint64_t>(distance), value);
	else
		Mem_WritePlain32(memory, base, distance, value);
}

MEM_INLINE void
Mem_Write64(uint8_t *memory, uint64_t base, int64_t distance, uint64_t value)
{
	if (Mem_IsSpecial(base, distance))
		(vm_write64)(base + static_cast<uint64_t>(distance), value);
	else
		Mem_WritePlain64(memory, base, distance, value);
}

// Every translated function starts with this line: it keeps the place of guest memory at hand.
#undef PPU_MM_SNAP
#define PPU_MM_SNAP                       \
	uint8_t *const guestMemory = vm_base; \
	(void)guestMemory;

#undef vm_read8
#undef vm_read16
#undef vm_read32
#undef vm_read64
#undef vm_write8
#undef vm_write16
#undef vm_write32
#undef vm_write64

// An address in one piece.
#define vm_read8(address) Mem_Read8(guestMemory, address, 0)
#define vm_read16(address) Mem_Read16(guestMemory, address, 0)
#define vm_read32(address) Mem_Read32(guestMemory, address, 0)
#define vm_read64(address) Mem_Read64(guestMemory, address, 0)
#define vm_write8(address, value) Mem_Write8(guestMemory, address, 0, value)
#define vm_write16(address, value) Mem_Write16(guestMemory, address, 0, value)
#define vm_write32(address, value) Mem_Write32(guestMemory, address, 0, value)
#define vm_write64(address, value) Mem_Write64(guestMemory, address, 0, value)

// A register and a fixed distance.
#define vm_read8_at(base, distance) Mem_Read8(guestMemory, base, distance)
#define vm_read16_at(base, distance) Mem_Read16(guestMemory, base, distance)
#define vm_read32_at(base, distance) Mem_Read32(guestMemory, base, distance)
#define vm_read64_at(base, distance) Mem_Read64(guestMemory, base, distance)
#define vm_write8_at(base, distance, value) Mem_Write8(guestMemory, base, distance, value)
#define vm_write16_at(base, distance, value) Mem_Write16(guestMemory, base, distance, value)
#define vm_write32_at(base, distance, value) Mem_Write32(guestMemory, base, distance, value)
#define vm_write64_at(base, distance, value) Mem_Write64(guestMemory, base, distance, value)

// The same where nothing about the address can be special.
#define vm_plain_read8(base, distance) Mem_Read8(guestMemory, base, distance)
#define vm_plain_read16(base, distance) Mem_Read16(guestMemory, base, distance)
#define vm_plain_read32(base, distance) Mem_ReadPlain32(guestMemory, base, distance)
#define vm_plain_read64(base, distance) Mem_Read64(guestMemory, base, distance)
#define vm_plain_write8(base, distance, value) Mem_WritePlain8(guestMemory, base, distance, value)
#define vm_plain_write16(base, distance, value) Mem_WritePlain16(guestMemory, base, distance, value)
#define vm_plain_write32(base, distance, value) Mem_WritePlain32(guestMemory, base, distance, value)
#define vm_plain_write64(base, distance, value) Mem_WritePlain64(guestMemory, base, distance, value)

// A jump table is about to jump to a target that the translator did not find for it (ctr has it). The code
// around it was converted on the understanding that this never happens, so it is written to the log.
struct ppu_context;
void ppu_UnlistedJump(const ppu_context *context);

#endif // PPU_MEMORY_OPS_H
