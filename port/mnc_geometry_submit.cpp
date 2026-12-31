// mnc: native geometry submit for the render job (SPU job 0x7D4D).
//
// What the game does. The render job turns the frame's display list into RSX commands. A mesh does
// not go to the RSX directly: for every segment of it the job starts one Edge geometry job on
// another SPU, which unpacks and culls the segment and writes its RSX commands itself. Starting one
// is a function of the render job (job LS 0x8280). It
//   - keeps room in the RSX command stream for what the geometry job will write (the "hole"),
//   - fills in the job's 256-byte descriptor from the segment's record,
//   - copies descriptor, commands and the job command to main memory,
//   - moves the RSX's put pointer on and tells SPURS to run the job chain.
//
// Why replace it. It runs about 3,000 times a frame, and the render job's thread is what the frame
// rate hangs on. The work is a few hundred bytes of copying. As translated SPU code it is a thousand
// instructions on 128-bit registers, eight DMA commands written channel by channel, and four
// reservations of cache lines the other SPUs are using, each with the runtime's bookkeeping.
//
// How it is hooked. The lifter puts two calls into the translated function (tools/spu_lifter.py
// --native-entry / --native-exit), as for the triangle cull (mnc_edge_cull.cpp):
//   mnc_geometry_submit_entry   first thing in the function; nonzero = the work is done, return.
//   mnc_geometry_submit_exit    just before the function returns, when the translated code ran.
//
// What it leaves to the translated code. Only the plain case is done here: a slot of the job ring is
// open and stays open, the view is the slot's view, and the command buffer has room. Everything else
// (first and last job of a slot, a new view, a full buffer) is decided before anything is
// changed, and goes to the translated function, which then does the whole call. A segment that is
// drawn without a job (below) needs neither slot nor view, only the room.
//
// Meshes the graphics card draws whole. Most segments are fixed: the geometry job unpacks their
// index list, leaves out the triangles that cannot be seen, and hands the RSX vertices that are the
// original ones bit for bit, the same ones unpacked from a smaller form, or the same ones mirrored. With MNC_GEOMETRY_GPU=1
// and the native submit no job is started for such a segment. The hole gets its commands right here:
// the vertex formats and offsets the job would have written, then a command of our own
// (RSX_DSP_MESH_DRAW in the runtime's rsx_dispatch.h) that has the whole mesh drawn from the graphics
// card's memory. The RSX state the game sets leaves out back faces just as the job does.
//
// Bones. Some segments are moved by bones, up to four for a vertex. mnc: guess, people and other things that
// bend, and parts that only turn: most vertices have one bone. The job does that for every
// segment in every pass, on 128-bit registers translated one by one. The renderer does it when it writes the
// draw's vertices, and is given the bones as they are at the submit.
//
// Dents. The job also moves the vertices of a car's parts into the car's dents. A part whose dents have
// not changed for a while is drawn directly too: the graphics card keeps it with the dents in. While
// a car is being hit, and for parts that are turned against the car, such as the steering wheel, there is
// a job.
//
// MNC_GEOMETRY_SUBMIT picks what the hooks do. Unset or 0: nothing, the translated code runs
// (mnc_runtime_defaults.cpp may set another default).
//   native   the native submit runs in place of the translated one.
//   shadow   the translated code runs and is what the game gets. Then the native submit runs on a
//            copy of the same local store, with its writes to main memory only recorded, and
//            both are compared byte for byte. Totals go to stderr every few seconds.
// MNC_GEOMETRY_STATS=1 prints which kinds of segments still get a geometry job.
//
// Meshes outside the view. The job would find no triangle of them to draw. A segment that lies wholly
// outside (mnc_mesh_view.cpp) is left out before anything is written for it: the call returns as if it had
// not been made. MNC_MESH_VIEW picks how: unset or 1 = that, 0 = such segments are drawn like the others, check =
// the job is started for them after all, and must find that no triangle can be seen (CheckOutsideMark).

#include "mnc_mesh_view.h"

#include <spu_context.h>

#include <spu_coherency.h>

#include <rsx_dispatch.h>
#include <rsx_mesh_packed.h>

#include <ps3emu/ps3_hold.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>

// The two hooks the translated job calls.
extern "C" int mnc_geometry_submit_entry(spu_context *ctx);
extern "C" void mnc_geometry_submit_exit(const spu_context *ctx);

// Guest memory, and what the runtime does for every DMA put (runtime/spu/spu_dma.h): the RSX side
// is told, so that it wakes up when the put pointer moves.
extern "C" uint8_t *vm_base;
extern "C" void (*g_spu_put_hook)(uint32_t address, uint32_t size);

// The runtime's cellSpursRunJobChain (libs/spurs/cellSpurs.c).
extern "C" int32_t cellSpursRunJobChain(uint64_t jobChainAddress);

// ps3recomp's in-run comparison (libs/spurs/cellSpurs.c, SPURS_AB=nsub) flips this while a run is
// measured: nonzero = let the translated code run although MNC_GEOMETRY_SUBMIT=native.
extern "C" volatile int g_spu_native_submit_off;

// The same file's SPURS_AB=slow holds each submit up by this many time-stamp counter cycles to
// see how much of a frame waits for this job; 0 = not.
extern "C" volatile unsigned int g_spu_native_submit_slow;

// SPURS_AB=mesh: nonzero = start geometry jobs for fixed meshes too although MNC_GEOMETRY_GPU=1.
extern "C" volatile int g_spu_geometry_gpu_off;

// SPURS_AB=view: nonzero = meshes outside the view are drawn like the others.
extern "C" volatile int g_spu_mesh_view_off;

// SPURS_AB=arrays: nonzero = a mesh sets all 16 vertex attributes, as the geometry job does.
extern "C" volatile int g_spu_mesh_arrays_off;

// The renderer's copy of a segment's bones, see rsx_draw_engine.h (libs/video/rsx_draw_engine.c).
extern "C" int rsx_draw_engine_put_bones(const uint8_t *first, uint32_t firstCount, const uint8_t *second, uint32_t secondCount, uint32_t *which);

// Main memory address of an RSX offset into main memory, 0 when nothing is mapped there (libs/video/cellGcmSys.c).
extern "C" uint32_t gcm_io_offset_to_ea(uint32_t offset);

