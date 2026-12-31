// mnc: native versions of the heaviest steps of the game's MP3 decoder.
//
// What the game does. Midnight Club's sound runs in Sony's MultiStream mixer, an SPU program. Music,
// speech and ambient sound are stored as MP3, and the mixer decodes them itself, about a
// dozen streams at a time, all the time. As translated SPU code that alone takes a quarter of a
// core, on a thread that has to finish on time: when it does not, the sound crackles.
//
// What this file replaces. The decoder is a plain MPEG-1 Layer III one (ISO/IEC 11172-3). A few small
// functions of it do most of the work, all of it textbook math on arrays of floats:
//   mnc_mp3_transform   inverse 36-point transform of one frequency band, with overlap
//   mnc_mp3_dct         32-point cosine transform of one time slot, for the synthesis filter
//   mnc_mp3_window      the synthesis filter's window: 32 samples out
//   mnc_mp3_smooth      the butterflies between neighbouring frequency bands (alias reduction)
//   mnc_mp3_empty_bands the bands without any sound: only what the last block left over
//   mnc_mp3_clear_work, mnc_mp3_clear_lines   zeros into the work memory and behind a block's last frequency line
// They are written here from the formulas in the standard. The SPU code uses the usual fast algorithms
// with few multiplications, one number at a time. This code multiplies by the whole cosine
// matrix, eight numbers at a time, which is shorter and on a CPU with FMA also faster.
//
// How it is hooked. The lifter puts a call into the translated functions (tools/spu_lifter.py
// --native-entry). A nonzero result means that the work is done and the function returns.
// MNC_MP3_DECODER=0 leaves all of it to the translated code.
//
// The results of the first three are not equal to the last bit, since the additions happen in another order. The
// differences are in the 24th bit of a float; the samples that come out have 16. Those of the others are.
//
// All arrays are in the SPU's local store, big endian like everything the game stores.

#include "mnc_sound_native.h"

#include <spu_context.h>

#include <immintrin.h>

#include <cmath>
#include <cstdint>
#include <cstring>

// The hooks the translated decoder calls.
extern "C" int mnc_mp3_transform(const spu_context *ctx);
extern "C" int mnc_mp3_dct(const spu_context *ctx);
extern "C" int mnc_mp3_window(spu_context *ctx);
extern "C" int mnc_mp3_smooth(const spu_context *ctx);
extern "C" int mnc_mp3_empty_bands(const spu_context *ctx);
extern "C" int mnc_mp3_clear_work(const spu_context *ctx);
extern "C" int mnc_mp3_clear_lines(const spu_context *ctx);

// Puts this thread into the SPU's way of rounding (runtime/spu/spu_channels.c). The translated code asks for it
// before its own operations and expects to find it on after a hook too.
extern "C" void spu_float_rz_enter(void);

namespace
{

constexpr uint32_t LocalStoreMask = SPU_LS_SIZE - 1;

// Fixed places in the decoder's local store.
constexpr uint32_t LsRingOffset = 0x29A40u; // word, 0..15: where the current time slot is in the rings
constexpr uint32_t LsRingsLeft = 0x29980u; // word: address of the two rings of channel 0
constexpr uint32_t LsRingsRight = 0x29A10u; // word: the same for channel 1
constexpr uint32_t LsWindow = 0x27F00u; // the synthesis window, floats
constexpr uint32_t RingBytes = 0x440u; // size of one ring: 16 rows of 16 floats, and one row more
constexpr uint32_t LsSmoothSame = 0x249A0u; // eight floats, cs in the standard: what a line keeps of itself
constexpr uint32_t LsSmoothOther = 0x249C0u; // eight floats, ca in the standard: what it gets of the other one

constexpr int BandLines = 18; // frequency lines in one band
constexpr int HalfLines = BandLines / 2;
constexpr int Bands = 32;
constexpr int HalfBands = Bands / 2;
constexpr int WindowRow = 16; // window values that make up one sample

constexpr double Pi = 3.14159265358979323846;

// The cosines, each table laid out so that one input value goes with one row of outputs.
struct CosineTables
{
	// Transform: row = input line, column = output pair. Eight columns at a time, so the
	// rows are padded from 9 to 16.
	alignas(32) float transformEven[HalfLines][16] = {};
	alignas(32) float transformOdd[HalfLines][16] = {};

