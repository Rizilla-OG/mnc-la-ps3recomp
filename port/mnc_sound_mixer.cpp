// mnc: native versions of the inner loops of the game's sound mixer.
//
// What the game does. Midnight Club's sound runs in Sony's MultiStream mixer, an SPU program. For each voice it
// reads samples at the voice's pitch, lets the effects work on them (mnc_sound_effects.cpp) and adds the result to
// the busses at the voice's volumes. The mixer's thread is the busiest one of the game on a small machine.
//
// What this file replaces. The loops over the samples:
//   mnc_mixer_resample_entry  reads 16 bit samples at a pitch, with a curve through four of them
//   mnc_mixer_add_entry       adds a block at one volume to another
//   mnc_mixer_fade_entry      the same with a volume that changes evenly over the block
//
// How it is hooked. Each hook stands at the start of a loop, which is a function of its own in the translation
// (spu_lifter.py --native-entry). It does all rounds but the last, moves the loop's registers on to match, and returns
// 0: the translated loop then does the last round and ends as it always does. MNC_SOUND_MIXER=0 leaves all of
// it to the translated code.
//
// The results are the SPU's bit for bit: the same operations in the same order, rounded the SPU's way.

#include "mnc_sound_native.h"
#include "mnc_spu_values.h"

#include <cstdint>

// The hooks the translated mixer calls.
extern "C" int mnc_mixer_resample_entry(spu_context *ctx);
extern "C" int mnc_mixer_add_entry(spu_context *ctx);
extern "C" int mnc_mixer_fade_entry(spu_context *ctx);

using namespace SpuValues;

namespace
{

// Whether to do the work here (MNC_SOUND_MIXER, on unless set to 0).
bool
Enabled()
{
	static const bool setting = SoundNative::ReadSetting("MNC_SOUND_MIXER");
	return SoundNative::IsOn(setting);
}

// Whether a whole vector starts at this address.
bool
IsAligned(const uint32_t address)
{
	return (address & (VectorBytes - 1)) == 0;
}

// ---- adding a block to another ----------------------------------------------------------------------------------

constexpr uint32_t VectorsPerRound = 8;
constexpr uint32_t RoundBytes = VectorsPerRound * VectorBytes;

// How many rounds such a loop has before its last. Its counter goes up by a round's vectors at the start of each, and it
// goes on while the counter is below the end.
uint32_t
RoundsBeforeLast(const uint32_t counter, const uint32_t end)
{
	const int32_t left = static_cast<int32_t>(end - counter);
	return left > static_cast<int32_t>(VectorsPerRound) ? (static_cast<uint32_t>(left) - 1) / VectorsPerRound : 0;
}

// The two blocks of such a loop. The SPU loads a whole round before it stores, so that they may be the same block or
// lie apart, but not half over each other.
struct Blocks
{
	const uint8_t *in;
	uint8_t *out;

	static bool
	Fit(const uint32_t in, const uint32_t out, const uint32_t bytes)
	{
		const uint32_t inStart = in & LocalStoreMask, outStart = out & LocalStoreMask;
		const uint32_t apart = inStart > outStart ? inStart - outStart : outStart - inStart;
		return IsAligned(in) && IsAligned(out) && Inside(in, bytes) && Inside(out, bytes) && (apart == 0 || apart >= bytes);
	}
};

// Turns the bytes of each of eight 32-bit numbers around, between the game's order and ours.
__m256i
SwapBytes(const __m256i values)
{
	return _mm256_shuffle_epi8(values, _mm256_broadcastsi128_si256(_mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12)));
}

// Two vectors in a row, the first float in the lowest lane.
__m256
LoadTwoVectors(const uint8_t *from)
{
	return _mm256_castsi256_ps(SwapBytes(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(from))));
}

void
StoreTwoVectors(uint8_t *to, const __m256 values)
{
	_mm256_storeu_si256(reinterpret_cast<__m256i *>(to), SwapBytes(_mm256_castps_si256(values)));
}

// ---- reading at a pitch -----------------------------------------------------------------------------------------

constexpr uint32_t SamplesPerRound = 16;
constexpr uint32_t SampleBytes = 2;
constexpr uint32_t Taps = 4; // samples one result is made of
constexpr uint32_t GroupsPerRound = SamplesPerRound / 4; // four results at a time

// Four samples in a row at each of four places, sorted: first[i], second[i], ... are those of place i, as floats from
// -1 to 1.
struct FourPlaces
{
	__m128 first, second, third, fourth;

