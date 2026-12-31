// mnc: native versions of the inner loops of the game's sound effects.
//
// What the game does. Midnight Club's sound runs in Sony's MultiStream mixer, an SPU program. For each voice
// and bus it loads effects into its memory (plugins) and lets them work on blocks of 512 samples. Four of them
// are in use, all the time, about ninety blocks a second for each user. As translated SPU code three of them took
// more than a third of the mixer's thread, which is close to a whole core on a small machine: the SPU has no
// instructions for single numbers, so each sample read, state kept and position moved on costs a dozen
// instructions there, and each of those a few here.
//
// What this file replaces. Only the loops over the samples:
//   mnc_sound_filter_ramp    two filters one after the other, with a volume that glides to its target
//   mnc_sound_filter_steep   one filter used twice on each sample (24 dB an octave)
//   mnc_sound_filter_soft    the same filter used once (12 dB an octave)
//   mnc_sound_reverb_combs   the reverb's four comb filters with their low pass in the feedback
//   mnc_sound_reverb_spread  the reverb's four all pass filters in a row, and the mix with the dry sound
//   mnc_sound_volume         only the volume that glides to its target, where both filters are off
//   mnc_sound_copy           nothing at all: the block goes through as it is
//   mnc_sound_shaper         distortion: each sample's new value comes from a table
// What the effects do before and after (new settings, transfers of the reverb's delay lines) stays translated code.
//
// How it is hooked. The lifter puts a call at the start of each loop (tools/spu_lifter.py --native-loop). A
// nonzero result means that rounds of the loop are done. MNC_SOUND_EFFECTS=0 leaves all of it to the
// translated code.
//
// The results are the SPU's bit for bit, but for the sign of a zero: the same operations in the same order, in the
// SPU's way of rounding (spu_float_rz_enter: toward zero, and no numbers too small to be exact).
//
// All arrays are in the SPU's local store, big endian like everything the game stores.

#include "mnc_sound_native.h"
#include "mnc_spu_values.h"

#include <cstdint>
#include <cstring>

// The hooks the translated effects call.
extern "C" int mnc_sound_filter_ramp(const spu_context *ctx);
extern "C" int mnc_sound_filter_steep(spu_context *ctx);
extern "C" int mnc_sound_filter_soft(spu_context *ctx);
extern "C" int mnc_sound_reverb_combs(spu_context *ctx);
extern "C" int mnc_sound_reverb_spread(spu_context *ctx);
extern "C" int mnc_sound_volume(const spu_context *ctx);
extern "C" int mnc_sound_copy(const spu_context *ctx);
extern "C" int mnc_sound_shaper(const spu_context *ctx);

using namespace SpuValues;

namespace
{

// The block all effects work on.
constexpr uint32_t BlockSamples = 512;
constexpr uint32_t BlockBytes = BlockSamples * FloatBytes;

// Whether to do the work here (MNC_SOUND_EFFECTS, on unless set to 0).
bool
Enabled()
{
	static const bool setting = SoundNative::ReadSetting("MNC_SOUND_EFFECTS");
	return SoundNative::IsOn(setting);
}

// ---- the filters ----------------------------------------------------------------------------------------------

// A filter of the second order. With x in and y out:
//   y[n] = in0 x[n] + in1 x[n-1] + in2 x[n-2] - out1 y[n-1] - out2 y[n-2]
struct Filter
{
	float in0, in1, in2;
	float out1, out2;
};

// What such a filter remembers: the parts of the next two outputs that are known already.
struct Memory
{
	float next, afterNext;
};

// The filter's output for one sample.
float
Run(const Filter &filter, Memory &memory, const float in)
{
	const float out = __builtin_fmaf(filter.in0, in, memory.next);
	memory.next = __builtin_fmaf(filter.in1, in, -(filter.out1 * out)) + memory.afterNext;
	memory.afterNext = __builtin_fmaf(filter.in2, in, -(filter.out2 * out));
	return out;
}

// A filter used twice, as mnc_sound_filter_ramp has it in the local store: nine floats, in this order.
struct TwiceFilter
{
	Filter filter;
	Memory first, second;