	// DCT: row = input pair (k and 31 - k), column = output number / 2.
	alignas(32) float dctEven[HalfBands][HalfBands] = {};
	alignas(32) float dctOdd[HalfBands][HalfBands] = {};

	CosineTables();
};

CosineTables::CosineTables()
{
	for (int line = 0; line < HalfLines; line++)
	{
		for (int pair = 0; pair < HalfLines; pair++)
		{
			const double angle = Pi * (2 * pair + 1) / 36.0;
			transformEven[line][pair] = (float)cos(angle * (2 * line));
			transformOdd[line][pair] = (float)cos(angle * (2 * line + 1));
		}
	}
	for (int input = 0; input < HalfBands; input++)
	{
		for (int output = 0; output < HalfBands; output++)
		{
			const double angle = Pi * (2 * input + 1) / 64.0;
			dctEven[input][output] = (float)cos(angle * (2 * output));
			dctOdd[input][output] = (float)cos(angle * (2 * output + 1));
		}
	}
}

const CosineTables Tables;

// Whether to do the work here (MNC_MP3_DECODER, on unless set to 0).
bool
Enabled()
{
	static const bool setting = SoundNative::ReadSetting("MNC_MP3_DECODER");
	return SoundNative::IsOn(setting);
}

// The word in the first slot of an SPU register: an address or a number argument.
uint32_t
Argument(const spu_context *ctx, const int registerNumber)
{
	return ctx->gpr[registerNumber]._u32[0];
}

uint8_t *
LocalStore(const spu_context *ctx, const uint32_t address)
{
	return ctx->ls + (address & LocalStoreMask);
}

// Whether an array lies inside the local store in one piece. An SPU address wraps around at the
// end; the decoder never does that, and an array that did would go to the translated code.
bool
Inside(const uint32_t address, const uint32_t bytes)
{
	return (address & LocalStoreMask) + bytes <= SPU_LS_SIZE;
}

uint32_t
LoadWord(const uint8_t *from)
{
	uint32_t value;
	memcpy(&value, from, sizeof value);
	return __builtin_bswap32(value);
}

float
LoadFloat(const uint8_t *from)
{
	const uint32_t bits = LoadWord(from);
	float value;
	memcpy(&value, &bits, sizeof value);
	return value;
}

void
StoreFloat(uint8_t *to, const float value)
{
	uint32_t bits;
	memcpy(&bits, &value, sizeof bits);
	bits = __builtin_bswap32(bits);
	memcpy(to, &bits, sizeof bits);
}

// Turns the bytes of each of eight 32-bit numbers around, between the game's order and ours.
__m256i
SwapBytes(const __m256i values)
{
	const __m256i order = _mm256_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12,
		3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
	return _mm256_shuffle_epi8(values, order);
}

__m256
LoadFloats(const uint8_t *from)
{
	return _mm256_castsi256_ps(SwapBytes(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(from))));
}

// Eight floats in reverse order: from[7] comes first.
__m256
LoadFloatsBackwards(const uint8_t *from)
{
	// Turning all 16 bytes of a half around reverses its four floats and the bytes of each,
	// and the bytes have to be turned anyway. Then the halves change places.
	const __m256i order = _mm256_setr_epi8(15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0,
		15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0);
	const __m256i turned = _mm256_shuffle_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(from)), order);
	return _mm256_castsi256_ps(_mm256_permute2x128_si256(turned, turned, 1));
}

// The other way. Rounding toward zero, a sum with +0 is never -0, and the SPU has no -0.
void
StoreFloats(uint8_t *to, const __m256 values)
{
	const __m256i bits = _mm256_castps_si256(_mm256_add_ps(values, _mm256_setzero_ps()));
	_mm256_storeu_si256(reinterpret_cast<__m256i *>(to), SwapBytes(bits));
}