namespace
{

constexpr uint32_t LocalStoreBytes = SPU_LS_SIZE;

// Fixed places in the render job's local store.
constexpr uint32_t LsScratchLines = 0x80u; // 0x80..0x17F: two cache lines the SPURS library loads before each use
constexpr uint32_t LsScratchLinesEnd = 0x180u;
constexpr uint32_t LsModeOneConstant = 0x106D0u; // u64 or-ed into the descriptor's last word pair in mode 1
constexpr uint32_t LsModeTwoConstant = 0x106E0u; // the same for mode 2
constexpr uint32_t LsJobCommandMask = 0x106F0u; // u64: what a job command keeps of the descriptor's address
constexpr uint32_t LsPutWord = 0x10BC0u; // the value last written to the RSX's put pointer
constexpr uint32_t LsReadBack = 0x10BD0u; // 16 bytes read back from main memory after a flush
constexpr uint32_t LsFlushedBytes = 0x13D50u; // how much of the command buffer is in main memory already
constexpr uint32_t LsViewCopy = 0x13D80u; // copy of the open slot's view block

// The command buffer context: four words.
constexpr uint32_t BufferBegin = 0x0u; // local store address of the buffer
constexpr uint32_t BufferEnd = 0x4u; // end of the buffer
constexpr uint32_t BufferCurrent = 0x8u; // where the next command goes
constexpr uint32_t BufferCallback = 0xCu; // called when the buffer is full

// The job manager. A slot is a part of the job ring: one guard, one view, up to 128 jobs.
constexpr uint32_t ManagerWord0 = 0x00u; // goes into every descriptor; mnc: guess, the output ring's description
constexpr uint32_t ManagerJobsPerSlot = 0x18u;
constexpr uint32_t ManagerJobsInSlot = 0x1Cu; // jobs in the open slot
constexpr uint32_t ManagerOpenSlot = 0x20u; // index, -1 = none open
constexpr uint32_t ManagerCommandLists = 0x2Cu; // main memory: per slot a guard command, the jobs, and room for END
constexpr uint32_t ManagerViewBlocks = 0x30u; // main memory: 128 bytes per slot
constexpr uint32_t ManagerJobChain = 0x34u; // main memory: the CellSpursJobChain
constexpr uint32_t ManagerDescriptors = 0x40u; // main memory: 256 bytes per job
constexpr uint32_t ManagerBytes = 0x50u;

// The state block the render job shares with the PPU, loaded to local store at its start.
constexpr uint32_t SharedPutAddress = 0x000u; // main memory address of the RSX's put pointer
constexpr uint32_t SharedBufferAddress = 0x008u; // main memory address the command buffer is copied to
constexpr uint32_t SharedBufferOffset = 0x010u; // the same place as the RSX addresses it
constexpr uint32_t SharedReadBackAddress = 0x14Cu; // main memory address of the 16 bytes read back after a flush
constexpr uint32_t SharedJobBinary = 0x384u; // main memory address of the geometry job's program
constexpr uint32_t SharedJobBinaryBytes = 0x388u;
constexpr uint32_t SharedCullFace = 0x38Eu; // byte: 1, 2 or other, see CullMode
constexpr uint32_t SharedNoReadBack = 0x38Fu; // byte: nonzero = no read back after a flush
constexpr uint32_t SharedCullEnabled = 0x393u; // byte
constexpr uint32_t SharedSampleFlavor = 0x3B3u; // byte, two bits used; mnc: guess, the multisampling the cull works for
constexpr uint32_t SharedEdgeWords = 0x3B4u; // four half floats: the point a car's dents go towards, their strength
constexpr uint32_t SharedExtraData = 0x3BCu; // main memory address of a car's damage table (16 KB), or 0
constexpr uint32_t SharedExtraData2 = 0x3C0u; // main memory address of the matrix from the part to the car (64 bytes)
constexpr uint32_t SharedMode = 0x3C4u; // 0, 1 or 2: what the descriptor's last word pair holds
constexpr uint32_t SharedModeValue = 0x3C8u; // a float for modes 1 and 2; in 2 the level to mirror at
constexpr uint32_t SharedBytes = 0x400u;

constexpr uint32_t JobParameterBytes = 48u;
constexpr uint32_t ViewBlockBytes = 128u;
constexpr uint32_t SegmentBytes = 128u;
constexpr uint32_t DescriptorBytes = 256u;

constexpr uint32_t RsxJump = 0x20000000u; // RSX command: go on reading at the address in the low bits
constexpr uint32_t RsxOneMethod = 0x40000000u; // in an RSX command: all of its words go to the same method
constexpr uint64_t JobChainEnd = 0x7Fu; // SPURS job chain command: END
constexpr uint32_t LargestDma = 16384u;

// CellSpursJobChain, in main memory: the two fields the SPU library checks before a run.
constexpr uint32_t ChainStateByte = 0x2Du; // must be above 1; mnc: guess, the library version it was made with
constexpr uint32_t ChainWorkloadId = 0x74u; // SPURS workload number, below 16

// How far below the caller's stack pointer the translated code leaves bytes behind (its own frame is
// 640 bytes, the functions it calls have small ones). Dead once it has returned.
constexpr uint32_t DeadStackBytes = 0x1000u;
constexpr uint32_t LinkAreaBytes = 0x20u; // it stores its return address above the stack pointer

// The arguments of one submit, local store addresses unless noted.
struct SubmitCall
{
	uint32_t manager; // the job manager
	uint32_t commandBuffer; // the command buffer context
	uint32_t segment; // the segment's 128-byte record
	uint32_t skinAddress; // main memory: added to the offsets of the skin data, 0 without skin
	uint32_t jobParameters; // 48 bytes for the descriptor
	uint32_t viewBlock; // the current view, 128 bytes
	uint32_t drawWord; // low half: a bit for every vertex attribute this pass wants written
	uint32_t shared; // the shared state block
	uint32_t stackPointer;
};

// Big-endian reads and writes, for local store and guest memory alike.
uint16_t
Load16(const uint8_t *bytes)
{
	uint16_t value;
	memcpy(&value, bytes, sizeof(value));
	return __builtin_bswap16(value);
}

uint32_t
Load32(const uint8_t *bytes)
{
	uint32_t value;
	memcpy(&value, bytes, sizeof(value));
	return __builtin_bswap32(value);
}

uint64_t
Load64(const uint8_t *bytes)
{
	uint64_t value;
	memcpy(&value, bytes, sizeof(value));
	return __builtin_bswap64(value);
}

void
Store16(uint8_t *bytes, uint16_t value)
{
	value = __builtin_bswap16(value);
	memcpy(bytes, &value, sizeof(value));
}

void
Store32(uint8_t *bytes, uint32_t value)
{
	value = __builtin_bswap32(value);
	memcpy(bytes, &value, sizeof(value));
}

void
Store64(uint8_t *bytes, uint64_t value)
{
	value = __builtin_bswap64(value);
	memcpy(bytes, &value, sizeof(value));
}

// Writes one entry of a DMA list: how many bytes, and from where in main memory.
void
StoreDmaEntry(uint8_t *bytes, uint32_t size, uint32_t address)
{
	Store32(bytes, size);
	Store32(bytes + 4, address);
}

uint32_t
AlignUp16(uint32_t address)
{
	return (address + 15u) & ~15u;
}

// True when a local store block starts on 16 bytes and lies inside the local store.
bool
IsUsableBlock(uint32_t address, uint32_t bytes)
{
	return (address & 15u) == 0 && address < LocalStoreBytes && bytes <= LocalStoreBytes - address;
}

// Main memory as the game sees it: what the native submit writes to when it runs for real.
class LiveMemory
{
  public:
	explicit LiveMemory(const spu_context *ctx)
		: self(ctx)
	{
	}

	// One DMA put. The copy is followed by what the runtime does after every put: an SPU that
	// holds a reservation on one of the lines loses it, and the RSX side is told.
	void
	Put(uint32_t address, const uint8_t *bytes, uint32_t size)
	{
		memcpy(vm_base + address, bytes, size);
		FinishPut(address, size);
	}

	// A put of eight bytes that another thread may be looking at: it sees all or nothing of
	// it, and everything put before it.
	void
	PutCommand(uint32_t address, uint64_t command)
	{
		__atomic_store_n(reinterpret_cast<uint64_t *>(vm_base + address), __builtin_bswap64(command), __ATOMIC_RELEASE);
		FinishPut(address, sizeof(command));
	}

	static void
	RunJobChain(uint32_t address)
	{
		cellSpursRunJobChain(address);
	}

  private:
	void
	FinishPut(uint32_t address, uint32_t size)
	{
		for (uint32_t line = address & ~127u; line < address + size; line += 128u)
		{
			if (spu_coh_is_reserved(line))
			{
				spu_lockline_lock();
				spu_coh_notify_write_except(line, self);
				spu_lockline_unlock();
			}
		}
		if (g_spu_put_hook)
		{
			g_spu_put_hook(address, size);
		}
	}

	const spu_context *self;
};

// Stands in for main memory in shadow mode: keeps every put for the comparison.
class RecordedMemory
{
  public:
	struct Record
	{
		uint32_t address;
		uint32_t size;
		uint32_t dataOffset; // where its bytes start in data
	};
	static constexpr uint32_t MaxRecords = 8u;

	void
	Clear()
	{
		recordCount = 0;
		dataBytes = 0;
		chainRuns = 0;
	}

	void
	Put(uint32_t address, const uint8_t *bytes, uint32_t size)
	{
		if (recordCount < MaxRecords && size <= sizeof(data) - dataBytes)
		{
			records[recordCount] = {address, size, dataBytes};
			memcpy(data + dataBytes, bytes, size);
			dataBytes += size;
			recordCount++;
		}
	}

	void
	PutCommand(uint32_t address, uint64_t command)
	{
		uint8_t bytes[8];
		Store64(bytes, command);
		Put(address, bytes, sizeof(bytes));
	}

	void
	RunJobChain(uint32_t)
	{
		chainRuns++;
	}

