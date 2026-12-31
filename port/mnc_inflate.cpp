// mnc: a native inner loop for the game's unzip task.
//
// What the game does. Its streamed data (map, cars, textures) is stored deflated (RFC 1951). An SPU task unzips
// it while the player drives: a port of the zlib library that works on buffers in the SPU's local store. Nearly
// all of its time goes into one function, the loop that decodes while there is plenty of input and room. On the SPU
// each code read and each byte written is a load, a shuffle and a store of 16 bytes; translated one by one, that
// cost about a fifth of a core on a small machine for as long as something streams in.
//
// What this file replaces. Only that loop. It reads and writes the task's own state in the local store, with the
// same tables, and stops at the same place, so the rest of the task (new tables, the ends of buffers, damaged
// data) stays translated code and cannot tell the difference.
//
// How it is hooked. The port has its own translation of the task (mnc_spu_tasks.cpp), made with
// spu_lifter.py --native-entry 0x5A40=mnc_inflate_entry. MNC_INFLATE=0 leaves the loop to the translated code.
//
// Everything in the local store is big endian, but for the deflated data, which is a string of bits that begins at
// the lowest bit of its first byte.

#include <spu_context.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>

// The hook at the start of the function, called by the translated task.
extern "C" int mnc_inflate_entry(const spu_context *ctx);

namespace
{

constexpr uint32_t LocalStoreMask = SPU_LS_SIZE - 1;

// The stream, as zlib lays it out for its caller: offsets of its 32-bit fields.
namespace Stream
{
constexpr uint32_t In = 0; // address of the next byte to read
constexpr uint32_t InLeft = 4; // bytes there
constexpr uint32_t Out = 12; // address of the next byte to write
constexpr uint32_t OutLeft = 16; // room there, in bytes
constexpr uint32_t State = 28; // address of what follows
constexpr uint32_t Bytes = 32;
} // namespace Stream

// zlib's own state: offsets of the 32-bit fields the loop uses.
namespace State
{
constexpr uint32_t WindowSize = 40; // bytes the window has room for
constexpr uint32_t WindowFilled = 44; // bytes in it
constexpr uint32_t WindowNext = 48; // where in it the next byte goes; it is a ring
constexpr uint32_t Window = 52; // address: output of earlier calls that may be repeated
constexpr uint32_t Bits = 56; // bits read but not used, the next one lowest
constexpr uint32_t BitCount = 60; // how many
constexpr uint32_t LengthTable = 76; // address: codes for literals and lengths
constexpr uint32_t DistanceTable = 80; // address: codes for distances
constexpr uint32_t LengthTableBits = 84; // how many bits pick an entry
constexpr uint32_t DistanceTableBits = 88;
constexpr uint32_t Bytes = 92;
} // namespace State

// The loop runs while at least this much is left, so that it need not look in the middle of a step: the longest
// step takes 48 bits and writes 258 bytes.
constexpr uint32_t LeastIn = 6;
constexpr uint32_t LeastOut = 258;

// The longest repetition a step writes.
constexpr uint32_t LongestRepeat = 258;

// Room there must be behind the input. The reader takes eight bytes at once, and is at most one byte past the end by then.
constexpr uint32_t ReadRoom = 9;

// Words in the game's byte order.
uint32_t
Load(const uint8_t *from)
{
	uint32_t value;
	memcpy(&value, from, sizeof value);
	return __builtin_bswap32(value);
}

void
Store(uint8_t *to, const uint32_t value)
{
	const uint32_t swapped = __builtin_bswap32(value);
	memcpy(to, &swapped, sizeof swapped);
}

bool
Enabled()
{
	static const bool enabled = []
	{
		const char *const setting = getenv("MNC_INFLATE");
		return setting == nullptr || atoi(setting) != 0;
	}();
	return enabled;
}

// Whether a buffer lies inside the local store in one piece.
bool
Inside(const uint32_t address, const uint32_t bytes)
{
	return address < SPU_LS_SIZE && bytes <= SPU_LS_SIZE - address;
}

// An entry of a code table.
struct Code
{
	// What the code means. 0: a literal. With IsBase: a length or distance, the low four bits say how many bits
	// follow to add to it. With neither that nor any of Special: the code is longer, the low four bits say how many
	// bits pick an entry of a second table.
	uint32_t kind = 0;
	uint32_t bits = 0; // length of the code
	uint32_t value = 0; // the literal, the base, or the start of the second table in entries