void
StoreFloatsBackwards(uint8_t *to, const __m256 values)
{
	const __m256 halves = _mm256_permute2f128_ps(values, values, 1);
	StoreFloats(to, _mm256_shuffle_ps(halves, halves, _MM_SHUFFLE(0, 1, 2, 3)));
}

// Whether two arrays have nothing in common. Both lie inside the local store in one piece.
bool
AreApart(const uint32_t first, const uint32_t firstBytes, const uint32_t second, const uint32_t secondBytes)
{
	const uint32_t one = first & LocalStoreMask;
	const uint32_t other = second & LocalStoreMask;
	return one + firstBytes <= other || other + secondBytes <= one;
}

// Stores eight floats in the game's byte order, as raw 32-bit numbers. "to" is 32-byte aligned.
void
StoreSwapped(uint32_t *to, const __m256 values)
{
	_mm256_store_si256(reinterpret_cast<__m256i *>(to), SwapBytes(_mm256_castps_si256(values)));
}

float
Sum(const __m256 values)
{
	__m128 sum = _mm_add_ps(_mm256_castps256_ps128(values), _mm256_extractf128_ps(values, 1));
	sum = _mm_add_ps(sum, _mm_movehl_ps(sum, sum));
	return _mm_cvtss_f32(_mm_add_ss(sum, _mm_movehdup_ps(sum)));
}

// Cuts a sample to 16 bits, as the game does: limited to +-32767, the fraction dropped.
void
StoreSample(uint8_t *to, const float value)
{
	const float limited = fminf(fmaxf(value, -32767.0f), 32767.0f);
	const uint16_t sample = __builtin_bswap16((uint16_t)(int16_t)(int)limited);
	memcpy(to, &sample, sizeof sample);
}

} // namespace

// mnc: MultiStream's decoder, LS 0x221A0: the inverse transform of one frequency band (long blocks).
// r3 = 18 frequency lines, r4 = 18 values left over from this band's last block, r5 = the same
// for the next block (written), r6 = 36 window values, r7 = where the 18 output values go, one
// in each time slot, so 32 floats apart.
//
// The standard's formula is x[i] = sum of X[k] cos(pi / 72 (2 i + 19) (2 k + 1)), i = 0..35. The game's
// window has the factor 1 / (2 cos(pi / 72 (2 i + 19))) in it. With that taken out, each output is a
// sum of (X[k] + X[k - 1]) cos(k pi / 36 (2 i + 19)), and since the cosine is symmetric, nine
// sums over the even k and nine over the odd k give all 36.
int
mnc_mp3_transform(const spu_context *ctx)
{
	const uint32_t linesAddress = Argument(ctx, 3);
	const uint32_t previousAddress = Argument(ctx, 4);
	const uint32_t nextAddress = Argument(ctx, 5);
	const uint32_t windowAddress = Argument(ctx, 6);
	const uint32_t outputAddress = Argument(ctx, 7);
	constexpr uint32_t BlockBytes = BandLines * sizeof(float);
	constexpr uint32_t SlotBytes = Bands * sizeof(float);

	// Another entry point of the same translated function: not a call of this step.
	if (!Enabled() || ctx->merge_entry != 0)
	{
		return 0;
	}
	if (!Inside(linesAddress, BlockBytes) || !Inside(previousAddress, BlockBytes) ||
		!Inside(nextAddress, BlockBytes) || !Inside(windowAddress, 2 * BlockBytes) ||
		!Inside(outputAddress, BandLines * SlotBytes))
	{
		return 0;
	}

	const uint8_t *const lines = LocalStore(ctx, linesAddress);
	__m256 evenSum = _mm256_setzero_ps();
	__m256 oddSum = _mm256_setzero_ps();
	__m128 evenLast = _mm_setzero_ps(); // the ninth column
	__m128 oddLast = _mm_setzero_ps();
	float before = 0.0f;
	for (int line = 0; line < HalfLines; line++)
	{
		const float even = LoadFloat(lines + 8 * line);
		const float odd = LoadFloat(lines + 8 * line + 4);
		const __m256 evenInput = _mm256_set1_ps(even + before);
		const __m256 oddInput = _mm256_set1_ps(odd + even);
		before = odd;

		const float *const evenRow = Tables.transformEven[line];
		const float *const oddRow = Tables.transformOdd[line];
		evenSum = _mm256_fmadd_ps(evenInput, _mm256_load_ps(evenRow), evenSum);
		oddSum = _mm256_fmadd_ps(oddInput, _mm256_load_ps(oddRow), oddSum);
		evenLast = _mm_fmadd_ss(_mm256_castps256_ps128(evenInput), _mm_load_ss(evenRow + 8), evenLast);
		oddLast = _mm_fmadd_ss(_mm256_castps256_ps128(oddInput), _mm_load_ss(oddRow + 8), oddLast);
	}

	// The differences belong to the output, the sums to the next block. Both are symmetric
	// around the middle: pair 0 is at 8 and 9, pair 8 at 0 and 17.
	alignas(32) float difference[16];
	alignas(32) float total[16];
	_mm256_store_ps(difference, _mm256_sub_ps(evenSum, oddSum));
	_mm256_store_ps(total, _mm256_add_ps(evenSum, oddSum));
	_mm_store_ss(difference + 8, _mm_sub_ss(evenLast, oddLast));
	_mm_store_ss(total + 8, _mm_add_ss(evenLast, oddLast));

	const uint8_t *const window = LocalStore(ctx, windowAddress);
	const uint8_t *const previous = LocalStore(ctx, previousAddress);
	uint8_t *const next = LocalStore(ctx, nextAddress);
	uint8_t *const output = LocalStore(ctx, outputAddress);
	for (int half = 0; half < 2; half++)
	{
		// Lines 9..17 in order, then lines 8..0 backwards.
		for (int pair = 0; pair < HalfLines; pair++)
		{
			const int line = half == 0 ? HalfLines + pair : HalfLines - 1 - pair;
			const float overlap = LoadFloat(previous + 4 * line);
			const float outputValue = difference[pair] * LoadFloat(window + 4 * line) + overlap;
			const float nextValue = total[pair] * LoadFloat(window + 4 * (BandLines + line));
			StoreFloat(output + SlotBytes * line, outputValue);
			StoreFloat(next + 4 * line, nextValue);
		}
	}
	return 1;
}