	// Reads all nine.
	void
	Load(const uint8_t *from)
	{
		filter = {LoadFloat(from), LoadFloat(from + 4), LoadFloat(from + 8), LoadFloat(from + 12), LoadFloat(from + 16)};
		first = {LoadFloat(from + 20), LoadFloat(from + 24)};
		second = {LoadFloat(from + 28), LoadFloat(from + 32)};
	}

	// Writes back what the filter remembers.
	void
	Keep(uint8_t *to) const
	{
		StoreFloat(to + 20, first.next);
		StoreFloat(to + 24, first.afterNext);
		StoreFloat(to + 28, second.next);
		StoreFloat(to + 32, second.afterNext);
	}
};
constexpr uint32_t TwiceFilterBytes = 36;

// The volume moves toward its target by this much with each sample: from silence to full in 480 samples, 10 ms.
// The game has 1 / 480 cut off, not rounded, to a float.
constexpr float VolumeStep = 0x1.11111p-9f;

// The next sample's volume.
float
Glide(const float volume, const float target)
{
	if (target > volume)
	{
		const float louder = volume + VolumeStep;
		return louder > target ? target : louder;
	}
	if (volume > target)
	{
		const float quieter = volume - VolumeStep;
		return target > quieter ? target : quieter;
	}
	return volume;
}

// A block through the filters that are on, with a volume that glides toward its target.
template <bool UseFirst, bool UseSecond>
void
FilterBlock(TwiceFilter &firstFilter, TwiceFilter &secondFilter, float &volume, const float target, const uint8_t *in, uint8_t *out)
{
	// Copies, so that the compiler can keep them in registers.
	TwiceFilter one = firstFilter, two = secondFilter;
	float now = volume;
	for (uint32_t at = 0; at < BlockBytes; at += FloatBytes)
	{
		now = Glide(now, target);
		float sample = LoadFloat(in + at) * now;
		if (UseFirst)
		{
			sample = Run(one.filter, one.second, Run(one.filter, one.first, sample));
		}
		if (UseSecond)
		{
			sample = Run(two.filter, two.second, Run(two.filter, two.first, sample));
		}
		StoreFloat(out + at, sample);
	}
	firstFilter = one;
	secondFilter = two;
	volume = now;
}

// Whether two arrays of a block are the same one or have nothing in common. In that case it makes no difference how
// many samples are read before the first is written. Both lie inside the local store in one piece.
bool
SameOrApart(const uint32_t first, const uint32_t second)
{
	const uint32_t one = first & LocalStoreMask;
	const uint32_t other = second & LocalStoreMask;
	const uint32_t distance = one > other ? one - other : other - one;
	return distance == 0 || distance >= BlockBytes;
}

// Whether a few bytes lie outside of a block.
bool
IsApart(const uint32_t block, const uint32_t address, const uint32_t bytes)
{
	const uint32_t start = block & LocalStoreMask;
	const uint32_t other = address & LocalStoreMask;
	return other + bytes <= start || start + BlockBytes <= other;
}

constexpr uint32_t WideBytes = 32; // eight floats

// Turns the bytes of eight 32-bit numbers around, between the game's order and ours.
__m256i
SwapWideBytes(const __m256i values)
{
	return _mm256_shuffle_epi8(values, _mm256_broadcastsi128_si256(_mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12)));
}

// Eight floats of the local store, the first one in the lowest lane.
__m256
LoadWide(const uint8_t *from)
{
	return _mm256_castsi256_ps(SwapWideBytes(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(from))));
}

// A zero is written as +0, the only one the SPU makes: rounding toward zero, -0 and +0 add up to that.
void
StoreWide(uint8_t *to, const __m256 values)
{
	const __m256i bits = _mm256_castps_si256(_mm256_add_ps(values, _mm256_setzero_ps()));
	_mm256_storeu_si256(reinterpret_cast<__m256i *>(to), SwapWideBytes(bits));
}

// The one filter of mnc_sound_filter_steep and _soft: its factors and state are in registers.
Filter
FilterOfRegisters(const spu_context *ctx)
{
	return {Float(ctx, 20), Float(ctx, 17), Float(ctx, 16), Float(ctx, 13), Float(ctx, 19)};
}

// ---- the reverb -----------------------------------------------------------------------------------------------

constexpr uint32_t Lines = 4; // delay lines worked on at a time
constexpr uint32_t CombSamples = 1616; // room for each comb filter's line
constexpr uint32_t SpreadSamples = 556; // the same for the all pass filters