	FourPlaces(const uint8_t *samples, const __m128i places)
	{
		alignas(VectorBytes) int32_t place[Taps];
		_mm_store_si128(reinterpret_cast<__m128i *>(place), places);
		const auto load = [samples, &place](const int number)
		{ return _mm_loadl_epi64(reinterpret_cast<const __m128i *>(samples + static_cast<intptr_t>(place[number]) * SampleBytes)); };
		const __m128i pair01 = _mm_unpacklo_epi16(load(0), load(1));
		const __m128i pair23 = _mm_unpacklo_epi16(load(2), load(3));
		const __m128i early = _mm_unpacklo_epi32(pair01, pair23); // the first and the second of each place
		const __m128i late = _mm_unpackhi_epi32(pair01, pair23);
		first = ToFloat(early);
		second = ToFloat(_mm_srli_si128(early, 8));
		third = ToFloat(late);
		fourth = ToFloat(_mm_srli_si128(late, 8));
	}

	// The lower four big endian 16 bit samples.
	static __m128
	ToFloat(const __m128i samples)
	{
		// Each goes to the upper half of a 32 bit number, its bytes turned around.
		const __m128i wide = _mm_shuffle_epi8(samples, _mm_setr_epi8(-1, -1, 1, 0, -1, -1, 3, 2, -1, -1, 5, 4, -1, -1, 7, 6));
		return _mm_mul_ps(_mm_cvtepi32_ps(wide), _mm_set1_ps(0x1p-31f));
	}
};

// Whether all four lie from 0 up to below a limit. Something that is no number does not.
bool
AreWithin(const __m128 values, const float limit)
{
	const __m128 isRight = _mm_and_ps(_mm_cmpge_ps(values, _mm_setzero_ps()), _mm_cmplt_ps(values, _mm_set1_ps(limit)));
	return _mm_movemask_ps(isRight) == 0xF;
}

// Four results at four positions, counted in samples: a Catmull-Rom curve from the second to the third of the samples
// around each.
__m128
ReadAt(const uint8_t *samples, const __m128 positions)
{
	const __m128i places = _mm_cvttps_epi32(positions);
	const __m128 past = _mm_sub_ps(positions, _mm_cvtepi32_ps(places)); // how far past the second sample
	const FourPlaces at(samples, places);
	const __m128 half = _mm_set1_ps(0.5f);
	const __m128 slope = _mm_mul_ps(_mm_sub_ps(at.third, at.first), half);
	const __m128 fall = _mm_sub_ps(at.second, at.third);
	const __m128 bend = _mm_add_ps(slope, fall);
	const __m128 cubic = _mm_fmadd_ps(_mm_sub_ps(at.fourth, at.second), half, _mm_add_ps(fall, bend));
	const __m128 minusSquare = _mm_add_ps(bend, cubic);
	const __m128 inner = _mm_fmsub_ps(past, cubic, minusSquare);
	return _mm_fmadd_ps(past, _mm_fmadd_ps(past, inner, slope), at.second);
}

} // namespace

// mnc: MultiStream's mixer, LS 0xCDCC: 16 results a round. r81 = the samples' address, r66 = where the results go.
// r70, r69, r68, r67 = the positions of a round's results, four each, r60 = how far four results go. r71 counts the
// rounds done up to r72. The translated loop comes here at the start of every round; nothing is left to do then.
int
mnc_mixer_resample_entry(spu_context *ctx)
{
	const int32_t roundsLeft = static_cast<int32_t>(Word(ctx, 72) - Word(ctx, 71));
	if (roundsLeft < 2 || !Enabled())
	{
		return 0;
	}
	const uint32_t rounds = static_cast<uint32_t>(roundsLeft) - 1;
	const uint32_t samplesAddress = Word(ctx, 81);
	const uint32_t outAddress = Word(ctx, 66);
	const uint32_t outBytes = rounds * SamplesPerRound * FloatBytes;
	const __m128 fourSteps = Vector(ctx, 60);
	__m128 positions[GroupsPerRound] = {Vector(ctx, 70), Vector(ctx, 69), Vector(ctx, 68), Vector(ctx, 67)};
	// Every round goes on from the last four positions of the one before. Room for the farthest ones and the vectors the
	// SPU reads there, with a round to spare for the sums' rounding.
	const __m128 farthest = _mm_fmadd_ps(fourSteps, _mm_set1_ps(static_cast<float>((rounds + 1) * GroupsPerRound)), positions[3]);
	const uint32_t mostSamples = (SPU_LS_SIZE - (samplesAddress & LocalStoreMask)) / SampleBytes;
	const float limit = static_cast<float>(mostSamples) - 2 * VectorBytes;
	const bool isInside = AreWithin(positions[0], limit) && AreWithin(positions[1], limit) && AreWithin(positions[2], limit) &&
						  AreWithin(positions[3], limit) && AreWithin(fourSteps, limit) && AreWithin(farthest, limit);
	if (rounds > SPU_LS_SIZE / (SamplesPerRound * FloatBytes) || !isInside || !IsAligned(samplesAddress) ||
		!IsAligned(outAddress) || !Inside(outAddress, outBytes))
	{
		return 0;
	}
	spu_float_rz_enter();

	const uint8_t *const samples = LocalStore(ctx, samplesAddress);
	uint8_t *out = LocalStore(ctx, outAddress);
	for (uint32_t round = 0; round < rounds; round++)
	{
		__m128 results[GroupsPerRound];
		for (uint32_t four = 0; four < GroupsPerRound; four++)
		{
			results[four] = ReadAt(samples, positions[four]);
		}
		for (const __m128 result : results)
		{
			StoreVector(out, result);
			out += VectorBytes;
		}
		positions[0] = _mm_add_ps(positions[3], fourSteps);
		positions[1] = _mm_add_ps(positions[0], fourSteps);
		positions[2] = _mm_add_ps(positions[1], fourSteps);
		positions[3] = _mm_add_ps(positions[2], fourSteps);
	}
	SetVector(ctx, 70, positions[0]);
	SetVector(ctx, 69, positions[1]);
	SetVector(ctx, 68, positions[2]);
	SetVector(ctx, 67, positions[3]);
	SetAllWords(ctx, 66, outAddress + outBytes);
	SetAllWords(ctx, 71, Word(ctx, 71) + rounds);
	return 0;
}