// mnc: MultiStream's decoder, LS 0x21C00: 32-point cosine transform of one time slot.
// r5 = 32 band samples x. The result c[i] = sum of x[k] cos(pi / 64 (2 k + 1) i) goes into two rings of the
// synthesis filter, one value in each row of 16 floats: r3 gets c[16]..c[0], r4 gets c[16]..c[31].
//
// cos(pi / 64 (2 (31 - k) + 1) i) is the cosine for k with the sign of (-1)^i, so the even outputs need only
// the sums x[k] + x[31 - k] and the odd ones only the differences.
int
mnc_mp3_dct(const spu_context *ctx)
{
	const uint32_t firstAddress = Argument(ctx, 3);
	const uint32_t secondAddress = Argument(ctx, 4);
	const uint32_t bandsAddress = Argument(ctx, 5);
	constexpr uint32_t RowBytes = WindowRow * sizeof(float);

	if (!Enabled() || ctx->merge_entry != 0)
	{
		return 0;
	}
	if (!Inside(bandsAddress, Bands * sizeof(float)) || !Inside(firstAddress, HalfBands * RowBytes + 4) ||
		!Inside(secondAddress, (HalfBands - 1) * RowBytes + 4))
	{
		return 0;
	}

	const uint8_t *const bands = LocalStore(ctx, bandsAddress);
	alignas(32) float sums[HalfBands];
	alignas(32) float differences[HalfBands];
	for (int k = 0; k < HalfBands; k += 8)
	{
		const __m256 front = LoadFloats(bands + 4 * k);
		const __m256 back = LoadFloatsBackwards(bands + 4 * (Bands - 8 - k));
		_mm256_store_ps(sums + k, _mm256_add_ps(front, back));
		_mm256_store_ps(differences + k, _mm256_sub_ps(front, back));
	}

	__m256 evenLow = _mm256_setzero_ps();
	__m256 evenHigh = _mm256_setzero_ps();
	__m256 oddLow = _mm256_setzero_ps();
	__m256 oddHigh = _mm256_setzero_ps();
	for (int k = 0; k < HalfBands; k++)
	{
		const __m256 sum = _mm256_broadcast_ss(sums + k);
		const __m256 difference = _mm256_broadcast_ss(differences + k);
		evenLow = _mm256_fmadd_ps(sum, _mm256_load_ps(Tables.dctEven[k]), evenLow);
		evenHigh = _mm256_fmadd_ps(sum, _mm256_load_ps(Tables.dctEven[k] + 8), evenHigh);
		oddLow = _mm256_fmadd_ps(difference, _mm256_load_ps(Tables.dctOdd[k]), oddLow);
		oddHigh = _mm256_fmadd_ps(difference, _mm256_load_ps(Tables.dctOdd[k] + 8), oddHigh);
	}

	// Already in the game's byte order: from here the values are only moved.
	alignas(32) uint32_t even[HalfBands];
	alignas(32) uint32_t odd[HalfBands];
	StoreSwapped(even, evenLow);
	StoreSwapped(even + 8, evenHigh);
	StoreSwapped(odd, oddLow);
	StoreSwapped(odd + 8, oddHigh);

	uint8_t *const first = LocalStore(ctx, firstAddress);
	uint8_t *const second = LocalStore(ctx, secondAddress);
	for (int i = 0; i < HalfBands / 2; i++)
	{
		memcpy(first + RowBytes * (HalfBands - 2 * i), even + i, 4);
		memcpy(first + RowBytes * (HalfBands - 1 - 2 * i), odd + i, 4);
		memcpy(second + RowBytes * (2 * i), even + HalfBands / 2 + i, 4);
		memcpy(second + RowBytes * (2 * i + 1), odd + HalfBands / 2 + i, 4);
	}
	memcpy(first, even + HalfBands / 2, 4);
	return 1;
}