// Four delay lines, one behind the other in the local store, and where each is now.
struct DelayLines
{
	uint8_t *line[Lines]; // the first sample of each
	uint8_t *position[Lines]; // the word that says where it is, in samples
	uint32_t at[Lines]; // that number
	uint32_t length[Lines]; // samples until it starts again. Not always a multiple of four: one comb has 1491

	// lines, positions and lengths are local store addresses, room is what lies between two lines in samples.
	// False when something is not as the effect leaves it.
	bool
	Load(const spu_context *ctx, const uint32_t lines, const uint32_t room, const uint32_t positions, const uint32_t lengths)
	{
		if (!Inside(lines, Lines * room * FloatBytes) || (lines & (VectorBytes - 1)) != 0 ||
			!Inside(positions, Lines * FloatBytes) || !Inside(lengths, Lines * FloatBytes))
		{
			return false;
		}
		for (uint32_t number = 0; number < Lines; number++)
		{
			line[number] = LocalStore(ctx, lines + number * room * FloatBytes);
			position[number] = LocalStore(ctx, positions + number * FloatBytes);
			at[number] = LoadWord(position[number]);
			length[number] = LoadWord(LocalStore(ctx, lengths + number * FloatBytes));
			if (length[number] < 4 || length[number] > room || at[number] >= length[number])
			{
				return false;
			}
		}
		return true;
	}

	// The four samples that line `number` is at. The SPU reads and writes whole vectors at addresses that are a
	// multiple of 16, whatever the address asked for, so a place in between is that of the vector it lies in.
	uint8_t *
	Samples(const uint32_t number) const
	{
		return line[number] + (at[number] & ~3u) * FloatBytes;
	}

	// Goes on by four samples, and from a line's end to its start.
	void
	MoveOn(const uint32_t number)
	{
		const uint32_t next = at[number] + 4;
		at[number] = next >= length[number] ? next - length[number] : next;
	}

	// Writes the places back.
	void
	Keep() const
	{
		for (uint32_t number = 0; number < Lines; number++)
		{
			StoreWord(position[number], at[number]);
		}
	}
};

// Both reverb loops go through the block four samples at a time and count bytes in a register. The last round is
// left to the translated loop, which then ends as it always does.
constexpr uint32_t ReverbBytes = BlockBytes - VectorBytes;

} // namespace

// mnc: MultiStream's effect 42FC7C02, LS 0x372B8 to 0x370E0: one channel's block. r84 = 512 samples in, r82 = the
// same out, r83 = the volume to reach. r81 = the channel's state: the two filters, 36 bytes each, and the volume
// now. The lowest byte of r4 (r3) is set when the first (second) filter is off.
int
mnc_sound_filter_ramp(const spu_context *ctx)
{
	const uint32_t stateAddress = Word(ctx, 81);
	const uint32_t inAddress = Word(ctx, 84);
	const uint32_t outAddress = Word(ctx, 82);
	if (!Enabled() || !Inside(stateAddress, 2 * TwiceFilterBytes + FloatBytes) || !Inside(inAddress, BlockBytes) ||
		!Inside(outAddress, BlockBytes))
	{
		return 0;
	}
	spu_float_rz_enter();

	uint8_t *const state = LocalStore(ctx, stateAddress);
	uint8_t *const volumeAt = state + 2 * TwiceFilterBytes;
	TwiceFilter first, second;
	first.Load(state);
	second.Load(state + TwiceFilterBytes);
	float volume = LoadFloat(volumeAt);

	const uint8_t *const in = LocalStore(ctx, inAddress);
	uint8_t *const out = LocalStore(ctx, outAddress);
	const float target = Float(ctx, 83);
	const bool useFirst = (Word(ctx, 4) & 0xFF) == 0;
	const bool useSecond = (Word(ctx, 3) & 0xFF) == 0;
	if (useFirst && useSecond)
	{
		FilterBlock<true, true>(first, second, volume, target, in, out);
	}
	else if (useFirst)
	{
		FilterBlock<true, false>(first, second, volume, target, in, out);
	}
	else if (useSecond)
	{
		FilterBlock<false, true>(first, second, volume, target, in, out);
	}
	else
	{
		FilterBlock<false, false>(first, second, volume, target, in, out);
	}

	if (useFirst)
	{
		first.Keep(state);
	}
	if (useSecond)
	{
		second.Keep(state + TwiceFilterBytes);
	}
	StoreFloat(volumeAt, volume);
	return 1;
}

