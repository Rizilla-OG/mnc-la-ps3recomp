// mnc: reads and writes the numbers of an SPU program that runs as translated code: its registers and its local store.
//
// For the native versions of loops in the game's sound programs (mnc_sound_*.cpp, mnc_mp3_huffman.cpp) and of the parts
// of the rivals' planner (mnc_driver_*.cpp).
// Numbers in the local store are big endian, as the game has them. In spu_context the registers are in our own
// order already, four words each, the SPU's "preferred slot" for single values first. Needs AVX2 and FMA3.

#ifndef MNC_SPU_VALUES_H
#define MNC_SPU_VALUES_H

#include <spu_context.h>

#include <immintrin.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iterator>

// Puts this thread into the SPU's single precision mode (runtime/spu/spu_channels.c). The translated code asks
// for it before its own operations and expects to find it on after a hook too.
extern "C" void spu_float_rz_enter(void);

namespace SpuValues
{

constexpr uint32_t LocalStoreMask = SPU_LS_SIZE - 1;
constexpr uint32_t FloatBytes = 4;
constexpr uint32_t VectorBytes = 16;

// The word in the first slot of an SPU register: an address or a number.
inline uint32_t
Word(const spu_context *ctx, const int registerNumber)
{
	return ctx->gpr[registerNumber]._u32[0];
}

// The float in the first slot of an SPU register.
inline float
Float(const spu_context *ctx, const int registerNumber)
{
	float value;
	memcpy(&value, &ctx->gpr[registerNumber]._u32[0], sizeof value);
	return value;
}

// Sets the first slot of an SPU register. The other three stay.
inline void
SetFloat(spu_context *ctx, const int registerNumber, const float value)
{
	memcpy(&ctx->gpr[registerNumber]._u32[0], &value, sizeof value);
}

// All four floats of an SPU register, the first one in the lowest lane.
inline __m128
Vector(const spu_context *ctx, const int registerNumber)
{
	return _mm_loadu_ps(reinterpret_cast<const float *>(ctx->gpr[registerNumber]._u32));
}

// Whether an array of floats lies inside the local store in one piece and where floats lie. An SPU address wraps
// around at the end; the game's arrays never do that, and one that did would go to the translated code.
inline bool
Inside(const uint32_t address, const uint32_t bytes)
{
	return (address & (FloatBytes - 1)) == 0 && (address & LocalStoreMask) + bytes <= SPU_LS_SIZE;
}

// Where an SPU address lies in our memory.
inline uint8_t *
LocalStore(const spu_context *ctx, const uint32_t address)
{
	return ctx->ls + (address & LocalStoreMask);
}

// Single words and floats of the local store.
inline uint32_t
LoadWord(const uint8_t *from)
{
	uint32_t value;
	memcpy(&value, from, sizeof value);
	return __builtin_bswap32(value);
}

inline void
StoreWord(uint8_t *to, const uint32_t value)
{
	const uint32_t swapped = __builtin_bswap32(value);
	memcpy(to, &swapped, sizeof swapped);
}

inline float
LoadFloat(const uint8_t *from)
{
	const uint32_t bits = LoadWord(from);
	float value;
	memcpy(&value, &bits, sizeof value);
	return value;
}

inline void
StoreFloat(uint8_t *to, const float value)
{
	uint32_t bits;
	memcpy(&bits, &value, sizeof bits);
	StoreWord(to, bits);
}

// Turns the bytes of each of four 32-bit numbers around, between the game's order and ours.
inline __m128i
SwapBytes(const __m128i values)
{
	return _mm_shuffle_epi8(values, _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12));
}

// Four floats of the local store, the first one in the lowest lane.
inline __m128
LoadVector(const uint8_t *from)
{
	return _mm_castsi128_ps(SwapBytes(_mm_loadu_si128(reinterpret_cast<const __m128i *>(from))));
}

inline void
StoreVector(uint8_t *to, const __m128 values)
{
	_mm_storeu_si128(reinterpret_cast<__m128i *>(to), SwapBytes(_mm_castps_si128(values)));
}

// Writes all four floats of an SPU register.
inline void
SetVector(spu_context *ctx, const int registerNumber, const __m128 values)
{
	_mm_storeu_ps(reinterpret_cast<float *>(ctx->gpr[registerNumber]._u32), values);
}

// Writes the same word to all four slots of an SPU register, as the SPU's own arithmetic on an address does.
inline void
SetAllWords(spu_context *ctx, const int registerNumber, const uint32_t value)
{
	std::fill(std::begin(ctx->gpr[registerNumber]._u32), std::end(ctx->gpr[registerNumber]._u32), value);
}

// Adds to all four slots of an SPU register, as the SPU does when it counts.
inline void
AddToAllWords(spu_context *ctx, const int registerNumber, const uint32_t value)
{
	uint32_t *const words = ctx->gpr[registerNumber]._u32;
	std::transform(words, words + 4, words, [value](const uint32_t word)
		{ return word + value; });
}

} // namespace SpuValues

#endif // MNC_SPU_VALUES_H