// mnc: MultiStream's decoder, LS 0x1C140: the window of the synthesis filter, 32 samples of one channel.
// r3 = where the samples go, 16 bits each, one after the other. r4 = channel. Returns 0 in r3.
//
// Each sample is a sum of 16 products of a row of the window with a row of the ring. The first 16 rows
// run forwards with alternating signs. The last 15 use the same ring rows again with the window
// read backwards. The one in the middle needs only its even products.
int
mnc_mp3_window(spu_context *ctx)
{
	const uint32_t samplesAddress = Argument(ctx, 3);
	const uint32_t channel = Argument(ctx, 4);
	constexpr int Samples = 32;
	constexpr int SampleBytes = 2;

	if (!Enabled() || ctx->merge_entry != 0)
	{
		return 0;
	}
	const uint32_t offset = LoadWord(ctx->ls + LsRingOffset);
	const uint32_t rings = LoadWord(ctx->ls + (channel == 0 ? LsRingsLeft : LsRingsRight));
	if (offset >= WindowRow || !Inside(samplesAddress, Samples * SampleBytes) || !Inside(rings, 2 * RingBytes))
	{
		return 0;
	}

	// The two rings take turns, and the window starts where the newest time slot is.
	const bool isOdd = (offset & 1) != 0;
	const uint8_t *const ring = LocalStore(ctx, rings) + (isOdd ? 0 : RingBytes);
	const int start = (int)(isOdd ? offset : offset + 1);
	const uint8_t *const table = ctx->ls + LsWindow;
	uint8_t *const samples = LocalStore(ctx, samplesAddress);

	const __m256 alternate = _mm256_setr_ps(0.0f, -0.0f, 0.0f, -0.0f, 0.0f, -0.0f, 0.0f, -0.0f);
	const uint8_t *const forwards = table + 4 * (WindowRow - start);
	for (int row = 0; row < HalfBands; row++)
	{
		const uint8_t *const values = ring + 4 * WindowRow * row;
		const uint8_t *const window = forwards + 4 * 2 * WindowRow * row;
		__m256 sum = _mm256_mul_ps(LoadFloats(window), LoadFloats(values));
		sum = _mm256_fmadd_ps(LoadFloats(window + 32), LoadFloats(values + 32), sum);
		StoreSample(samples + SampleBytes * row, Sum(_mm256_xor_ps(sum, alternate)));
	}

	{
		const uint8_t *const values = ring + 4 * WindowRow * HalfBands;
		const uint8_t *const window = forwards + 4 * 2 * WindowRow * HalfBands;
		__m256 sum = _mm256_mul_ps(LoadFloats(window), LoadFloats(values));
		sum = _mm256_fmadd_ps(LoadFloats(window + 32), LoadFloats(values + 32), sum);
		const __m256 evenOnly = _mm256_blend_ps(sum, _mm256_setzero_ps(), 0xAA);
		StoreSample(samples + SampleBytes * HalfBands, Sum(evenOnly));
	}

	const uint8_t *const backwards = table + 4 * (Bands * WindowRow - WindowRow + start);
	for (int row = 1; row < HalfBands; row++)
	{
		const uint8_t *const values = ring + 4 * WindowRow * (HalfBands - row);
		const uint8_t *const windowEnd = backwards - 4 * 2 * WindowRow * (row - 1);
		__m256 sum = _mm256_mul_ps(LoadFloatsBackwards(windowEnd - 32), LoadFloats(values));
		sum = _mm256_fmadd_ps(LoadFloatsBackwards(windowEnd - 64), LoadFloats(values + 32), sum);
		StoreSample(samples + SampleBytes * (HalfBands + row), -Sum(sum));
	}

	ctx->gpr[3]._u32[0] = 0;
	ctx->gpr[3]._u32[1] = 0;
	ctx->gpr[3]._u32[2] = 0;
	ctx->gpr[3]._u32[3] = 0;
	return 1;
}