// mnc: MultiStream's effect 4298F802, LS 0x37870 to 0x378E0: one channel's block through a filter used twice.
// r81 = 512 samples in, r80 = the same out, r82 = settings with the volume at +132. r20, r17, r16, r13, r19 = the
// filter's factors. r14, r15 and r18, r21 = what the first and the second use remember, updated here. r11 counts the
// bytes done: not 0 = the translated loop is under way.
int
mnc_sound_filter_steep(spu_context *ctx)
{
	constexpr uint32_t VolumeOffset = 132;
	const uint32_t inAddress = Word(ctx, 81);
	const uint32_t outAddress = Word(ctx, 80);
	const uint32_t volumeAddress = Word(ctx, 82) + VolumeOffset;
	if (!Enabled() || Word(ctx, 11) != 0 || !Inside(inAddress, BlockBytes) || !Inside(outAddress, BlockBytes) ||
		!Inside(volumeAddress, FloatBytes))
	{
		return 0;
	}
	spu_float_rz_enter();

	const Filter filter = FilterOfRegisters(ctx);
	Memory first = {Float(ctx, 14), Float(ctx, 15)};
	Memory second = {Float(ctx, 18), Float(ctx, 21)};
	const float volume = LoadFloat(LocalStore(ctx, volumeAddress));
	const uint8_t *const in = LocalStore(ctx, inAddress);
	uint8_t *const out = LocalStore(ctx, outAddress);
	for (uint32_t at = 0; at < BlockBytes; at += FloatBytes)
	{
		StoreFloat(out + at, Run(filter, second, Run(filter, first, LoadFloat(in + at))) * volume);
	}
	SetFloat(ctx, 14, first.next);
	SetFloat(ctx, 15, first.afterNext);
	SetFloat(ctx, 18, second.next);
	SetFloat(ctx, 21, second.afterNext);
	return 1;
}

// mnc: MultiStream's effect 4298F802, LS 0x37980 to 0x378E0: the same with the filter used once. r9 counts the bytes
// done, and only r14 and r15 are updated.
int
mnc_sound_filter_soft(spu_context *ctx)
{
	constexpr uint32_t VolumeOffset = 132;
	const uint32_t inAddress = Word(ctx, 81);
	const uint32_t outAddress = Word(ctx, 80);
	const uint32_t volumeAddress = Word(ctx, 82) + VolumeOffset;
	if (!Enabled() || Word(ctx, 9) != 0 || !Inside(inAddress, BlockBytes) || !Inside(outAddress, BlockBytes) ||
		!Inside(volumeAddress, FloatBytes))
	{
		return 0;
	}
	spu_float_rz_enter();

	const Filter filter = FilterOfRegisters(ctx);
	Memory memory = {Float(ctx, 14), Float(ctx, 15)};
	const float volume = LoadFloat(LocalStore(ctx, volumeAddress));
	const uint8_t *const in = LocalStore(ctx, inAddress);
	uint8_t *const out = LocalStore(ctx, outAddress);
	for (uint32_t at = 0; at < BlockBytes; at += FloatBytes)
	{
		StoreFloat(out + at, Run(filter, memory, LoadFloat(in + at)) * volume);
	}
	SetFloat(ctx, 14, memory.next);
	SetFloat(ctx, 15, memory.afterNext);
	return 1;
}

