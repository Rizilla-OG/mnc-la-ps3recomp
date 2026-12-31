// mnc: native version of the MP3 decoder's inner loops that read the frequency lines from the bit stream.
//
// What the game does. Its sound mixer, an SPU program, decodes about a dozen MP3 streams all the time (see
// mnc_mp3_decoder.cpp). The larger part of a block's 576 frequency lines, the "big values" of the standard
// (ISO/IEC 11172-3, 2.4.3.4), come in pairs, each pair as one Huffman code. The translated SPU code goes through the
// code's tree bit by bit and puts each value into its place in a vector, which took a fifth of the mixer's thread.
//
// What this file does instead. The same with the numbers in ordinary registers, and with a table for each code
// tree: the next eight bits say at once which code it is, unless it is a longer one, which is rare. The tables are
// made from the game's own trees the first time each is used.
//
// How it is hooked. The lifter puts a call at the start of the two loops (tools/spu_lifter.py --native-loop). A
// nonzero result means that pairs were read and the registers moved on by as many rounds. The last round, and all that is
// out of the ordinary, stays with the translated loop, so its ends are the game's own. MNC_MP3_DECODER=0 leaves all
// of it to the translated code. The results are the SPU's bit for bit.

#include "mnc_sound_native.h"
#include "mnc_spu_values.h"

#include <algorithm>
#include <array>
#include <cstdint>

// The hooks the translated decoder calls.
extern "C" int mnc_mp3_pairs(spu_context *ctx);
extern "C" int mnc_mp3_long_pairs(spu_context *ctx);

using namespace SpuValues;

namespace
{

// Whether to do the work here (MNC_MP3_DECODER, on unless set to 0).
bool
Enabled()
{
	static const bool setting = SoundNative::ReadSetting("MNC_MP3_DECODER");
	return SoundNative::IsOn(setting);
}

// A number of a tree, in the game's byte order.
int16_t
LoadHalf(const uint8_t *from)
{
	uint16_t value;
	memcpy(&value, from, sizeof value);
	return static_cast<int16_t>(__builtin_bswap16(value));
}

// ---- the code trees -------------------------------------------------------------------------------------------

// A tree is a row of signed 16-bit numbers. A negative one is a fork: the next bit 0 goes on with the number behind it,
// a 1 skips as many of them as it says. Any other is a leaf with the pair, x in the upper and y in the lower four bits.
constexpr uint32_t NodeBytes = 2;
constexpr int QuickBits = 8; // how many bits the table looks at
constexpr int LongestCode = 32; // more bits than any code has (the standard's longest has 19)
// So much of a tree is compared to know it again. mnc: guess, no two trees at the same place begin alike.
constexpr uint32_t CheckBytes = 16;

// What the next eight bits mean: a leaf and how many of them belong to it, or how far down the tree they lead.
struct QuickEntry
{
	int16_t leaf; // the pair. -1: the code is longer
	uint8_t bits; // its length
};

struct QuickTree
{
	uint32_t root = 0; // its local store address. 0 = this one is free
	std::array<uint8_t, CheckBytes> start = {};
	std::array<QuickEntry, 1 << QuickBits> entries = {};
};

// Goes through a tree bit by bit, the slow way. bits = the code, its first bit on top. Returns the leaf and sets its
// length, or -1 when there is none within `most` bits.
int
WalkTree(const uint8_t *localStore, const uint32_t root, uint32_t bits, const int most, int &length)
{
	uint32_t at = root;
	int node = LoadHalf(localStore + (at & LocalStoreMask));
	length = 0;
	while (node < 0)
	{
		if (length == most)
		{
			return -1;
		}
		const bool isOne = (bits >> 31) != 0;
		at += NodeBytes + (isOne ? static_cast<uint32_t>(-node) * NodeBytes : 0);
		bits <<= 1;
		length++;
		node = LoadHalf(localStore + (at & LocalStoreMask));
	}
	return node;
}

// The table of the tree at this address, made when it is seen for the first time. Each thread has its own: usually it is
// always the same one that mixes.
const QuickTree &
FindTree(const uint8_t *localStore, const uint32_t root)
{
	constexpr uint32_t MostTrees = 32; // the standard has 15 different ones for pairs
	thread_local std::array<QuickTree, MostTrees> trees;
	thread_local uint32_t oldest = 0; // the one to give up when another is needed
	const uint8_t *const start = localStore + root;
	const auto isThisTree = [root, start](const QuickTree &tree)
	{ return tree.root == root && memcmp(tree.start.data(), start, CheckBytes) == 0; };
	const auto known = std::find_if(trees.begin(), trees.end(), isThisTree);
	if (known != trees.end())
	{
		return *known;
	}

	QuickTree &tree = trees[oldest];
	oldest = (oldest + 1) % MostTrees;
	tree.root = root;
	memcpy(tree.start.data(), start, CheckBytes);
	for (uint32_t bits = 0; bits < tree.entries.size(); bits++)
	{
		int length;
		const int leaf = WalkTree(localStore, root, bits << (32 - QuickBits), QuickBits, length);
		tree.entries[bits] = {static_cast<int16_t>(leaf), static_cast<uint8_t>(length)};
	}
	return tree;
}

// ---- the bit stream -------------------------------------------------------------------------------------------

struct BitReader
{
	uint32_t cache; // the next bits, the first one on top
	int bits; // how many there are
	uint32_t next; // local store address of the next byte
	uint32_t left; // bits of the stream behind the cache