// mnc: MultiStream's decoder, LS 0x1AE30: the butterflies between neighbouring bands (alias reduction).
// r3 = the frequency lines of all bands, 18 floats each. r4 = what is known about this block: at +28 its
// type, 2 = short blocks, at +36 whether the first two bands of such a block are long ones all the same, at +84 how
// many bands have sound.
//
// At the border between two bands the eight lines on each side are mixed in pairs, the nearest ones first:
//   lower' = lower cs[i] - upper ca[i],   upper' = upper cs[i] + lower ca[i].
int
mnc_mp3_smooth(const spu_context *ctx)
{
	constexpr uint32_t TypeOffset = 28;
	constexpr uint32_t MixedOffset = 36;
	constexpr uint32_t BandsOffset = 84;
	constexpr uint32_t ShortBlocks = 2;
	constexpr uint32_t BandBytes = BandLines * 4;
	constexpr uint32_t PairBytes = 8 * 4;

	const uint32_t linesAddress = Argument(ctx, 3);
	const uint32_t blockAddress = Argument(ctx, 4);
	if (!Enabled() || ctx->merge_entry != 0 || ((linesAddress | blockAddress) & 3) != 0 || !Inside(blockAddress, BandsOffset + 4) || !Inside(linesAddress, Bands * BandBytes))
	{
		return 0;
	}
	const uint8_t *const block = LocalStore(ctx, blockAddress);
	int borders = static_cast<int>(LoadWord(block + BandsOffset)) - 1;
	if (LoadWord(block + TypeOffset) == ShortBlocks)
	{
		borders = LoadWord(block + MixedOffset) != 0 ? 1 : 0;
	}
	if (borders >= Bands)
	{
		return 0;
	}
	spu_float_rz_enter();

	const __m256 same = LoadFloats(ctx->ls + LsSmoothSame);
	const __m256 other = LoadFloats(ctx->ls + LsSmoothOther);
	uint8_t *border = LocalStore(ctx, linesAddress);
	for (int number = 0; number < borders; number++)
	{
		border += BandBytes;
		const __m256 lower = LoadFloatsBackwards(border - PairBytes);
		const __m256 upper = LoadFloats(border);
		const __m256 newLower = _mm256_fmsub_ps(lower, same, _mm256_mul_ps(upper, other));
		const __m256 newUpper = _mm256_fmadd_ps(upper, same, _mm256_mul_ps(lower, other));
		StoreFloatsBackwards(border - PairBytes, newLower);
		StoreFloats(border, newUpper);
	}
	return 1;
}