	Record records[MaxRecords] = {};
	uint8_t data[LargestDma + 1024u] = {};
	uint32_t recordCount = 0;
	uint32_t dataBytes = 0;
	uint32_t chainRuns = 0;
};

// Which side of its triangles the job may drop: the two bytes of render state as the job wants them.
uint32_t
CullMode(const uint8_t *shared)
{
	if (shared[SharedCullEnabled] == 0)
	{
		return 0;
	}
	switch (shared[SharedCullFace])
	{
		case 1:
			return 2;
		case 2:
			return 3;
		default:
			return 1;
	}
}

// Whether the job looks at the last word pair of its descriptor for this segment: by a bit of the
// segment's kind, or by how its index list is packed.
bool
TakesExtraWords(const uint8_t *segment)
{
	return (segment[0] & 0x20u) != 0 || (segment[5] & 15u) != 0;
}

// Fills in the geometry job's descriptor (CellSpursJob256: header, DMA list, then what the job
// wants to know). localStore and call are the submit's inputs, holeAddress is where in main
// memory the job writes its RSX commands, viewAddress the slot's view block in main memory.
void
BuildDescriptor(const uint8_t *localStore, const SubmitCall &call, uint32_t holeAddress, uint32_t viewAddress, uint8_t *descriptor)
{
	const uint8_t *shared = localStore + call.shared;
	const uint8_t *segment = localStore + call.segment;
	memset(descriptor, 0, DescriptorBytes);

	// The header SPURS reads.
	Store32(descriptor + 0x04, Load32(shared + SharedJobBinary)); // low half of the program's 64-bit address
	Store16(descriptor + 0x08, static_cast<uint16_t>((Load32(shared + SharedJobBinaryBytes) + 15u) >> 4)); // its size in 16-byte units
	Store16(descriptor + 0x0A, 0x60); // bytes of DMA list: twelve entries
	Store32(descriptor + 0x10, 1u); // input and output share one buffer
	Store32(descriptor + 0x14, Load32(segment + 0x40) + 16u); // its size
	Store16(descriptor + 0x1C, 256); // stack, in 16-byte units
	Store16(descriptor + 0x1E, static_cast<uint16_t>(Load16(segment + 0x46) + 1u)); // scratch, in 16-byte units

	// The DMA list. Each stream of the segment is split in two entries, since one holds 16 KB.
	const uint32_t indexBytes = Load16(segment + 0x14);
	const uint32_t indexAddress = Load32(segment + 0x10);
	StoreDmaEntry(descriptor + 0x30, indexBytes, indexAddress);
	StoreDmaEntry(descriptor + 0x38, Load16(segment + 0x16), indexAddress + indexBytes);
	StoreDmaEntry(descriptor + 0x40, Load16(segment + 0x30), call.skinAddress + Load16(segment + 0x2C));
	StoreDmaEntry(descriptor + 0x48, Load16(segment + 0x32), call.skinAddress + Load16(segment + 0x2E));
	const uint32_t skinBytes = Load16(segment + 0x34);
	const uint32_t skinIndexAddress = Load32(segment + 0x3C);
	StoreDmaEntry(descriptor + 0x50, skinBytes, skinIndexAddress);
	StoreDmaEntry(descriptor + 0x58, Load16(segment + 0x36), skinIndexAddress + skinBytes);
	const uint32_t vertexBytes = Load16(segment + 0x20);
	const uint32_t vertexAddress = Load32(segment + 0x18);
	StoreDmaEntry(descriptor + 0x60, vertexBytes, vertexAddress);
	StoreDmaEntry(descriptor + 0x68, Load16(segment + 0x22), vertexAddress + vertexBytes);
	const uint32_t secondVertexBytes = Load16(segment + 0x26);
	const uint32_t secondVertexAddress = Load32(segment + 0x1C);
	StoreDmaEntry(descriptor + 0x70, secondVertexBytes, secondVertexAddress);
	StoreDmaEntry(descriptor + 0x78, Load16(segment + 0x28), secondVertexAddress + secondVertexBytes);
	StoreDmaEntry(descriptor + 0x80, ViewBlockBytes, viewAddress);
	StoreDmaEntry(descriptor + 0x88, Load16(segment + 0x72), Load32(segment + 0x78));

	// The job's own part.
	memcpy(descriptor + 0xA0, segment, 16);
	memcpy(descriptor + 0xB0, localStore + call.jobParameters, JobParameterBytes);
	Store32(descriptor + 0xE0, Load16(segment + 0x5E) | (shared[SharedSampleFlavor] & 3u) << 14);
	Store32(descriptor + 0xE4, Load32(segment + 0x48));
	Store32(descriptor + 0xE8, holeAddress);
	Store32(descriptor + 0xEC, Load32(localStore + call.manager + ManagerWord0));
	Store32(descriptor + 0xF4, CullMode(shared) | call.drawWord << 16);

	// The last word pair depends on a mode of the shared state and on two flags of the segment.
	const uint32_t mode = Load32(shared + SharedMode);
	const bool wanted = TakesExtraWords(segment);
	if (mode == 1u || (mode == 2u && wanted))
	{
		const uint8_t *constant = localStore + (mode == 1u ? LsModeOneConstant : LsModeTwoConstant);
		Store64(descriptor + 0xF8, Load64(constant) | Load32(shared + SharedModeValue));
	}
	else if (mode == 0u && wanted)
	{
		memcpy(descriptor + 0xF8, shared + SharedEdgeWords, 8);
		const uint32_t extraData = Load32(shared + SharedExtraData);
		if (extraData != 0)
		{
			Store32(descriptor + 0x24, 16u); // two more DMA entries, for the job's software cache
			StoreDmaEntry(descriptor + 0x90, 0x4000u, extraData);
			StoreDmaEntry(descriptor + 0x98, 0x40u, Load32(shared + SharedExtraData2));
		}
	}
}

// The RSX's address for main memory, or 0 when it is not mapped for the RSX in one piece. The game
// maps one block, at offset 0.
uint32_t
RsxOffset(uint32_t address, uint32_t bytes)
{
	static const uint32_t mappedAt = gcm_io_offset_to_ea(0);
	const uint32_t offset = address - mappedAt;
	if (mappedAt == 0 || address <= mappedAt || gcm_io_offset_to_ea(offset) != address || gcm_io_offset_to_ea(offset + bytes - 1u) != address + bytes - 1u)
	{
		return 0;
	}
	return offset;
}

// One RSX command header: `count` words for the registers from `method` on.
constexpr uint32_t
RsxCommand(uint32_t method, uint32_t count)
{
	return count << 18 | method;
}

// Nanoseconds of a clock that only goes forward.
uint64_t
NowNanoseconds()
{
	timespec time;
	clock_gettime(CLOCK_MONOTONIC, &time);
	return static_cast<uint64_t>(time.tv_sec) * 1000000000ull + static_cast<uint64_t>(time.tv_nsec);
}

// What rsx_mesh_dents_hash says of a car's damage table: 0 without a dent. All parts of a car ask for the
// same one, so a table is looked at once a millisecond at most. The render job runs on one thread at a
// time, which is why this and the list of parts below need no lock.
uint32_t
DentsHash(uint32_t tableAddress, uint64_t now)
{
	struct Table
	{
		uint32_t address;
		uint32_t hash;
		uint64_t lookAgainAt;
	};
	static std::array<Table, 16> s_tables; // the game has eight
	constexpr uint64_t LookEveryNs = 1000000ull;

	Table *table = &s_tables[0];
	for (Table &candidate : s_tables)
	{
		if (candidate.address == tableAddress)
		{
			table = &candidate;
			break;
		}
		if (candidate.lookAgainAt < table->lookAgainAt)
		{
			table = &candidate; // the one not asked for the longest makes room
		}
	}
	if (table->address != tableAddress || now >= table->lookAgainAt)
	{
		*table = {tableAddress, rsx_mesh_dents_hash(vm_base + tableAddress), now + LookEveryNs};
	}
	return table->hash;
}

// Whether a part of a car has looked the same for so long that it is worth keeping with its dents in.
// key: which part of which car. state: another number means another look.
bool
HasSettled(uint64_t key, uint32_t state, uint64_t now)
{
	struct Part
	{
		uint64_t key;
		uint64_t settlesAt;
		uint64_t lastSeen;
		uint32_t state;
	};
	constexpr uint32_t Sets = 1024u;
	constexpr uint32_t PlacesInSet = 4u;
	static std::array<std::array<Part, PlacesInSet>, Sets> s_parts;

	// Making a part anew takes some time. Not all parts of a car settle in the same frame, so that
	// this does not hold up one frame.
	constexpr uint64_t WaitNs = 250000000ull;
	constexpr uint64_t SpreadNs = 1000000ull; // times 0 to 511
	const uint64_t mixed = key * 0x9E3779B97F4A7C15ull;
	std::array<Part, PlacesInSet> &places = s_parts[mixed >> 54];

	Part *part = &places[0];
	for (Part &candidate : places)
	{
		if (candidate.key == key)
		{
			part = &candidate;
			break;
		}
		if (candidate.lastSeen < part->lastSeen)
		{
			part = &candidate;
		}
	}
	if (part->key != key || part->state != state)
	{
		part->key = key;
		part->state = state;
		part->settlesAt = now + WaitNs + (mixed >> 32 & 511u) * SpreadNs;
	}
	part->lastSeen = now;
	return now >= part->settlesAt;
}

// What a segment's draw has to do about dents.
enum class Dents
{
	None, // nothing: not a car's part, or its car has no dents
	NeedJob, // the geometry job has to move the vertices
	Settled // RSX_DSP_MESH_DENTS describes them
};

// The words of RSX_DSP_MESH_DENTS, but for the last one.
struct DentWords
{
	uint32_t tableOffset;
	uint32_t state;
	uint32_t partOffset[3];
	uint32_t toward[2]; // the point dents go towards and their strength, as four half floats
};

// Looks at the dents of a segment. localStore and call are the submit's inputs. words is filled in only
// for Dents::Settled.
Dents
LookAtDents(const uint8_t *localStore, const SubmitCall &call, DentWords &words)
{
	const uint8_t *shared = localStore + call.shared;
	const uint8_t *segment = localStore + call.segment;
	const uint32_t tableAddress = Load32(shared + SharedExtraData);
	if (!TakesExtraWords(segment) || Load32(shared + SharedMode) != 0 || tableAddress == 0 || Load64(shared + SharedEdgeWords) == 0)
	{
		return Dents::None;
	}
	const uint64_t now = NowNanoseconds();
	const uint32_t hash = DentsHash(tableAddress, now);
	if (hash == 0)
	{
		return Dents::None;
	}

	// The matrix from the part to the car, a column of four floats after the other. Only an offset is
	// taken on here: a part that is turned gets its job.
	const uint32_t matrixAddress = Load32(shared + SharedExtraData2);
	if (matrixAddress == 0)
	{
		return Dents::NeedJob;
	}
	const uint8_t *matrix = vm_base + matrixAddress;
	for (uint32_t column = 0; column < 4u; column++)
	{
		for (uint32_t row = 0; row < 4u; row++)
		{
			const uint32_t value = Load32(matrix + (column * 4u + row) * 4u);
			constexpr uint32_t One = 0x3F800000u;
			const bool isOffset = column == 3u && row < 3u;
			if (!isOffset && value != (column == row ? One : 0u))
			{
				return Dents::NeedJob;
			}
		}
	}
	for (uint32_t axis = 0; axis < 3u; axis++)
	{
		words.partOffset[axis] = Load32(matrix + (12u + axis) * 4u);
	}
	words.toward[0] = Load32(shared + SharedEdgeWords);
	words.toward[1] = Load32(shared + SharedEdgeWords + 4u);
	words.state = rsx_mesh_dents_state(hash, words.partOffset, words.toward);
	words.tableOffset = RsxOffset(tableAddress, RSX_MESH_DENT_BYTES);

	const uint64_t key = static_cast<uint64_t>(tableAddress) << 32 | Load32(segment + 0x18); // the car, the part's vertices
	return HasSettled(key, words.state, now) && words.tableOffset != 0 ? Dents::Settled : Dents::NeedJob;
}

// Whether a segment comes with shapes: lists of how far some of its vertices move for a facial expression. The
// geometry job adds them up before the bones move the mesh. Nothing here does that, so these segments need the job.
bool
HasShapes(const uint8_t *segment)
{
	constexpr uint32_t ShapesSize = 0x5Eu;
	constexpr uint32_t ShapesAddress = 0x48u;
	return Load16(segment + ShapesSize) != 0 || Load32(segment + ShapesAddress) != 0;
}

// Fills a hole with the commands that draw a fixed segment from the graphics card's memory.
// localStore and call are the submit's inputs. hole: where it is in local store, holeBytes long.
// jumpToEnd: the RSX command that skips to its end. dents: those of the segment, or nullptr. Result: false
// when the segment is not a fixed one or something does not fit; the hole may then hold part of the
// commands.
bool
WriteMeshCommands(const uint8_t *localStore, const SubmitCall &call, const DentWords *dents, uint8_t *hole, uint32_t holeBytes, uint32_t jumpToEnd)
{
	const uint8_t *shared = localStore + call.shared;
	const uint8_t *segment = localStore + call.segment;
	const uint32_t attributeMask = call.drawWord & 0xFFFFu;
	constexpr uint32_t VertexAttributes = 16u;
	constexpr uint32_t DentCommandBytes = 9u * 4u;
	constexpr uint32_t CommandBytes = (2u * (1u + VertexAttributes) + 5u + 4u + 5u + 1u) * 4u; // formats, offsets, unpacking, mirror or bones, the draw, a jump
	const uint32_t commandBytes = CommandBytes + (dents != nullptr ? DentCommandBytes : 0u);
	constexpr uint32_t Normal = 2u; // attribute numbers
	constexpr uint32_t Tangent = 14u;
	// Vertex formats: the type in the low 4 bits, then the number of parts, then the bytes from one to the next.
	constexpr uint32_t UnusedAttribute = 0x0002u;
	constexpr uint32_t PlainPosition = 0x0C32u; // three floats
	constexpr uint32_t PackedPosition = 0x0635u; // three 16-bit integers
	constexpr uint32_t PackedUnitVector = 0x0037u; // three bytes; the distance is added below
	constexpr uint32_t InMainMemory = 0x80000000u;

	// The segment's record: kind and input formats, output format, how the index list is packed.
	const uint32_t kind = segment[0];
	const uint32_t inputFormats = Load16(segment + 2);
	const bool blockHasPositions = kind == 0x41u && inputFormats == 0x0000u; // the attribute block below is complete
	const bool withoutBlock = kind == 0x21u && inputFormats == 0x0000u; // positions and nothing else
	const bool withSecondArray = kind == 0x62u && inputFormats == 0x1D11u;
	const bool packedNormals = kind == 0x62u && inputFormats == 0x1E12u;
	const bool packedTangents = kind == 0x63u && inputFormats == 0x180Fu; // and normals
	// Those with bones. Positions in packed form or as three floats, then a normal, a tangent for the last
	// kind, a color for the last two, and a texture coordinate.
	const bool bonesPlain = kind == 0x23u && inputFormats == 0x0802u;
	const bool bonesTexture = bonesPlain || (kind == 0x23u && inputFormats == 0x0202u);
	const bool bonesColor = kind == 0x24u && inputFormats == 0x0303u;
	const bool bonesTangent = kind == 0x25u && inputFormats == 0x0606u;
	const bool withBones = bonesTexture || bonesColor || bonesTangent;
	const bool packed = packedNormals || packedTangents;
	const bool packedPositions = packed || (withBones && !bonesPlain);
	if (HasShapes(segment))
	{
		return false; // in every pass: a face drawn without its shapes in one of them fails the depth test in the other
	}
	if (dents != nullptr && !packed && !withoutBlock)
	{
		return false; // mnc: guess, no part of a car is of the other two kinds; not checked with dents
	}
	const uint32_t packing = withBones ? 0x31u : 0x30u; // of the index list, and in the low bits whether there are bones
	if ((!blockHasPositions && !withoutBlock && !withSecondArray && !packed && !withBones) || segment[4] != 1u || segment[5] != packing || holeBytes < commandBytes)
	{
		return false;
	}
	if ((bonesColor || bonesTangent) && Load32(shared + SharedMode) == 2u)
	{
		return false; // the job mirrors these two after it has moved them
	}
	const uint32_t vertexCount = Load16(segment + 8);
	const uint32_t indexCount = Load16(segment + 10);
	const uint32_t indexBytes = Load16(segment + 0x14) + Load16(segment + 0x16);
	// A segment has 16 vertex formats and 16 offsets here, or, with bones, eight bytes of weights a vertex.
	const uint32_t blockBytes = withoutBlock || withBones ? 0u : 2u * VertexAttributes * 4u;
	const uint32_t weightBytes = withBones ? vertexCount * 8u : 0u;
	const uint32_t blockAddress = Load32(segment + 0x3C);
	const bool sizeAsExpected = withBones ? Load16(segment + 0x34) + Load16(segment + 0x36) == AlignUp16(weightBytes) : Load16(segment + 0x34) == blockBytes;
	if (vertexCount == 0 || indexCount < 3u || indexBytes == 0 || !sizeAsExpected || (blockBytes + weightBytes != 0 && blockAddress == 0))
	{
		return false;
	}
	const uint32_t weightsOffset = withBones ? RsxOffset(blockAddress, weightBytes) : 0u;
	const uint32_t firstBoneBytes = Load16(segment + 0x30);
	const uint32_t secondBoneBytes = Load16(segment + 0x32);
	constexpr uint32_t BoneBytes = 48u; // three rows of four floats
	if (withBones && (weightsOffset == 0 || call.skinAddress == 0 || firstBoneBytes + secondBoneBytes == 0 || firstBoneBytes % BoneBytes != 0 || secondBoneBytes % BoneBytes != 0))
	{
		return false;
	}
	const uint32_t indexOffset = RsxOffset(Load32(segment + 0x10), indexBytes);
	const uint32_t positionOffset = RsxOffset(Load32(segment + 0x18), vertexCount * (packedPositions ? 6u : 12u));
	if (indexOffset == 0 || positionOffset == 0)
	{
		return false;
	}

	// The vertex attributes. The job writes some of them to its output buffer; here the RSX is pointed
	// at what the job makes them from.
	std::array<uint32_t, VertexAttributes> formats;
	std::array<uint32_t, VertexAttributes> offsets;
	formats.fill(UnusedAttribute);
	offsets.fill(0);
	if (blockBytes != 0)
	{
		const uint8_t *block = vm_base + blockAddress;
		for (uint32_t i = 0; i < VertexAttributes; i++)
		{
			formats[i] = Load32(block + i * 4u);
			offsets[i] = Load32(block + (VertexAttributes + i) * 4u);
		}
	}
	if (!blockHasPositions)
	{
		formats[0] = packedPositions ? PackedPosition : PlainPosition;
		offsets[0] = positionOffset | InMainMemory;
	}
	const uint32_t positionBase = Load32(segment + 0x78); // three integers that are added to the packed positions
	if (packedPositions && (positionBase == 0 || Load16(segment + 0x72) != 16u))
	{
		return false;
	}
	uint32_t tangentsOffset = 0; // for dents: normals turn with them if there are tangents
	if (packed)
	{
		// The second array: a normal of three bytes, and behind it a tangent for the kind that has one.
		const uint32_t vectorBytes = packedTangents ? 6u : 3u;
		const uint32_t vectorOffset = RsxOffset(Load32(segment + 0x1C), vertexCount * vectorBytes);
		if (vectorOffset == 0)
		{
			return false;
		}
		formats[Normal] = PackedUnitVector | vectorBytes << 8;
		offsets[Normal] = vectorOffset | InMainMemory;
		if (packedTangents)
		{
			tangentsOffset = vectorOffset + 3u;
			formats[Tangent] = PackedUnitVector | vectorBytes << 8;
			offsets[Tangent] = tangentsOffset | InMainMemory;
		}
	}
	if (withBones)
	{
		// The second array: normal, tangent, color, texture coordinate, those that the kind has.
		constexpr uint32_t Color = 3u;
		constexpr uint32_t TextureCoordinate = 8u;
		constexpr uint32_t FourBytes = 0x0044u;
		constexpr uint32_t TwoHalfFloats = 0x0023u;
		const uint32_t vertexBytes = bonesTangent ? 14u : bonesColor ? 11u
																	 : 7u;
		const uint32_t arrayOffset = RsxOffset(Load32(segment + 0x1C), vertexCount * vertexBytes);
		if (arrayOffset == 0)
		{
			return false;
		}
		uint32_t at = arrayOffset | InMainMemory;
		const auto take = [&](uint32_t attribute, uint32_t format, uint32_t bytes)
		{
			formats[attribute] = format | vertexBytes << 8;
			offsets[attribute] = at;
			at += bytes;
		};
		take(Normal, PackedUnitVector, 3u);
		if (bonesTangent)
		{
			take(Tangent, PackedUnitVector, 3u);
		}
		if (bonesTangent || bonesColor)
		{
			take(Color, FourBytes, 4u);
		}
		take(TextureCoordinate, TwoHalfFloats, 4u);
	}
	// In mode 2 the job mirrors this kind at a level that the game sets, within limits each vertex has in
	// the second array. mnc: guess, this is the city's reflection in the road.
	const bool mirrored = withSecondArray && Load32(shared + SharedMode) == 2u;
	const uint32_t limitsOffset = mirrored ? RsxOffset(Load32(segment + 0x1C), vertexCount * 4u) : 0u;
	if (mirrored && limitsOffset == 0)
	{
		return false;
	}
	// The mask says which attributes this pass wants.
	for (uint32_t i = 0; i < VertexAttributes; i++)
	{
		if ((attributeMask >> i & 1u) == 0)
		{
			formats[i] = UnusedAttribute;
			offsets[i] = 0;
		}
	}

	// The bones, as they are now: the renderer comes to this draw a good part of a frame later, and the game
	// uses their memory again. mnc: guess, they are complete by now: they belong to the draw list, which was
	// written before this job got to read it.
	uint32_t bones = 0;
	if (withBones && rsx_draw_engine_put_bones(vm_base + call.skinAddress + Load16(segment + 0x2C), firstBoneBytes / BoneBytes, vm_base + call.skinAddress + Load16(segment + 0x2E), secondBoneBytes / BoneBytes, &bones) == 0)
	{
		return false;
	}

	uint8_t *out = hole;
	const auto put = [&out](uint32_t word)
	{
		Store32(out, word);
		out += 4;
	};
	// The geometry job empties the vertex caches here and again after the attributes (NV4097 0x1710
	// and 0x1714). Our renderer has no such caches, so these six commands are left out.
	if (g_spu_mesh_arrays_off != 0)
	{
		put(RsxCommand(0x1740u, VertexAttributes));
		for (const uint32_t format : formats)
		{
			put(format);
		}
		put(RsxCommand(0x1680u, VertexAttributes));
		for (const uint32_t offset : offsets)
		{
			put(offset);
		}
	}
	else
	{
		// Only the attributes that the mesh has, three to five of the 16: a command of our own (rsx_dispatch.h).
		uint8_t *const command = out;
		out += 8; // the command and the mask, known at the end
		uint32_t used = 0;
		for (uint32_t i = 0; i < VertexAttributes; i++)
		{
			if (formats[i] != UnusedAttribute)
			{
				used |= 1u << i;
				put(formats[i]);
				put(offsets[i]);
			}
		}
		Store32(command, RsxOneMethod | RsxCommand(RSX_DSP_MESH_ARRAYS, static_cast<uint32_t>(out - command) / 4u - 1u));
		Store32(command + 4, used);
	}
	// Our own commands: how to unpack the attributes, mirror the mesh, dent it or move it by bones, then
	// draw it.
	if (packed || withBones)
	{
		put(RsxCommand(RSX_DSP_MESH_PACKED, 4u));
		put((packedPositions ? 1u : 0u) | 1u << Normal | (packedTangents || bonesTangent ? 1u << Tangent | RSX_DSP_MESH_PACKED_SIGN << Tangent : 0u));
		for (uint32_t axis = 0; axis < 3u; axis++)
		{
			put(packedPositions ? Load32(vm_base + positionBase + axis * 4u) : 0u);
		}
	}
	if (withBones)
	{
		put(RsxCommand(RSX_DSP_MESH_SKIN, 3u));
		put((firstBoneBytes + secondBoneBytes) / BoneBytes);
		put(bones);
		put(weightsOffset);
	}
	if (mirrored)
	{
		put(RsxCommand(RSX_DSP_MESH_MIRROR, 3u));
		put(1u);
		put(Load32(shared + SharedModeValue));
		put(limitsOffset);
	}
	if (dents != nullptr)
	{
		put(RsxCommand(RSX_DSP_MESH_DENTS, 8u));
		put(dents->tableOffset);
		put(dents->state);
		for (const uint32_t offset : dents->partOffset)
		{
			put(offset);
		}
		put(dents->toward[0]);
		put(dents->toward[1]);
		put(tangentsOffset);
	}
	put(RsxCommand(RSX_DSP_MESH_LIST, 4u));
	put(indexOffset);
	put(indexBytes);
	put(vertexCount);
	put(indexCount);
	put(jumpToEnd);
	return true;
}

// What MNC_GEOMETRY_STATS=1 prints. The render job runs on one thread at a time, so none of this needs a lock.
uint32_t s_drawnDirectly; // segments that needed no geometry job
uint32_t s_dentedDirectly; // those of them with dents
uint32_t s_dentedJobs; // segments that got a job only because of their dents
struct PassCounts
{
	uint32_t lookedAt; // segments whose box was looked at
	uint32_t outside; // those of them outside the view
};
std::array<PassCounts, 3> s_passes; // by SharedMode: 0 = plain, 1 = reflections, 2 = mirrored
std::array<uint32_t, 256> s_outsideByKind; // by the first byte of the segment's record

// MNC_GEOMETRY_STATS=1: counts the segments by their kind (the first byte of the record) and says
// every five seconds how many of each still got a geometry job. submitted: false when the
// translated code has to do the call.
void
CountSegment(const uint8_t *segment, bool submitted)
{
	static const bool wanted = []
	{
		const char *text = getenv("MNC_GEOMETRY_STATS");
		return text != nullptr && strcmp(text, "1") == 0;
	}();
	if (!wanted)
	{
		return;
	}
	static uint32_t s_kinds[256];
	static uint32_t s_translated[256];
	static std::atomic<uint64_t> s_nextPrintNs;
	s_kinds[segment[0]]++;
	s_translated[segment[0]] += submitted ? 0u : 1u;
	const uint64_t now = NowNanoseconds();
	uint64_t due = s_nextPrintNs.load();
	if (now < due || !s_nextPrintNs.compare_exchange_strong(due, now + 5000000000ull))
	{
		return;
	}
	fprintf(stderr, "[mnc-submit] segments in 5 s: %u drawn without a job (%u of them with dents), %u jobs for dents; outside the view: %u of %u plain, %u of %u in reflections, %u of %u mirrored;", s_drawnDirectly, s_dentedDirectly, s_dentedJobs, s_passes[0].outside, s_passes[0].lookedAt, s_passes[1].outside, s_passes[1].lookedAt, s_passes[2].outside, s_passes[2].lookedAt);
	s_drawnDirectly = s_dentedDirectly = s_dentedJobs = 0;
	s_passes = {};
	for (int kind = 0; kind < 256; kind++)
	{
		if (s_kinds[kind] != 0)
		{
			fprintf(stderr, " kind %02X: %u (%u outside, %u by the translated code)", kind, s_kinds[kind], s_outsideByKind[kind], s_translated[kind]);
		}
		s_kinds[kind] = s_translated[kind] = s_outsideByKind[kind] = 0;
	}
	fprintf(stderr, "\n");
}

// Reads MNC_GEOMETRY_GPU (see the top of this file).
bool
DrawsFixedMeshesDirectly()
{
	static const bool wanted = []
	{
		const char *text = getenv("MNC_GEOMETRY_GPU");
		const bool on = text != nullptr && strcmp(text, "1") == 0;
		if (on)
		{
			fprintf(stderr, "[mnc-submit] MNC_GEOMETRY_GPU=1: fixed meshes are drawn whole by the graphics card\n");
		}
		return on;
	}();
	return wanted && g_spu_geometry_gpu_off == 0;
}

enum class ViewMode
{
	Off,
	Check,
	On
};

// Reads MNC_MESH_VIEW (see the top of this file).
ViewMode
MeshViewMode()
{
	static const ViewMode mode = []
	{
		const char *text = getenv("MNC_MESH_VIEW");
		if (text != nullptr && strcmp(text, "check") == 0)
		{
			fprintf(stderr, "[mnc-submit] MNC_MESH_VIEW=check: meshes outside the view get a geometry job to compare with\n");
			return ViewMode::Check;
		}
		return text != nullptr && strcmp(text, "0") == 0 ? ViewMode::Off : ViewMode::On;
	}();
	return g_spu_mesh_view_off == 0 ? mode : ViewMode::Off;
}

// Whether a segment lies wholly outside the view. localStore and call are the submit's inputs. Segments of a kind
// not known here, and those whose vertices the job mirrors or moves by dents, count as seen.
bool
IsSegmentOutside(const uint8_t *localStore, const SubmitCall &call)
{
	const uint8_t *shared = localStore + call.shared;
	const uint8_t *segment = localStore + call.segment;
	const uint32_t kindAndFormats = static_cast<uint32_t>(segment[0]) << 16 | Load16(segment + 2);
	const uint32_t mode = Load32(shared + SharedMode);
	bool packed = false;
	bool withBones = false;
	switch (kindAndFormats)
	{
		case 0x410000u:
		case 0x210000u:
			break;
		case 0x621D11u:
		case 0x621E12u:
			if (mode == 2u)
			{
				return false; // mirrored in the ground
			}
			packed = kindAndFormats == 0x621E12u;
			break;
		case 0x63180Fu:
			packed = true;
			break;
		case 0x230802u:
			withBones = true;
			break;
		case 0x230202u:
			withBones = packed = true;
			break;
		case 0x240303u:
		case 0x250606u:
			if (mode == 2u)
			{
				return false; // mirrored after the bones have moved them
			}
			withBones = packed = true;
			break;
		default:
			return false;
	}
	const uint32_t vertexCount = Load16(segment + 8);
	const uint32_t vertices = Load32(segment + 0x18);
	const uint32_t packedBase = Load32(segment + 0x78);
	if (mode > 2u || segment[4] != 1u || HasShapes(segment) || vertexCount == 0 || vertices == 0 || (packed && (packedBase == 0 || Load16(segment + 0x72) != 16u)))
	{
		return false;
	}
	// Dents move vertices.
	if (TakesExtraWords(segment) && !withBones && mode == 0 && Load32(shared + SharedExtraData) != 0 && Load64(shared + SharedEdgeWords) != 0)
	{
		return false;
	}

	MeshBox box = FindMeshBox(segment, {vm_base + vertices, packed ? vm_base + packedBase : nullptr, vertexCount});
	if (withBones)
	{
		constexpr uint32_t BoneBytes = 48u; // three rows of four floats
		const uint32_t firstBytes = Load16(segment + 0x30);
		const uint32_t secondBytes = Load16(segment + 0x32);
		if (call.skinAddress == 0 || firstBytes + secondBytes == 0 || firstBytes % BoneBytes != 0 || secondBytes % BoneBytes != 0)
		{
			return false;
		}
		box = MoveBoxByBones(box, {vm_base + call.skinAddress + Load16(segment + 0x2C), firstBytes / BoneBytes, vm_base + call.skinAddress + Load16(segment + 0x2E), secondBytes / BoneBytes});
	}
	const bool isOutside = IsOutsideView(localStore + call.viewBlock, localStore + call.jobParameters, mode == 1u ? MeshProjection::Paraboloid : MeshProjection::Plain, box);
	s_passes[mode].lookedAt++;
	s_passes[mode].outside += isOutside ? 1u : 0u;
	s_outsideByKind[segment[0]] += isOutside ? 1u : 0u;
	return isOutside;
}

// Submits one segment: what the function at job LS 0x8280 does in the plain case described at the
// top of this file. localStore is the render job's local store. mayDrawDirectly: fixed segments are
// drawn without a geometry job. Result: false when the call is not of that kind; nothing has been
// changed then.
template <typename Memory>
bool
SubmitSegment(uint8_t *localStore, const SubmitCall &call, Memory &memory, bool mayDrawDirectly)
{
	if (!IsUsableBlock(call.manager, ManagerBytes) || !IsUsableBlock(call.commandBuffer, 16u) || !IsUsableBlock(call.segment, SegmentBytes) || !IsUsableBlock(call.jobParameters, JobParameterBytes) || !IsUsableBlock(call.viewBlock, ViewBlockBytes) || !IsUsableBlock(call.shared, SharedBytes))
	{
		return false;
	}
	// What cannot be seen needs neither a job nor a draw.
	const ViewMode viewMode = mayDrawDirectly ? MeshViewMode() : ViewMode::Off;
	const bool isOutside = viewMode != ViewMode::Off && IsSegmentOutside(localStore, call);
	if (isOutside && viewMode == ViewMode::On)
	{
		return true;
	}

	uint8_t *manager = localStore + call.manager;
	uint8_t *buffer = localStore + call.commandBuffer;
	const uint8_t *shared = localStore + call.shared;

	// What starting a job here takes. A segment that is drawn directly needs none of it, and leaves the
	// slot and the job chain alone.
	// The slot: open, not its first job (which writes the view block and opens the guard) and not
	// its last one (which closes it).
	const uint32_t slot = Load32(manager + ManagerOpenSlot);
	const uint32_t jobsInSlot = Load32(manager + ManagerJobsInSlot);
	const uint32_t jobsPerSlot = Load32(manager + ManagerJobsPerSlot);
	const bool slotStaysOpen = static_cast<int32_t>(slot) >= 0 && jobsInSlot != 0 && jobsInSlot + 1u < jobsPerSlot;
	// The slot's view must be the current one.
	const uint32_t viewAddress = Load32(manager + ManagerViewBlocks) + slot * ViewBlockBytes;
	const bool sameView = slotStaysOpen && (viewAddress & 127u) == 0 && memcmp(vm_base + viewAddress, localStore + call.viewBlock, ViewBlockBytes) == 0;
	// The job chain: the checks of the SPU library's cellSpursRunJobChain. A chain that fails
	// them is an error the original reports.
	const uint32_t chainAddress = Load32(manager + ManagerJobChain);
	const bool canStartJob = sameView && chainAddress != 0 && (chainAddress & 127u) == 0 && Load32(vm_base + chainAddress + ChainWorkloadId) <= 15u && vm_base[chainAddress + ChainStateByte] > 1u;
	if (!canStartJob && !mayDrawDirectly)
	{
		return false;
	}

	// Room in the command buffer for the hole (12 bytes of slack, as the original asks for), then
	// for the jump behind it and its padding.
	const uint32_t bufferBegin = Load32(buffer + BufferBegin);
	const uint32_t bufferEnd = Load32(buffer + BufferEnd);
	const uint32_t bufferCurrent = Load32(buffer + BufferCurrent);
	const uint32_t holeBytes = localStore[call.segment + 1u] * 16u;
	const uint32_t holeBegin = AlignUp16(bufferCurrent);
	const uint32_t holeEnd = holeBegin + holeBytes;
	if ((bufferBegin & 15u) != 0 || bufferEnd > LocalStoreBytes || bufferCurrent < bufferBegin || (bufferCurrent & 3u) != 0 || bufferCurrent + holeBytes + 12u > bufferEnd || holeEnd + 16u >= bufferEnd)
	{
		return false;
	}

	// What the flush will copy: everything since the last one.
	const uint32_t flushedBytes = Load32(localStore + LsFlushedBytes);
	const uint32_t bufferAddress = Load32(shared + SharedBufferAddress);
	const uint32_t bufferOffset = Load32(shared + SharedBufferOffset);
	const uint32_t putAddress = Load32(shared + SharedPutAddress);
	const uint32_t usedBytes = AlignUp16(holeEnd + 4u) - bufferBegin;
	if ((flushedBytes & 15u) != 0 || flushedBytes >= usedBytes || usedBytes - flushedBytes > LargestDma || bufferAddress == 0 || (bufferAddress & 15u) != 0 || putAddress == 0 || (putAddress & 15u) != 0)
	{
		return false;
	}

	// The hole, for a segment that needs no job. When it does need one after all, the translated code
	// may still take the call: what is in the hole by now is in a part of the buffer that is free.
	const uint32_t jumpOffset = holeEnd - bufferBegin + bufferOffset;
	DentWords dentWords = {};
	const Dents dents = mayDrawDirectly ? LookAtDents(localStore, call, dentWords) : Dents::None;
	const bool drawnDirectly = mayDrawDirectly && !isOutside && dents != Dents::NeedJob && WriteMeshCommands(localStore, call, dents == Dents::Settled ? &dentWords : nullptr, localStore + holeBegin, holeBytes, RsxJump | jumpOffset);
	if (!drawnDirectly && !canStartJob)
	{
		return false;
	}

	// The plain case. The hole for a job: a jump to itself at its start and at every 128-byte boundary
	// in it holds the RSX there until the geometry job has written its commands.
	for (uint32_t at = bufferCurrent; at < holeBegin; at += 4u)
	{
		Store32(localStore + at, 0);
	}
	uint32_t boundary = drawnDirectly ? holeEnd : holeBegin;
	while (boundary < holeEnd)
	{
		Store32(localStore + boundary, RsxJump | (boundary - bufferBegin + bufferOffset));
		boundary = (boundary + 128u) & ~127u;
	}
	const uint32_t holeAddress = bufferAddress + (holeBegin - bufferBegin);

	// The descriptor.
	const uint32_t descriptorAddress = Load32(manager + ManagerDescriptors) + ((slot * jobsPerSlot + jobsInSlot) << 8);
	if (!drawnDirectly)
	{
		memcpy(localStore + LsViewCopy, localStore + call.viewBlock, ViewBlockBytes);
		alignas(32) uint8_t descriptor[DescriptorBytes];
		BuildDescriptor(localStore, call, holeAddress, viewAddress, descriptor);
		if (isOutside)
		{
			Store32(descriptor + OutsideMarkOffset, OutsideMark); // for MNC_MESH_VIEW=check
		}
		memory.Put(descriptorAddress, descriptor, DescriptorBytes);
	}

	// The flush. It has to come before the job can start: the job overwrites the hole in main
	// memory, and a later copy from local store would put the jumps to themselves back. A jump to
	// the next word ends what the RSX may read so far.
	Store32(localStore + holeEnd, RsxJump | (jumpOffset + 4u));
	for (uint32_t at = holeEnd + 4u; at < bufferBegin + usedBytes; at += 4u)
	{
		Store32(localStore + at, 0);
	}
	const uint32_t newCurrent = bufferBegin + usedBytes;
	Store32(buffer + BufferCurrent, newCurrent);
	memory.Put(bufferAddress + flushedBytes, localStore + bufferBegin + flushedBytes, usedBytes - flushedBytes);
	// The original stores a whole register here; only its first word is ever used.
	const uint32_t bufferCallback = Load32(buffer + BufferCallback);
	Store32(localStore + LsFlushedBytes, usedBytes);
	Store32(localStore + LsFlushedBytes + 4u, bufferCallback - bufferEnd);
	Store32(localStore + LsFlushedBytes + 8u, bufferBegin - newCurrent);
	Store32(localStore + LsFlushedBytes + 12u, bufferEnd - bufferCallback);
	if (shared[SharedNoReadBack] == 0)
	{
		// On the console this read makes sure the copy above has arrived before the put pointer
		// moves. Puts are complete at once here; the bytes are kept as they were for the job.
		memcpy(localStore + LsReadBack, vm_base + Load32(shared + SharedReadBackAddress), 16);
	}
	Store32(localStore + LsPutWord, jumpOffset);
	memory.Put(putAddress, localStore + LsPutWord, 4u);

	if (drawnDirectly)
	{
		s_drawnDirectly++;
		s_dentedDirectly += dents == Dents::Settled ? 1u : 0u;
		return true; // no job: the slot stays as it is
	}
	s_dentedJobs += dents != Dents::None ? 1u : 0u;

	// The job command goes over the END the last one left, and a new END behind it first.
	Store32(manager + ManagerJobsInSlot, jobsInSlot + 1u);
	const uint32_t commandIndex = slot * (jobsPerSlot + 4u) + jobsInSlot + 1u;
	const uint32_t commandAddress = Load32(manager + ManagerCommandLists) + commandIndex * 8u;
	memory.PutCommand(commandAddress + 8u, JobChainEnd);
	memory.PutCommand(commandAddress, descriptorAddress & Load64(localStore + LsJobCommandMask));
	memory.RunJobChain(chainAddress);
	return true;
}

enum class SubmitMode
{
	Off,
	Shadow,
	Native
};

// Reads MNC_GEOMETRY_SUBMIT (see the top of this file).
SubmitMode
ParseMode()
{
	const char *text = getenv("MNC_GEOMETRY_SUBMIT");
	if (text == nullptr || *text == 0 || strcmp(text, "0") == 0)
	{
		return SubmitMode::Off;
	}
	if (strcmp(text, "native") == 0 || strcmp(text, "shadow") == 0)
	{
		fprintf(stderr, "[mnc-submit] MNC_GEOMETRY_SUBMIT=%s\n", text);
		return *text == 'n' ? SubmitMode::Native : SubmitMode::Shadow;
	}
	fprintf(stderr, "[mnc-submit] MNC_GEOMETRY_SUBMIT=%s not understood, hooks off\n", text);
	return SubmitMode::Off;
}

SubmitMode
Mode()
{
	static const SubmitMode mode = ParseMode();
	return mode;
}

// The arguments of a submit, from the caller's registers.
SubmitCall
CallFromRegisters(const u128 *registers)
{
	SubmitCall call;
	call.manager = registers[3]._u32[0];
	call.commandBuffer = registers[4]._u32[0];
	call.segment = registers[5]._u32[0];
	call.skinAddress = registers[6]._u32[0];
	call.jobParameters = registers[7]._u32[0];
	call.viewBlock = registers[8]._u32[0];
	call.drawWord = registers[9]._u32[0];
	call.shared = registers[10]._u32[0];
	call.stackPointer = registers[1]._u32[0];
	return call;
}

// shadow: the call the exit hook will look at, and what came out so far. The render job runs on
// one thread at a time, but not always on the same one.
struct ShadowState
{
	bool pending = false;
	SubmitCall call = {};
	std::unique_ptr<uint8_t[]> localStore; // LocalStoreBytes as they were on entry, allocated on first use
	RecordedMemory memory;
};

thread_local ShadowState t_shadow;

std::atomic<uint32_t> s_compared; // calls the native submit took
std::atomic<uint32_t> s_notHandled; // calls it left to the translated code
std::atomic<uint32_t> s_storeMismatches; // different local store
std::atomic<uint32_t> s_memoryMismatches; // different main memory
std::atomic<uint32_t> s_detailsPrinted; // mismatches described so far
std::atomic<uint64_t> s_nextTotalsNs; // when the totals are printed next

// True for the parts of the local store that hold nothing once the submit has returned: its stack,
// the SPURS library's two scratch lines, and the bytes read back, which may change between the two runs.
bool
IsIgnored(uint32_t address, uint32_t stackPointer)
{
	return (address + DeadStackBytes >= stackPointer && address < stackPointer + LinkAreaBytes) || (address >= LsScratchLines && address < LsScratchLinesEnd) || (address >= LsReadBack && address < LsReadBack + 16u);
}

// Compares two local stores. Result: the first address that differs, or LocalStoreBytes.
uint32_t
FirstDifference(const uint8_t *first, const uint8_t *second, uint32_t stackPointer)
{
	for (uint32_t block = 0; block < LocalStoreBytes; block += 256u)
	{
		if (memcmp(first + block, second + block, 256) == 0)
		{
			continue;
		}
		for (uint32_t address = block; address < block + 256u; address++)
		{
			if (first[address] != second[address] && !IsIgnored(address, stackPointer))
			{
				return address;
			}
		}
	}
	return LocalStoreBytes;
}

// Compares the puts of the native submit with what the translated code left in main memory. The
// hole is left out: a geometry job may have written its commands there by now. Result: the
// address of the first byte that differs, or 0.
uint32_t
FirstMemoryDifference(const RecordedMemory &memory)
{
	// The descriptor is the first put, and names the hole: address at 0xE8, 16-byte units at 0xA1.
	const uint8_t *descriptor = memory.data;
	const uint32_t holeAddress = Load32(descriptor + 0xE8);
	const uint32_t holeBytes = descriptor[0xA1] * 16u;
	for (uint32_t i = 0; i < memory.recordCount; i++)
	{
		const RecordedMemory::Record &record = memory.records[i];
		for (uint32_t offset = 0; offset < record.size; offset++)
		{
			const uint32_t address = record.address + offset;
			if (address - holeAddress >= holeBytes && memory.data[record.dataOffset + offset] != vm_base[address])
			{
				return address;
			}
		}
	}
	return 0;
}

// shadow: runs the native submit on the copy of the local store and compares the outcome with what
// the translated code has just left behind.
void
CompareWithNative(const spu_context *ctx, ShadowState &shadow)
{
	shadow.memory.Clear();
	if (!SubmitSegment(shadow.localStore.get(), shadow.call, shadow.memory, false))
	{
		s_notHandled.fetch_add(1u);
	}
	else
	{
		s_compared.fetch_add(1u);
		const uint32_t storeAddress = FirstDifference(shadow.localStore.get(), ctx->ls, shadow.call.stackPointer);
		const uint32_t memoryAddress = FirstMemoryDifference(shadow.memory);
		s_storeMismatches.fetch_add(storeAddress != LocalStoreBytes ? 1u : 0u);
		s_memoryMismatches.fetch_add(memoryAddress != 0 || shadow.memory.recordCount != 5u ? 1u : 0u);
		if ((storeAddress != LocalStoreBytes || memoryAddress != 0 || shadow.memory.recordCount != 5u) && s_detailsPrinted.fetch_add(1u) < 20u)
		{
			fprintf(stderr, "[mnc-submit] MISMATCH: local store %05X, main memory %08X, %u puts; first put %08X, segment %05X, sp %05X\n", storeAddress, memoryAddress, shadow.memory.recordCount, shadow.memory.records[0].address, shadow.call.segment, shadow.call.stackPointer);
		}
	}

	const uint64_t now = NowNanoseconds();
	uint64_t due = s_nextTotalsNs.load();
	if (now >= due && s_nextTotalsNs.compare_exchange_strong(due, now + 5000000000ull))
	{
		fprintf(stderr, "[mnc-submit] shadow: %u calls compared, %u wrong local store, %u wrong main memory, %u left to the translated code\n", s_compared.load(), s_storeMismatches.load(), s_memoryMismatches.load(), s_notHandled.load());
	}
}

} // namespace