	static constexpr uint32_t IsBase = 16;
	static constexpr uint32_t Special = 32 | 64; // the block's end, or no such code
	static constexpr uint32_t CountMask = 15;

	bool
	IsLonger() const
	{
		return (kind & (IsBase | Special)) == 0;
	}
};

// A code table in the local store: four bytes an entry.
struct CodeTable
{
	const uint8_t *localStore;
	uint32_t address;
	uint32_t firstMask; // the bits that pick an entry

	Code
	Entry(const uint32_t number) const
	{
		const uint8_t *const at = localStore + ((address + number * 4) & LocalStoreMask & ~3u);
		Code code;
		code.kind = at[0];
		code.bits = at[1];
		code.value = static_cast<uint32_t>(at[2]) << 8 | at[3];
		return code;
	}
};

// A mask of this many bits.
uint32_t
LowBits(const uint32_t count)
{
	return (1u << count) - 1;
}

// The deflated data, bit by bit.
struct BitReader
{
	uint64_t bits; // the next bit is the lowest. Above `count` are bits that will be read again: they are right too.
	uint32_t count;
	const uint8_t *next; // the first byte not in `count`

	// Has at least 56 bits ready afterwards.
	void
	Fill()
	{
		uint64_t more;
		memcpy(&more, next, sizeof more);
		bits |= more << count;
		next += (63 - count) >> 3;
		count |= 56;
	}

	// Leaves out bits.
	void
	Skip(const uint32_t number)
	{
		bits >>= number;
		count -= number;
	}

	// The next bits as a number.
	uint32_t
	Take(const uint32_t number)
	{
		const uint32_t taken = static_cast<uint32_t>(bits) & LowBits(number);
		Skip(number);
		return taken;
	}

	// The first byte none of whose bits is used.
	const uint8_t *
	FirstUnused() const
	{
		return next - (count >> 3);
	}

	// Reads one code and leaves out its bits.
	Code
	Read(const CodeTable &table)
	{
		Code code = table.Entry(static_cast<uint32_t>(bits) & table.firstMask);
		Skip(code.bits);
		if (code.kind != 0 && code.IsLonger())
		{
			code = table.Entry(code.value + (static_cast<uint32_t>(bits) & LowBits(code.kind & Code::CountMask)));
			Skip(code.bits);
		}
		return code;
	}
};

// Copies in the order of the bytes, as a repetition wants it: with `from` close behind `to`, what was just written
// is read again. Writes not a byte more than asked for.
uint8_t *
Repeat(uint8_t *to, const uint8_t *from, uint32_t bytes)
{
	if (to - from >= 8 || from >= to + bytes)
	{
		for (; bytes >= 8; bytes -= 8, to += 8, from += 8)
		{
			uint64_t eight;
			memcpy(&eight, from, sizeof eight);
			memcpy(to, &eight, sizeof eight);
		}
	}
	for (; bytes > 0; bytes--)
	{
		*to++ = *from++;
	}
	return to;
}

// The output of earlier calls, a ring.
struct Window
{
	const uint8_t *start;
	uint32_t size, filled, next;

	// Writes a repetition that begins `back` bytes before the oldest output of this call. The part that the window does
	// not have follows from the output itself, `distance` bytes back.
	uint8_t *
	Repeat(uint8_t *to, const uint32_t back, uint32_t bytes, const uint32_t distance) const
	{
		uint32_t at = next >= back ? next - back : next + size - back;
		uint32_t here = back < bytes ? back : bytes; // bytes from the window
		bytes -= here;
		while (here > 0)
		{
			const uint32_t toEnd = size - at;
			const uint32_t piece = here < toEnd ? here : toEnd;
			to = ::Repeat(to, start + at, piece);
			here -= piece;
			at = 0;
		}
		return ::Repeat(to, to - distance, bytes);
	}
};

} // namespace