// mnc: MultiStream's effect 43A8FE02 (a reverb), LS 0x365B8: four comb filters side by side, added up. r88 = 512
// samples in, r81 = the sum so far, updated. r80 = the reverb's memory: at +16 the lines, 1616 samples of room for
// each, and at +25872 where each is. r38 + r89 = their four lengths. r1 + 32 = four vectors, the last value of each
// line's low pass in all lanes. r30 counts the bytes done.
//
// What comes out of a line goes back into it through a low pass y[n] = a x[n] + b y[n-1], here worked out for four
// samples at once: r86 = that filter's answer to a single 1, r87 = what is left of the last value in each of the
// four, r85 = how much goes back. r32 = the factor of what is new.
int
mnc_sound_reverb_combs(spu_context *ctx)
{
	constexpr uint32_t LinesOffset = 16;
	constexpr uint32_t PositionsOffset = 25856 + 16;
	constexpr uint32_t LastValuesOffset = 32;
	const uint32_t memory = Word(ctx, 80);
	const uint32_t inAddress = Word(ctx, 88);
	const uint32_t sumAddress = Word(ctx, 81);
	const uint32_t lastAddress = Word(ctx, 1) + LastValuesOffset;
	const bool isAligned = ((inAddress | sumAddress | lastAddress) & (VectorBytes - 1)) == 0;
	DelayLines lines;
	if (!Enabled() || Word(ctx, 30) != 0 || !isAligned || !Inside(inAddress, BlockBytes) || !Inside(sumAddress, BlockBytes) ||
		!Inside(lastAddress, Lines * VectorBytes) ||
		!lines.Load(ctx, memory + LinesOffset, CombSamples, memory + PositionsOffset, Word(ctx, 38) + Word(ctx, 89)))
	{
		return 0;
	}
	spu_float_rz_enter();

	// The low pass's answer to each of the four samples: that to a single 1, later by as many samples.
	const __m128i answer = _mm_castps_si128(Vector(ctx, 86));
	const __m128i turned = _mm_shuffle_epi32(answer, _MM_SHUFFLE(0, 1, 2, 3)); // the SPU code has it backwards
	const __m128 answer0 = _mm_castsi128_ps(turned);
	const __m128 answer1 = _mm_castsi128_ps(_mm_slli_si128(turned, 4));
	const __m128 answer2 = _mm_castsi128_ps(_mm_slli_si128(turned, 8));
	const __m128 answer3 = _mm_castsi128_ps(_mm_slli_si128(turned, 12));
	const __m128 left = Vector(ctx, 87);
	const __m128 back = Vector(ctx, 85);
	const __m128 fresh = Vector(ctx, 32);

	__m128 last[Lines];
	uint8_t *const lastAt = LocalStore(ctx, lastAddress);
	for (uint32_t number = 0; number < Lines; number++)
	{
		last[number] = LoadVector(lastAt + number * VectorBytes);
	}

	const uint8_t *const in = LocalStore(ctx, inAddress);
	uint8_t *const sums = LocalStore(ctx, sumAddress);
	for (uint32_t at = 0; at < ReverbBytes; at += VectorBytes)
	{
		const __m128 samples = LoadVector(in + at);
		__m128 sum = LoadVector(sums + at);
		for (uint32_t number = 0; number < Lines; number++)
		{
			uint8_t *const place = lines.Samples(number);
			const __m128 delayed = LoadVector(place);
			sum = _mm_add_ps(sum, delayed);
			const __m128 early = _mm_add_ps(_mm_mul_ps(answer0, _mm_shuffle_ps(delayed, delayed, 0x00)),
				_mm_mul_ps(answer1, _mm_shuffle_ps(delayed, delayed, 0x55)));
			const __m128 late = _mm_add_ps(_mm_mul_ps(answer2, _mm_shuffle_ps(delayed, delayed, 0xAA)),
				_mm_mul_ps(answer3, _mm_shuffle_ps(delayed, delayed, 0xFF)));
			const __m128 low = _mm_add_ps(early, late);
			const __m128 returned = _mm_fmadd_ps(low, back, _mm_mul_ps(left, last[number]));
			StoreVector(place, _mm_fmadd_ps(samples, fresh, returned));
			last[number] = _mm_shuffle_ps(low, low, 0xFF);
			lines.MoveOn(number);
		}
		StoreVector(sums + at, sum);
	}

	for (uint32_t number = 0; number < Lines; number++)
	{
		StoreVector(lastAt + number * VectorBytes, last[number]);
	}
	lines.Keep();
	SetAllWords(ctx, 30, ReverbBytes);
	return 1;
}