// mnc: MultiStream's mixer, LS 0xE890 and 0xECF8, two loops with the same registers: adds the block at r19, times r20, to
// the block at r18. r21 counts vectors up to r22.
int
mnc_mixer_add_entry(spu_context *ctx)
{
	const uint32_t rounds = RoundsBeforeLast(Word(ctx, 21), Word(ctx, 22));
	const uint32_t inAddress = Word(ctx, 19), outAddress = Word(ctx, 18), bytes = rounds * RoundBytes;
	if (rounds == 0 || rounds > SPU_LS_SIZE / RoundBytes || !Enabled() || !Blocks::Fit(inAddress, outAddress, bytes))
	{
		return 0;
	}
	spu_float_rz_enter();

	const Blocks blocks = {LocalStore(ctx, inAddress), LocalStore(ctx, outAddress)};
	const __m256 volume = _mm256_set_m128(Vector(ctx, 20), Vector(ctx, 20));
	for (uint32_t at = 0; at < bytes; at += 2 * VectorBytes)
	{
		StoreTwoVectors(blocks.out + at, _mm256_fmadd_ps(volume, LoadTwoVectors(blocks.in + at), LoadTwoVectors(blocks.out + at)));
	}
	SetAllWords(ctx, 18, outAddress + bytes);
	SetAllWords(ctx, 19, inAddress + bytes);
	SetAllWords(ctx, 21, Word(ctx, 21) + rounds * VectorsPerRound);
	return 0;
}

// mnc: MultiStream's mixer, LS 0xE4A8: the same with volumes that change. r19 = in, r18 = the block added to. The
// volumes of a round's eight vectors are in r28, r27, r26, r25, r24, r23, r21 and r22; r20 is what each gains by the
// next round. r29 counts vectors up to r30.
int
mnc_mixer_fade_entry(spu_context *ctx)
{
	static constexpr int volumeRegisters[VectorsPerRound] = {28, 27, 26, 25, 24, 23, 21, 22};
	const uint32_t rounds = RoundsBeforeLast(Word(ctx, 29), Word(ctx, 30));
	const uint32_t inAddress = Word(ctx, 19), outAddress = Word(ctx, 18), bytes = rounds * RoundBytes;
	if (rounds == 0 || rounds > SPU_LS_SIZE / RoundBytes || !Enabled() || !Blocks::Fit(inAddress, outAddress, bytes))
	{
		return 0;
	}
	spu_float_rz_enter();

	const Blocks blocks = {LocalStore(ctx, inAddress), LocalStore(ctx, outAddress)};
	const __m256 gain = _mm256_set_m128(Vector(ctx, 20), Vector(ctx, 20));
	__m256 volumes[VectorsPerRound / 2];
	for (uint32_t pair = 0; pair < VectorsPerRound / 2; pair++)
	{
		volumes[pair] = _mm256_set_m128(Vector(ctx, volumeRegisters[2 * pair + 1]), Vector(ctx, volumeRegisters[2 * pair]));
	}
	for (uint32_t at = 0; at < bytes;)
	{
		for (__m256 &volume : volumes)
		{
			StoreTwoVectors(blocks.out + at, _mm256_fmadd_ps(volume, LoadTwoVectors(blocks.in + at), LoadTwoVectors(blocks.out + at)));
			volume = _mm256_add_ps(volume, gain);
			at += 2 * VectorBytes;
		}
	}
	for (uint32_t pair = 0; pair < VectorsPerRound / 2; pair++)
	{
		SetVector(ctx, volumeRegisters[2 * pair], _mm256_castps256_ps128(volumes[pair]));
		SetVector(ctx, volumeRegisters[2 * pair + 1], _mm256_extractf128_ps(volumes[pair], 1));
	}
	SetAllWords(ctx, 18, outAddress + bytes);
	SetAllWords(ctx, 19, inAddress + bytes);
	SetAllWords(ctx, 29, Word(ctx, 29) + rounds * VectorsPerRound);
	return 0;
}