// mnc: MultiStream's decoder, LS 0x1BF50 to 0x1BFD0: the bands above the last one with sound, at the end of the inverse
// transform of all bands. What comes out of such a band is what the last block left over for this one, and it leaves
// nothing over itself. r9 = the first of these bands. r82 = its 18 values left over from the last block, r81 = where the
// same for the next block is kept, r80 = its first output value, the others 32 floats apart. The next band follows
// at once in each.
int
mnc_mp3_empty_bands(const spu_context *ctx)
{
	constexpr uint32_t BandBytes = BandLines * 4;
	constexpr uint32_t SlotBytes = Bands * 4;
	constexpr uint32_t OutputBytes = BandLines * SlotBytes;

	const uint32_t firstBand = Argument(ctx, 9);
	const uint32_t oldAddress = Argument(ctx, 82);
	const uint32_t keptAddress = Argument(ctx, 81);
	const uint32_t outputAddress = Argument(ctx, 80);
	if (!Enabled() || firstBand >= Bands || ((oldAddress | keptAddress | outputAddress) & 3) != 0)
	{
		return 0;
	}
	const uint32_t bands = Bands - firstBand;
	const uint32_t leftBytes = bands * BandBytes;
	if (!Inside(oldAddress, leftBytes) || !Inside(keptAddress, leftBytes) || !Inside(outputAddress, OutputBytes) ||
		!AreApart(oldAddress, leftBytes, keptAddress, leftBytes) || !AreApart(oldAddress, leftBytes, outputAddress, OutputBytes) ||
		!AreApart(keptAddress, leftBytes, outputAddress, OutputBytes))
	{
		return 0;
	}

	const uint8_t *old = LocalStore(ctx, oldAddress);
	uint8_t *output = LocalStore(ctx, outputAddress);
	for (uint32_t band = 0; band < bands; band++)
	{
		for (int slot = 0; slot < BandLines; slot++)
		{
			memcpy(output + slot * SlotBytes, old + slot * 4, 4);
		}
		old += BandBytes;
		output += 4;
	}
	memset(LocalStore(ctx, keptAddress), 0, leftBytes);
	return 1;
}

// mnc: MultiStream's decoder, LS 0x20D14 to 0x20D28: clears its work memory before each run, 22528 bytes in the game.
// r85 = where that is, r3 and r4 = the first byte and the one behind the last, counted from there. r5 = zeros.
int
mnc_mp3_clear_work(const spu_context *ctx)
{
	constexpr uint32_t VectorBytes = 16;

	const uint32_t first = Argument(ctx, 3);
	const uint32_t end = Argument(ctx, 4);
	const uint32_t address = Argument(ctx, 85) + first;
	const uint32_t *const value = ctx->gpr[5]._u32;
	const bool isZero = (value[0] | value[1] | value[2] | value[3]) == 0;
	if (!Enabled() || !isZero || end <= first || ((first | end | address) & (VectorBytes - 1)) != 0 || end - first > SPU_LS_SIZE ||
		!Inside(address, end - first))
	{
		return 0;
	}
	memset(LocalStore(ctx, address), 0, end - first);
	return 1;
}

// mnc: MultiStream's decoder, LS 0x1D0BC to 0x1D0D8: zeros for the frequency lines behind the last one that was read.
// r17 = the first of them, r15 = the address behind the block. r4 = zero.
int
mnc_mp3_clear_lines(const spu_context *ctx)
{
	const uint32_t first = Argument(ctx, 17);
	const uint32_t end = Argument(ctx, 15);
	if (!Enabled() || Argument(ctx, 4) != 0 || end <= first || ((first | end) & 3) != 0 || end - first > SPU_LS_SIZE ||
		!Inside(first, end - first))
	{
		return 0;
	}
	memset(LocalStore(ctx, first), 0, end - first);
	return 1;
}