// mnc: MultiStream's effect 43A8FE02, LS 0x368D0: the combs' sum through four all pass filters, one after the
// other, and mixed with the dry sound. r88 = 512 dry samples, r81 = the sum, replaced by the result. r80 = the
// reverb's memory: at +0 the lines, 556 samples of room for each, and at +8896 where each is. r16 = their four
// lengths. r20 = a half, r91 and r92 = the volume of the reverb and of the dry sound. r15 counts the bytes done.
int
mnc_sound_reverb_spread(spu_context *ctx)
{
	constexpr uint32_t PositionsOffset = 8832 + 64;
	const uint32_t memory = Word(ctx, 80);
	const uint32_t dryAddress = Word(ctx, 88);
	const uint32_t soundAddress = Word(ctx, 81);
	const bool isAligned = ((dryAddress | soundAddress) & (VectorBytes - 1)) == 0;
	DelayLines lines;
	if (!Enabled() || Word(ctx, 15) != 0 || !isAligned || !Inside(dryAddress, BlockBytes) || !Inside(soundAddress, BlockBytes) ||
		!lines.Load(ctx, memory, SpreadSamples, memory + PositionsOffset, Word(ctx, 16)))
	{
		return 0;
	}
	spu_float_rz_enter();

	const __m128 half = Vector(ctx, 20);
	const __m128 reverbVolume = Vector(ctx, 91);
	const __m128 dryVolume = Vector(ctx, 92);
	const uint8_t *const dry = LocalStore(ctx, dryAddress);
	uint8_t *const sound = LocalStore(ctx, soundAddress);
	for (uint32_t at = 0; at < ReverbBytes; at += VectorBytes)
	{
		const __m128 drySamples = LoadVector(dry + at);
		__m128 samples = LoadVector(sound + at);
		for (uint32_t number = 0; number < Lines; number++)
		{
			uint8_t *const place = lines.Samples(number);
			const __m128 delayed = LoadVector(place);
			StoreVector(place, _mm_fmadd_ps(delayed, half, samples));
			samples = _mm_sub_ps(delayed, samples);
			lines.MoveOn(number);
		}
		StoreVector(sound + at, _mm_fmadd_ps(samples, reverbVolume, _mm_mul_ps(drySamples, dryVolume)));
	}
	lines.Keep();
	SetAllWords(ctx, 15, ReverbBytes);
	return 1;
}

// mnc: MultiStream's effect 42FC7C02, LS 0x37628 and 0x37698 to 0x370E0: one channel's block when both filters are
// off, which leaves the volume. The first loop is for a volume that still glides, the second for one that has arrived.
// Registers as for mnc_sound_filter_ramp. r6 counts the bytes done: not 0 = the translated loop is under way.
int
mnc_sound_volume(const spu_context *ctx)
{
	const uint32_t volumeAddress = Word(ctx, 81) + 2 * TwiceFilterBytes;
	const uint32_t inAddress = Word(ctx, 84);
	const uint32_t outAddress = Word(ctx, 82);
	if (!Enabled() || Word(ctx, 6) != 0 || !Inside(volumeAddress, FloatBytes) || !Inside(inAddress, BlockBytes) ||
		!Inside(outAddress, BlockBytes) || !SameOrApart(inAddress, outAddress) || !IsApart(outAddress, volumeAddress, FloatBytes))
	{
		return 0;
	}
	spu_float_rz_enter();

	uint8_t *const volumeAt = LocalStore(ctx, volumeAddress);
	const float target = Float(ctx, 83);
	float volume = LoadFloat(volumeAt);
	const uint8_t *const in = LocalStore(ctx, inAddress);
	uint8_t *const out = LocalStore(ctx, outAddress);

	// One sample at a time while the volume changes, and until the rest is a whole number of eights.
	uint32_t at = 0;
	for (; at < BlockBytes && (volume != target || at % WideBytes != 0); at += FloatBytes)
	{
		volume = Glide(volume, target);
		StoreFloat(out + at, LoadFloat(in + at) * volume + 0.0f);
	}
	const __m256 volumes = _mm256_set1_ps(volume);
	for (; at < BlockBytes; at += WideBytes)
	{
		StoreWide(out + at, _mm256_mul_ps(LoadWide(in + at), volumes));
	}
	StoreFloat(volumeAt, volume);
	return 1;
}

// mnc: MultiStream's effect 4298F802, LS 0x37768 to 0x375E8: a channel that is switched off. r81 = 512 samples in,
// r80 = where they go. r6 counts the bytes done.
int
mnc_sound_copy(const spu_context *ctx)
{
	const uint32_t inAddress = Word(ctx, 81);
	const uint32_t outAddress = Word(ctx, 80);
	if (!Enabled() || Word(ctx, 6) != 0 || !Inside(inAddress, BlockBytes) || !Inside(outAddress, BlockBytes) ||
		!SameOrApart(inAddress, outAddress))
	{
		return 0;
	}
	memmove(LocalStore(ctx, outAddress), LocalStore(ctx, inAddress), BlockBytes);
	return 1;
}