// mnc: job 0x7D4D LS 0x8280, the geometry submit's entry (see the top of this file).
// Result: nonzero when the native submit has done the work; zero to let the translated code run.
int
mnc_geometry_submit_entry(spu_context *ctx)
{
	const SubmitMode mode = Mode();
	if (mode == SubmitMode::Native)
	{
		if (g_spu_native_submit_off)
		{
			return 0;
		}
		if (g_spu_native_submit_slow)
		{
			ps3_hold(g_spu_native_submit_slow);
		}
		LiveMemory memory(ctx);
		// The callers do not look at the result register.
		const SubmitCall call = CallFromRegisters(ctx->gpr);
		const bool submitted = SubmitSegment(ctx->ls, call, memory, DrawsFixedMeshesDirectly());
		if (IsUsableBlock(call.segment, SegmentBytes))
		{
			CountSegment(ctx->ls + call.segment, submitted);
		}
		return submitted ? 1 : 0;
	}
	if (mode == SubmitMode::Shadow)
	{
		ShadowState &shadow = t_shadow;
		if (!shadow.localStore)
		{
			shadow.localStore.reset(new uint8_t[LocalStoreBytes]);
		}
		memcpy(shadow.localStore.get(), ctx->ls, LocalStoreBytes);
		shadow.call = CallFromRegisters(ctx->gpr);
		shadow.pending = true;
	}
	return 0;
}

// mnc: job 0x7D4D LS 0x8CA4, the geometry submit's return, reached only when the translated code
// ran. Looks at the call the entry hook kept, if it kept one.
void
mnc_geometry_submit_exit(const spu_context *ctx)
{
	ShadowState &shadow = t_shadow;
	if (shadow.pending)
	{
		shadow.pending = false;
		CompareWithNative(ctx, shadow);
	}
}