// mnc: the unzip task (program 67B50FEC...), LS 0x5A40, zlib's fast loop. r3 = the stream, r4 = the room there was for
// output when the caller was called: what was written since then is still there to be repeated.
// Returns 1 when it stopped for want of input or room, as the function would. At the end of a block and at a code
// that means nothing it has kept all before that code and returns 0; the translated function then does the rest.
int
mnc_inflate_entry(const spu_context *ctx)
{
	const uint32_t streamAddress = ctx->gpr[3]._u32[0] & LocalStoreMask;
	if (!Enabled() || !Inside(streamAddress, Stream::Bytes))
	{
		return 0;
	}
	uint8_t *const localStore = ctx->ls;
	uint8_t *const stream = localStore + streamAddress;
	const uint32_t inAddress = Load(stream + Stream::In), inLeft = Load(stream + Stream::InLeft);
	const uint32_t outAddress = Load(stream + Stream::Out), outLeft = Load(stream + Stream::OutLeft);
	const uint32_t stateAddress = Load(stream + Stream::State);
	const uint32_t written = ctx->gpr[4]._u32[0] - outLeft; // by the caller, before this call
	if (inLeft < LeastIn || outLeft < LeastOut || !Inside(stateAddress, State::Bytes) || !Inside(inAddress, inLeft) ||
		!Inside(inAddress + inLeft, ReadRoom) || !Inside(outAddress, outLeft) || written > outAddress)
	{
		return 0;
	}

	uint8_t *const state = localStore + stateAddress;
	const uint32_t windowAddress = Load(state + State::Window);
	const Window window = {localStore + (windowAddress & LocalStoreMask), Load(state + State::WindowSize),
		Load(state + State::WindowFilled), Load(state + State::WindowNext)};
	const bool isWindowRight = window.filled == 0 ||
							   (Inside(windowAddress, window.size) && window.filled <= window.size && window.next <= window.size);
	const uint32_t bitCount = Load(state + State::BitCount); // zlib gives whole bytes back before it comes here
	const uint32_t lengthBits = Load(state + State::LengthTableBits), distanceBits = Load(state + State::DistanceTableBits);
	if (!isWindowRight || bitCount > 7 || lengthBits > 15 || distanceBits > 15)
	{
		return 0;
	}
	const CodeTable lengths = {localStore, Load(state + State::LengthTable), LowBits(lengthBits)};
	const CodeTable distances = {localStore, Load(state + State::DistanceTable), LowBits(distanceBits)};

	const uint8_t *const inEnough = localStore + inAddress + inLeft - (LeastIn - 1); // go on below this
	uint8_t *out = localStore + outAddress;
	const uint8_t *const outEnough = out + outLeft - (LeastOut - 1);
	const uint8_t *const outFirst = out - written;

	// Bits above the count are taken as right, so there must be none.
	const uint64_t held = Load(state + State::Bits) & LowBits(bitCount);
	BitReader reader = {held, bitCount, localStore + inAddress};
	BitReader before; // the reader ahead of the current step
	bool isDone = true;
	do
	{
		reader.Fill();
		before = reader;
		const Code length = reader.Read(lengths);
		if (length.kind == 0)
		{
			*out++ = static_cast<uint8_t>(length.value);
			continue;
		}
		if ((length.kind & Code::IsBase) == 0)
		{
			isDone = false;
			break;
		}
		const uint32_t bytes = length.value + reader.Take(length.kind & Code::CountMask);
		const Code back = reader.Read(distances);
		if ((back.kind & Code::IsBase) == 0 || bytes > LongestRepeat)
		{
			isDone = false;
			break;
		}
		const uint32_t distance = back.value + reader.Take(back.kind & Code::CountMask);
		const uint32_t here = static_cast<uint32_t>(out - outFirst); // bytes of output that can be repeated
		if (distance <= here)
		{
			out = Repeat(out, out - distance, bytes);
		}
		else if (distance - here <= window.filled)
		{
			out = window.Repeat(out, distance - here, bytes, distance);
		}
		else
		{
			isDone = false;
			break;
		}
	} while (reader.FirstUnused() < inEnough && out < outEnough);
	if (!isDone)
	{
		reader = before;
	}

	// Whole bytes that were read but not used go back.
	const uint8_t *const in = reader.FirstUnused();
	const uint32_t bitsLeft = reader.count & 7;
	Store(state + State::Bits, static_cast<uint32_t>(reader.bits) & LowBits(bitsLeft));
	Store(state + State::BitCount, bitsLeft);
	const uint32_t inNow = static_cast<uint32_t>(in - localStore), outNow = static_cast<uint32_t>(out - localStore);
	Store(stream + Stream::In, inNow);
	Store(stream + Stream::InLeft, inAddress + inLeft - inNow);
	Store(stream + Stream::Out, outNow);
	Store(stream + Stream::OutLeft, outAddress + outLeft - outNow);
	return isDone ? 1 : 0;
}