// mnc: MultiStream's effect 42C61C02 (distortion), LS 0x38308 to 0x382C8: one channel's block. r84 = 512 samples in,
// r83 = the same out. Each is made louder (r86) and held between r14 and r13, which are -1 and 1. Its new value comes
// from the table at r89, r29 entries for each unit from -1 on, read between two entries. r87 + 8 = how much of the new
// value is wanted, r85 = the volume. r12 counts the bytes done, up to r15.
int
mnc_sound_shaper(const spu_context *ctx)
{
	constexpr uint32_t MixOffset = 8;
	constexpr float MostEntries = 4096.0f; // more than any table can have here; the game's has 200 or so
	const uint32_t inAddress = Word(ctx, 84);
	const uint32_t outAddress = Word(ctx, 83);
	const uint32_t tableAddress = Word(ctx, 89);
	const uint32_t mixAddress = Word(ctx, 87) + MixOffset;
	if (!Enabled() || Word(ctx, 12) != 0 || Word(ctx, 15) != BlockBytes || !Inside(inAddress, BlockBytes) ||
		!Inside(outAddress, BlockBytes) || !Inside(mixAddress, FloatBytes) || !SameOrApart(inAddress, outAddress) ||
		!IsApart(outAddress, mixAddress, FloatBytes))
	{
		return 0;
	}
	spu_float_rz_enter();

	const float lowest = Float(ctx, 14);
	const float highest = Float(ctx, 13);
	const float perUnit = Float(ctx, 29);
	const float firstPlace = (lowest + highest) * perUnit;
	const float lastPlace = (highest + highest) * perUnit;
	if (!(firstPlace >= 0.0f && firstPlace <= lastPlace && lastPlace < MostEntries))
	{
		return 0;
	}
	const uint32_t tableBytes = (static_cast<uint32_t>(lastPlace) + 2) * FloatBytes;
	if (!Inside(tableAddress, tableBytes) || !IsApart(outAddress, tableAddress, tableBytes))
	{
		return 0;
	}

	const uint8_t *const in = LocalStore(ctx, inAddress);
	uint8_t *const out = LocalStore(ctx, outAddress);
	const int *const table = reinterpret_cast<const int *>(LocalStore(ctx, tableAddress));
	const __m256 gain = _mm256_set1_ps(Float(ctx, 86));
	const __m256 least = _mm256_set1_ps(lowest);
	const __m256 most = _mm256_set1_ps(highest);
	const __m256 scale = _mm256_set1_ps(perUnit);
	const __m256 mix = _mm256_set1_ps(LoadFloat(LocalStore(ctx, mixAddress)));
	const __m256 volume = _mm256_set1_ps(Float(ctx, 85));
	for (uint32_t at = 0; at < BlockBytes; at += WideBytes)
	{
		const __m256 loud = _mm256_mul_ps(gain, LoadWide(in + at));
		// In this order a loud that is no number becomes the highest, as it does on the SPU, and stays within the table.
		const __m256 held = _mm256_max_ps(least, _mm256_min_ps(loud, most));
		const __m256 place = _mm256_mul_ps(_mm256_add_ps(held, most), scale);
		const __m256i entry = _mm256_cvttps_epi32(place);
		const __m256 between = _mm256_sub_ps(place, _mm256_cvtepi32_ps(entry));
		const __m256 here = _mm256_castsi256_ps(SwapWideBytes(_mm256_i32gather_epi32(table, entry, FloatBytes)));
		const __m256 next = _mm256_castsi256_ps(SwapWideBytes(_mm256_i32gather_epi32(table + 1, entry, FloatBytes)));
		const __m256 shaped = _mm256_fmadd_ps(between, _mm256_sub_ps(next, here), here);
		const __m256 mixed = _mm256_fmadd_ps(mix, _mm256_sub_ps(shaped, held), held);
		StoreWide(out + at, _mm256_mul_ps(volume, mixed));
	}
	return 1;
}