	// Adds whole bytes until there are at least 24 bits.
	void
	Fill(const uint8_t *localStore)
	{
		const int bytes = (31 - bits) / 8;
		if (bytes > 0)
		{
			const uint32_t ahead = LoadWord(localStore + (next & LocalStoreMask)) >> (32 - 8 * bytes);
			cache |= ahead << (32 - bits - 8 * bytes);
			bits += 8 * bytes;
			next += static_cast<uint32_t>(bytes);
			left -= static_cast<uint32_t>(8 * bytes);
		}
	}

	// Leaves out bits.
	void
	Skip(const int count)
	{
		cache <<= count;
		bits -= count;
	}
};

// ---- the loops ------------------------------------------------------------------------------------------------

// The registers the two loops use alike.
enum SharedRegister
{
	TreeRegister = 19, // root of the code tree
	BandLeftRegister = 20, // pairs left in this scale factor band
	CacheRegister = 23, // BitReader
	BitsRegister = 24,
	NextRegister = 25,
	LeftRegister = 26,
	LastBandRegister = 27, // the last band with a value other than 0
	BandRegister = 32,
	NextBandRegister = 33,
	PairsRegister = 34, // pairs in this region
	GainRegister = 36, // what this band's values are multiplied with
	SecondScaleRegister = 62, // next entry of the second list of scale factors
	FirstScaleRegister = 63, // and of the first. The two are added up
	PowersRegister = 66, // n to the power of 4/3 for n = 0..255
	BandSizesRegister = 68, // pairs in each band, for all sampling rates
	ExtraBitsRegister = 55, // mnc_mp3_long_pairs only: how many extra bits a 15 has
};

// And those they do not.
struct LoopRegisters
{
	int samples; // where the next two values go
	int done; // pairs read so far
	int gainShift; // how far a scale factor is shifted to give a place in the gain table
	int gains; // that table
	int bandRow; // where this sampling rate starts in the band sizes, in words
};

constexpr uint32_t LsNextByte = 0x29B34; // the decoder keeps BitReader::next here as well
constexpr uint32_t LastBand = 21; // what is behind it is done in another way
constexpr uint32_t MostPairs = 288; // in a block
constexpr uint32_t MostStreamBytes = 4096; // more than that many pairs can take
constexpr int ExtraMark = 15; // a value that has extra bits
constexpr uint32_t Powers = 256;

// Reads all pairs of a region but the last one. HasExtraBits: the code table is one of those for large values.
template <bool HasExtraBits>
int
ReadPairs(spu_context *ctx, const LoopRegisters &registers)
{
	const uint32_t pairs = Word(ctx, PairsRegister);
	const uint32_t root = Word(ctx, TreeRegister) & LocalStoreMask;
	const uint32_t powersAddress = Word(ctx, PowersRegister);
	const uint32_t sizesAddress = Word(ctx, BandSizesRegister) + Word(ctx, registers.bandRow) * FloatBytes;
	const uint32_t gainsAddress = Word(ctx, registers.gains);
	const uint32_t gainShift = Word(ctx, registers.gainShift);
	const int extraBits = HasExtraBits ? static_cast<int>(Word(ctx, ExtraBitsRegister)) : 0;
	uint32_t done = Word(ctx, registers.done);
	uint32_t samples = Word(ctx, registers.samples);
	uint32_t bandLeft = Word(ctx, BandLeftRegister);
	uint32_t band = Word(ctx, BandRegister);
	uint32_t nextBand = Word(ctx, NextBandRegister);
	uint32_t lastBand = Word(ctx, LastBandRegister);
	uint32_t firstScale = Word(ctx, FirstScaleRegister);
	uint32_t secondScale = Word(ctx, SecondScaleRegister);
	float gain = Float(ctx, GainRegister);
	BitReader reader = {Word(ctx, CacheRegister), static_cast<int>(Word(ctx, BitsRegister)), Word(ctx, NextRegister),
		Word(ctx, LeftRegister)};

	const bool isUsual = pairs <= MostPairs && done + 1 < pairs && bandLeft - 1 < MostPairs && nextBand <= LastBand + 1 &&
						 reader.bits >= 0 && reader.bits <= 32 && gainShift < 8 && extraBits >= 0 && extraBits <= 13 &&
						 (root & (NodeBytes - 1)) == 0 && root != 0 && root + CheckBytes <= SPU_LS_SIZE &&
						 (reader.next & LocalStoreMask) + MostStreamBytes <= SPU_LS_SIZE &&
						 ((firstScale | secondScale | gainsAddress) & (FloatBytes - 1)) == 0 &&
						 Inside(samples, (pairs - done) * 2 * FloatBytes) && Inside(powersAddress, Powers * FloatBytes) &&
						 Inside(sizesAddress, (LastBand + 1) * FloatBytes);
	if (!Enabled() || !isUsual)
	{
		return 0;
	}
	const QuickTree &tree = FindTree(ctx->ls, root);
	spu_float_rz_enter();

	const uint8_t *const powers = LocalStore(ctx, powersAddress);
	const uint8_t *const sizes = LocalStore(ctx, sizesAddress);
	uint8_t *out = LocalStore(ctx, samples);
	const uint32_t firstDone = done;
	const uint32_t firstByte = reader.next;
	while (done + 1 < pairs)
	{
		// The pair that ends a band is left to the translated loop when what comes after is not simply the next band.
		uint32_t nextSize = 0;
		if (bandLeft == 1)
		{
			nextSize = nextBand < LastBand ? LoadWord(sizes + nextBand * FloatBytes) : 0;
			if (nextSize == 0 || nextSize > MostPairs)
			{
				break;
			}
		}

		const BitReader before = reader;
		reader.Fill(ctx->ls);
		const QuickEntry quick = tree.entries[reader.cache >> (32 - QuickBits)];
		int leaf = quick.leaf;
		int length = quick.bits;
		if (leaf < 0)
		{
			leaf = WalkTree(ctx->ls, root, reader.cache, LongestCode, length);
			if (leaf < 0 || length + 2 > reader.bits) // and the two signs
			{
				reader = before;
				break;
			}
		}
		reader.Skip(length);

		// Each value: its extra bits if it has them, then its sign if it is not zero.
		std::array<uint32_t, 2> values = {static_cast<uint32_t>(leaf >> 4), static_cast<uint32_t>(leaf & 15)};
		std::array<uint32_t, 2> signs;
		for (int which = 0; which < 2; which++)
		{
			if (HasExtraBits && values[which] == ExtraMark)
			{
				reader.Fill(ctx->ls);
				values[which] += static_cast<uint32_t>(static_cast<uint64_t>(reader.cache) >> (32 - extraBits));
				reader.Skip(extraBits);
			}
			signs[which] = reader.cache & 0x80000000u;
			reader.Skip(values[which] != 0 ? 1 : 0);
		}
		if (values[0] >= Powers || values[1] >= Powers)
		{
			reader = before;
			break;
		}
		for (int which = 0; which < 2; which++)
		{
			const uint32_t bits = LoadWord(powers + values[which] * FloatBytes) | signs[which];
			float value;
			memcpy(&value, &bits, sizeof value);
			// The SPU has no -0: rounding toward zero, a sum with +0 is never one.
			StoreFloat(out + which * FloatBytes, gain * value + 0.0f);
		}
		lastBand = leaf != 0 ? band : lastBand;

		out += 2 * FloatBytes;
		samples += 2 * FloatBytes;
		done++;
		bandLeft--;
		if (bandLeft == 0)
		{
			bandLeft = nextSize;
			band = nextBand;
			nextBand++;
			const uint32_t scale = LoadWord(LocalStore(ctx, firstScale)) + LoadWord(LocalStore(ctx, secondScale));
			firstScale += FloatBytes;
			secondScale += FloatBytes;
			gain = LoadFloat(LocalStore(ctx, gainsAddress + (scale << gainShift) * FloatBytes));
		}
	}
	if (done == firstDone)
	{
		return 0;
	}

	if (reader.next != firstByte)
	{
		StoreWord(ctx->ls + LsNextByte, reader.next);
	}
	SetAllWords(ctx, registers.done, done);
	SetAllWords(ctx, registers.samples, samples);
	SetAllWords(ctx, BandLeftRegister, bandLeft);
	SetAllWords(ctx, BandRegister, band);
	SetAllWords(ctx, NextBandRegister, nextBand);
	SetAllWords(ctx, LastBandRegister, lastBand);
	SetAllWords(ctx, FirstScaleRegister, firstScale);
	SetAllWords(ctx, SecondScaleRegister, secondScale);
	SetAllWords(ctx, CacheRegister, reader.cache);
	SetAllWords(ctx, BitsRegister, static_cast<uint32_t>(reader.bits));
	SetAllWords(ctx, NextRegister, reader.next);
	SetAllWords(ctx, LeftRegister, reader.left);
	SetFloat(ctx, GainRegister, gain);
	return 1;
}

} // namespace

// mnc: MultiStream's decoder, LS 0x1D2B8: pairs of values from 0 to 15.
int
mnc_mp3_pairs(spu_context *ctx)
{
	static constexpr LoopRegisters registers = {.samples = 15, .done = 22, .gainShift = 71, .gains = 72, .bandRow = 77};
	return ReadPairs<false>(ctx, registers);
}

// mnc: MultiStream's decoder, LS 0x1C9F0: pairs of values where a 15 has extra bits to add (r55 = how many).
int
mnc_mp3_long_pairs(spu_context *ctx)
{
	static constexpr LoopRegisters registers = {.samples = 16, .done = 21, .gainShift = 75, .gains = 70, .bandRow = 73};
	return ReadPairs<true>(ctx, registers);
}
