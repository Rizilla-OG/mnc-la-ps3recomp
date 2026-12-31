// mnc: the native triangle cull of the Edge geometry job (SPU job 0x91DB, function at job
// LS 0x83E0..0x92F4).
//
// What the function does, in the game's terms. A geometry job has a context block in its
// local store that names the mesh being worked on: a table of vertex positions, a list of
// triangle indexes, the matrices and the viewport of the view being drawn. The cull has two
// stages.
//   Vertex stage: every position is taken through the matrices to the screen. For each vertex
//   it keeps a 16-byte record: screen x and y, a clip code (one bit for each side of the
//   scissor box and of the depth range the vertex lies outside of), and a packed word with
//   the pixel-snapped x and y and a "w is positive" bit.
//   Triangle stage: a triangle is dropped when it has no area, when its snapped corners share
//   one x or one y (it covers no pixel centre), when all three corners are outside the same
//   side of the box, or when it faces away (if the mode asks for that). The index list is
//   then closed up in place so that only the kept triangles remain, and their count goes into
//   the context and back to the caller.
//
// Same results as the SPU. The SPU's floats are not the host's: every result is cut toward
// zero, tiny results become +0, there is no infinity and no NaN, and the reciprocal comes
// from an estimate table. Which triangles survive depends on the last bit of that
// arithmetic, so this file keeps it:
//   - the host runs with rounding toward zero, flush-to-zero and denormals-are-zero, and uses
//     fused multiply-adds where the SPU code does. For ordinary values that is the SPU's
//     arithmetic bit for bit;
//   - the reciprocal estimate and its interpolation are the SPU's integer rules;
//   - any group of vertexes or any triangle in which a value leaves the ordinary range (a
//     zero where the sign of zero could show, or anything near the top of the float range) is
//     redone with ps3recomp's reference implementation of the SPU operations, the same one
//     the translated job is built on.
// So the fast path never has to be trusted with a case it does not provably get right.
//
// What is not handled (the lifted function runs instead; EdgeCull_Run returns false before
// writing anything): mode 0 and unknown modes, the alternate vertex stage (r5 != 0), sample
// flavor 5 (the job's second triangle loop), an empty mesh, and addresses that are not
// multiples of 16 or leave the local store.
//
// Byte order. The local store is big endian. Vertex records are kept a second time in host
// order (t_vertices) so that the triangle stage does not swap bytes for every corner.

#include "mnc_edge_cull_native.h"

// ps3recomp's SPU operations on 128-bit registers (u128, four lanes): the exact reference
// arithmetic, and the reciprocal estimate table.
#include <spu_helpers.h>

#include <cstdint>
#include <cstring>
#include <immintrin.h>
#include <vector>

namespace
{

constexpr uint32_t LocalStoreBytes = 256u * 1024u;
constexpr uint32_t LocalStoreQuadMask = 0x3FFF0u; // a quad address: inside the store, low 4 bits dropped

// MXCSR values: the host default, and the SPU's single-precision behavior (all exceptions
// masked, denormals-are-zero, round toward zero, flush-to-zero).
constexpr uint32_t MxcsrDefault = 0x1F80u;
constexpr uint32_t MxcsrSpu = 0xFFC0u;

constexpr uint32_t SignBit = 0x80000000u;
constexpr uint32_t ExponentMask = 0x7F800000u;
// 2^60 as a float. Screen coordinates below it cannot overflow the area arithmetic.
constexpr uint32_t BigCoordinateBits = 0x5D800000u;

// Context offsets (job LS 0x10F80 + these). Names are ours; mnc: guess, the meanings in
// brackets follow the public shape of Sony's Edge geometry structures.
constexpr uint32_t CtxFlags = 0x00u; // u8: low nibble = table slot of the record array, 0x10 = records overwrite the positions
constexpr uint32_t CtxWindingClass = 0x05u; // u8: high nibble; 0 and 2 flip the facing test
constexpr uint32_t CtxVertexCount = 0x08u; // u16
constexpr uint32_t CtxIndexCount = 0x0Au; // u16
constexpr uint32_t CtxTableSlots = 0x10u; // u32 each: slot k holds the record array's address
constexpr uint32_t CtxIndexBuffer = 0x50u; // u32: index list, input and output
constexpr uint32_t CtxFreePointer = 0x58u; // u32: end of the index list, rounded up to 16 (written)
constexpr uint32_t CtxPositions = 0x5Cu; // u32: position table, 16 bytes a vertex: x, y, z, unused
constexpr uint32_t CtxMatrixB = 0x80u; // 3 rows of 4 floats [local to world]
constexpr uint32_t CtxScissor = 0x100u; // 4 x u16: x, y, width, height
constexpr uint32_t CtxDepthRange = 0x108u; // 2 floats
constexpr uint32_t CtxMatrixA = 0x110u; // 4 rows of 4 floats [view projection]
constexpr uint32_t CtxScale = 0x150u; // 3 floats [viewport scale]
constexpr uint32_t CtxOffset = 0x160u; // 3 floats [viewport offset]
constexpr uint32_t CtxSampleFlavor = 0x170u; // u8 [multisample mode]
constexpr uint32_t CtxVisibleCount = 0x188u; // u32: visible index count (written)
constexpr uint32_t CtxBytes = 0x190u;

// Clip code bits, as the job packs them into the top byte of a record's third word.
constexpr uint32_t CodeNear = 0x80000000u; // depth below the range
constexpr uint32_t CodeLeft = 0x40000000u;
constexpr uint32_t CodeTop = 0x20000000u;
constexpr uint32_t CodeRight = 0x10000000u;
constexpr uint32_t CodeBottom = 0x08000000u;
constexpr uint32_t CodeFar = 0x04000000u; // depth above the range
constexpr uint32_t CodeMask = 0xFF000000u;
// Ours, never stored in the local store: a screen coordinate too large for the fast area path.
constexpr uint32_t CodeBigCoordinate = 0x00000001u;

// A vertex record in host byte order.
struct HostVertex
{
	uint32_t screenX; // float bits
	uint32_t screenY; // float bits
	uint32_t code; // clip code in the top byte, CodeBigCoordinate in bit 0
	uint32_t packed; // bit 31: w > 0; bits 30..16: snapped x; bits 15..0: snapped y
};

// Everything about a call that does not change from vertex to vertex, as float bit patterns.
struct CullConstants
{
	uint32_t matrix[4][4]; // matrix A times matrix B: row r gives clip x, y, z, w
	uint32_t scale[3];
	uint32_t offset[3];
	uint32_t boxLeft, boxTop, boxRight, boxBottom; // scissor box as floats
	uint32_t depthLow, depthHigh;
	uint32_t snapMask; // clears the fixed-point bits below the sample grid
};

thread_local std::vector<HostVertex> t_vertices;
thread_local std::vector<uint8_t> t_indexCopy;
thread_local std::vector<uint8_t> t_rejected;
thread_local EdgeCullStats t_stats;
bool s_referenceOnly;

uint32_t
ReadBe16(const uint8_t *bytes)
{
	return ((uint32_t)bytes[0] << 8) | bytes[1];
}

uint32_t
ReadBe32(const uint8_t *bytes)
{
	return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) | ((uint32_t)bytes[2] << 8) | bytes[3];
}

void
WriteBe32(uint8_t *bytes, uint32_t value)
{
	bytes[0] = (uint8_t)(value >> 24);
	bytes[1] = (uint8_t)(value >> 16);
	bytes[2] = (uint8_t)(value >> 8);
	bytes[3] = (uint8_t)value;
}

// A register with the same word in all four lanes.
u128
Splat(uint32_t bits)
{
	u128 value;
	value._u32[0] = value._u32[1] = value._u32[2] = value._u32[3] = bits;
	return value;
}

// CodeBigCoordinate when a screen coordinate is too large for the fast area arithmetic.
uint32_t
BigCoordinateFlag(uint32_t screenX, uint32_t screenY)
{
	return ((screenX & ~SignBit) >= BigCoordinateBits || (screenY & ~SignBit) >= BigCoordinateBits) ? CodeBigCoordinate : 0u;
}

// Vector loads and stores on memory of any type and alignment.
inline __m128i
Load128(const void *memory)
{
	return _mm_loadu_si128(static_cast<const __m128i *>(memory));
}

inline void
Store128(void *memory, __m128i value)
{
	_mm_storeu_si128(static_cast<__m128i *>(memory), value);
}

inline __m256i
Load256(const void *memory)
{
	return _mm256_loadu_si256(static_cast<const __m256i *>(memory));
}

inline void
Store256(void *memory, __m256i value)
{
	_mm256_storeu_si256(static_cast<__m256i *>(memory), value);
}

// The SPU's "greater than" on two float bit patterns: strict, every value with exponent 0
// counts as zero, and exponent 255 is just a large number.
bool
SpuGreater(uint32_t a, uint32_t b)
{
	if ((a & ExponentMask) == 0u)
	{
		a = 0u;
	}
	if ((b & ExponentMask) == 0u)
	{
		b = 0u;
	}
	if ((a ^ b) & SignBit)
	{
		return (b & SignBit) != 0u; // different signs: a is the larger one when b is the negative one
	}
	return (a & SignBit) ? a < b : a > b;
}

// A float bit pattern below 2^limit in magnitude (limit as a biased exponent, 127 + power).
bool
MagnitudeBelow(uint32_t bits, uint32_t biasedExponent)
{
	return (bits & ~SignBit) < (biasedExponent << 23);
}

// +0 in the lanes that hold a zero of either sign: the SPU never produces -0.
__m128
PositiveZero(__m128 value)
{
	return _mm_and_ps(value, _mm_cmpneq_ps(value, _mm_setzero_ps()));
}

// Reads the call's constants from the context (MXCSR: host default on entry and on return).
// Result: true when the vertex stage may use the fast path, i.e. the combined matrix and
// the depth range are far enough from the top of the float range.
bool
ReadConstants(const uint8_t *context, CullConstants &constants)
{
	uint32_t rowsA[4][4], rowsB[4][4];
	bool ordinary = true;
	for (uint32_t row = 0; row < 4u; row++)
	{
		for (uint32_t column = 0; column < 4u; column++)
		{
			rowsA[row][column] = ReadBe32(context + CtxMatrixA + 16u * row + 4u * column);
			// matrix B has three rows in the context; its fourth is 0 0 0 1
			rowsB[row][column] = row < 3u ? ReadBe32(context + CtxMatrixB + 16u * row + 4u * column) : (column == 3u ? 0x3F800000u : 0u);
			ordinary = ordinary && MagnitudeBelow(rowsA[row][column], 127u + 60u) && MagnitudeBelow(rowsB[row][column], 127u + 60u);
		}
	}
	// matrix[r][j] = A[r][0]*B0[j] + A[r][1]*B1[j] + A[r][2]*B2[j] + A[r][3]*B3[j]: a plain
	// multiply first, then three fused multiply-adds, as the job nests them.
	if (ordinary && !s_referenceOnly)
	{
		// No product of two values below 2^60 overflows, so the host gets every step right
		// once zeros are made +0 again.
		_mm_setcsr(MxcsrSpu);
		__m128 b[4];
		for (uint32_t row = 0; row < 4u; row++)
		{
			b[row] = _mm_castsi128_ps(Load128(rowsB[row]));
		}
		for (uint32_t row = 0; row < 4u; row++)
		{
			__m128 sum = PositiveZero(_mm_mul_ps(_mm_castsi128_ps(_mm_set1_epi32((int)rowsA[row][0])), b[0]));
			for (uint32_t term = 1; term < 4u; term++)
			{
				sum = PositiveZero(_mm_fmadd_ps(_mm_castsi128_ps(_mm_set1_epi32((int)rowsA[row][term])), b[term], sum));
			}
			Store128(constants.matrix[row], _mm_castps_si128(sum));
		}
		_mm_setcsr(MxcsrDefault);
	}
	else
	{
		u128 b[4];
		for (uint32_t row = 0; row < 4u; row++)
		{
			memcpy(b[row]._u32, rowsB[row], 16);
		}
		for (uint32_t row = 0; row < 4u; row++)
		{
			u128 sum = spu_fm(Splat(rowsA[row][0]), b[0]);
			for (uint32_t term = 1; term < 4u; term++)
			{
				sum = spu_fma(Splat(rowsA[row][term]), b[term], sum);
			}
			memcpy(constants.matrix[row], sum._u32, sizeof(constants.matrix[row]));
		}
	}
	for (uint32_t axis = 0; axis < 3u; axis++)
	{
		constants.scale[axis] = ReadBe32(context + CtxScale + 4u * axis);
		constants.offset[axis] = ReadBe32(context + CtxOffset + 4u * axis);
	}
	// The box corners are 16-bit integers; x + width and y + height wrap at 16 bits.
	const uint32_t left = ReadBe16(context + CtxScissor), top = ReadBe16(context + CtxScissor + 2);
	const uint32_t right = (left + ReadBe16(context + CtxScissor + 4)) & 0xFFFFu;
	const uint32_t bottom = (top + ReadBe16(context + CtxScissor + 6)) & 0xFFFFu;
	const float corners[4] = {(float)left, (float)top, (float)right, (float)bottom};
	memcpy(&constants.boxLeft, &corners[0], 4);
	memcpy(&constants.boxTop, &corners[1], 4);
	memcpy(&constants.boxRight, &corners[2], 4);
	memcpy(&constants.boxBottom, &corners[3], 4);
	// The depth range may come either way round.
	const uint32_t depth0 = ReadBe32(context + CtxDepthRange), depth1 = ReadBe32(context + CtxDepthRange + 4);
	const bool firstIsHigher = SpuGreater(depth0, depth1);
	constants.depthLow = firstIsHigher ? depth1 : depth0;
	constants.depthHigh = firstIsHigher ? depth0 : depth1;
	const uint32_t flavor = context[CtxSampleFlavor];
	constants.snapMask = (flavor <= 2u || flavor >= 6u) ? 0xFFFFFFFCu : (flavor == 5u ? 0xFFFFFFFFu : 0xFFFFFFFEu);
	// For the fast vertex path: with positions and matrix entries below 2^40 no step of a clip
	// coordinate can overflow, and the depth compares need ordinary numbers.
	bool fast = MagnitudeBelow(constants.depthLow, 127u + 60u) && MagnitudeBelow(constants.depthHigh, 127u + 60u);
	for (uint32_t row = 0; row < 4u; row++)
	{
		for (uint32_t column = 0; column < 4u; column++)
		{
			fast = fast && MagnitudeBelow(constants.matrix[row][column], 127u + 40u);
		}
	}
	return fast;
}

// Vertex stage for four vertexes with the SPU reference arithmetic (MXCSR: host default).
// positions: x, y, z float bits of each vertex. records: the four results.
void
ReferenceVertexGroup(const uint32_t positions[][3], const CullConstants &constants, HostVertex records[4])
{
	u128 x, y, z;
	for (uint32_t lane = 0; lane < 4u; lane++)
	{
		x._u32[lane] = positions[lane][0];
		y._u32[lane] = positions[lane][1];
		z._u32[lane] = positions[lane][2];
	}
	u128 clip[4];
	for (uint32_t row = 0; row < 4u; row++)
	{
		const uint32_t *m = constants.matrix[row];
		clip[row] = spu_fma(z, Splat(m[2]), spu_fma(y, Splat(m[1]), spu_fma(x, Splat(m[0]), Splat(m[3]))));
	}
	// 1 / w: the estimate, interpolated, then one Newton step.
	const u128 w = clip[3];
	const u128 estimate = spu_fi(w, spu_frest(w));
	const u128 error = spu_fnms(estimate, w, Splat(0x3F800000u));
	const u128 reciprocal = spu_fma(error, estimate, estimate);
	u128 normalX = spu_fm(clip[0], reciprocal);
	u128 normalY = spu_fm(clip[1], reciprocal);
	const u128 normalZ = spu_fm(clip[2], reciprocal);
	// x and y take the sign of w once more; z does not.
	for (uint32_t lane = 0; lane < 4u; lane++)
	{
		normalX._u32[lane] ^= w._u32[lane] & SignBit;
		normalY._u32[lane] ^= w._u32[lane] & SignBit;
	}
	const u128 screenX = spu_fma(normalX, Splat(constants.scale[0]), Splat(constants.offset[0]));
	const u128 screenY = spu_fma(normalY, Splat(constants.scale[1]), Splat(constants.offset[1]));
	const u128 screenZ = spu_fma(normalZ, Splat(constants.scale[2]), Splat(constants.offset[2]));
	// Fixed point with 3 fraction bits (SPU cflts operand 173 - 3), snapped to the sample grid.
	const u128 fixedX = spu_cflts(screenX, 170);
	const u128 fixedY = spu_cflts(screenY, 170);
	const u128 wPositive = spu_fcgt(w, Splat(0u));
	const u128 near = spu_fcgt(Splat(constants.depthLow), screenZ);
	const u128 left = spu_fcgt(Splat(constants.boxLeft), screenX);
	const u128 top = spu_fcgt(Splat(constants.boxTop), screenY);
	const u128 right = spu_fcgt(screenX, Splat(constants.boxRight));
	const u128 bottom = spu_fcgt(screenY, Splat(constants.boxBottom));
	const u128 far = spu_fcgt(screenZ, Splat(constants.depthHigh));
	for (uint32_t lane = 0; lane < 4u; lane++)
	{
		HostVertex &record = records[lane];
		record.screenX = screenX._u32[lane];
		record.screenY = screenY._u32[lane];
		record.code = (near._u32[lane] & CodeNear) | (left._u32[lane] & CodeLeft) | (top._u32[lane] & CodeTop) |
					  (right._u32[lane] & CodeRight) | (bottom._u32[lane] & CodeBottom) | (far._u32[lane] & CodeFar) |
					  BigCoordinateFlag(record.screenX, record.screenY);
		const uint32_t snappedX = fixedX._u32[lane] & constants.snapMask;
		const uint32_t snappedY = fixedY._u32[lane] & constants.snapMask;
		record.packed = (wPositive._u32[lane] & SignBit) | ((snappedX & 0x7FFFu) << 16) | (snappedY & 0xFFFFu);
	}
}

// The fraction field of the SPU reciprocal estimate for each of its 32 table entries: a
// 13-bit base above a 10-bit step.
struct EstimateTable
{
	int32_t fraction[32];

	EstimateTable()
	{
		for (uint32_t i = 0; i < 32u; i++)
		{
			fraction[i] = (int32_t)(spu_frest_fraction_lut[i] & 0x7FFFFFu);
		}
	}
};

const EstimateTable s_estimateTable;

// The SPU's frest followed by fi for eight lanes whose biased exponent is 2..250, as integer
// work on the bit fields. The estimate has exponent 253 - e and the table fraction; the
// interpolation takes
//   m = (2^13 + base) * 2^19 - step * (low 19 bits of the operand)
// which is 1.x or 0.1x in fixed point with 32 fraction bits, shifts it up when it is below
// one (the exponent then goes down by one) and keeps 23 fraction bits, cut off.
// m needs 33 bits; its top bit is "the low 32 bits of the first term are not below the
// product", so 32-bit lanes do.
__m256
ReciprocalEstimate(__m256 operand)
{
	const __m256i bits = _mm256_castps_si256(operand);
	const __m256i sign = _mm256_and_si256(bits, _mm256_set1_epi32((int)SignBit));
	const __m256i exponent = _mm256_and_si256(_mm256_srli_epi32(bits, 23), _mm256_set1_epi32(0xFF));
	const __m256i entry = _mm256_and_si256(_mm256_srli_epi32(bits, 18), _mm256_set1_epi32(0x1F));
	const __m256i tableFraction = _mm256_i32gather_epi32(s_estimateTable.fraction, entry, 4);
	const __m256i baseTimes = _mm256_slli_epi32(_mm256_srli_epi32(tableFraction, 10), 19); // low 32 bits of (2^13 + base) << 19
	const __m256i step = _mm256_and_si256(tableFraction, _mm256_set1_epi32(0x3FF));
	const __m256i product = _mm256_mullo_epi32(step, _mm256_and_si256(bits, _mm256_set1_epi32(0x7FFFF)));
	const __m256i low = _mm256_sub_epi32(baseTimes, product);
	const __m256i atLeastOne = _mm256_cmpeq_epi32(_mm256_max_epu32(baseTimes, product), baseTimes);
	const __m256i fraction = _mm256_and_si256(_mm256_blendv_epi8(_mm256_srli_epi32(low, 8), _mm256_srli_epi32(low, 9), atLeastOne), _mm256_set1_epi32(0x7FFFFF));
	// exponent 253 - e, one less when the value was below one (adding the all-ones "not" mask)
	const __m256i resultExponent = _mm256_add_epi32(_mm256_sub_epi32(_mm256_set1_epi32(253), exponent), _mm256_andnot_si256(atLeastOne, _mm256_set1_epi32(-1)));
	return _mm256_castsi256_ps(_mm256_or_si256(sign, _mm256_or_si256(_mm256_slli_epi32(resultExponent, 23), fraction)));
}

__m256
Broadcast(uint32_t bits)
{
	return _mm256_castsi256_ps(_mm256_set1_epi32((int)bits));
}

// A float's bits without the sign: as signed integers these order like the magnitudes.
__m256i
Magnitude(__m256 value)
{
	return _mm256_and_si256(_mm256_castps_si256(value), _mm256_set1_epi32(0x7FFFFFFF));
}

// The constants of a call as host vectors, for the fast vertex path.
struct VertexVectors
{
	__m256 matrix[4][4];
	__m256 scale[3];
	__m256 offset[3];
	__m256 boxLeft, boxTop, boxRight, boxBottom, depthLow, depthHigh;
	__m256i snapMask;

	explicit VertexVectors(const CullConstants &constants)
	{
		for (uint32_t row = 0; row < 4u; row++)
		{
			for (uint32_t column = 0; column < 4u; column++)
			{
				matrix[row][column] = Broadcast(constants.matrix[row][column]);
			}
		}
		for (uint32_t axis = 0; axis < 3u; axis++)
		{
			scale[axis] = Broadcast(constants.scale[axis]);
			offset[axis] = Broadcast(constants.offset[axis]);
		}
		boxLeft = Broadcast(constants.boxLeft);
		boxTop = Broadcast(constants.boxTop);
		boxRight = Broadcast(constants.boxRight);
		boxBottom = Broadcast(constants.boxBottom);
		depthLow = Broadcast(constants.depthLow);
		depthHigh = Broadcast(constants.depthHigh);
		snapMask = _mm256_set1_epi32((int)constants.snapMask);
	}
};

// Float to fixed point with 3 fraction bits, cut toward zero, as the SPU's cflts saturates:
// the host conversion already gives 0x80000000 for everything out of range, which is right
// for the negative side; the positive side becomes 0x7FFFFFFF.
__m256i
ToFixed3(__m256 value)
{
	const __m256i converted = _mm256_cvttps_epi32(_mm256_mul_ps(value, _mm256_set1_ps(8.0f)));
	const __m256 tooHigh = _mm256_cmp_ps(value, _mm256_set1_ps(268435456.0f), _CMP_GE_OQ); // 2^28
	return _mm256_blendv_epi8(converted, _mm256_set1_epi32(0x7FFFFFFF), _mm256_castps_si256(tooHigh));
}

// All-ones where the first operand is greater, as a code bit.
__m256i
CodeWhereGreater(__m256 a, __m256 b, uint32_t codeBit)
{
	return _mm256_and_si256(_mm256_castps_si256(_mm256_cmp_ps(a, b, _CMP_GT_OQ)), _mm256_set1_epi32((int)codeBit));
}

// Vertex stage for eight vertexes on the fast path (MXCSR: the SPU's). source: eight
// position records in the local store. Result: false when a value left the range in which
// host and SPU arithmetic agree; the records are then not to be used.
//
// Where the two could differ, and what rules it out (ReadConstants has already bounded the
// matrix):
//   overflow    the SPU saturates past the host's largest float. Positions below 2^40 keep
//               the clip coordinates far from it; the divided and the screen values are
//               looked at directly.
//   w           the estimate's rules for zero and for the ends of the exponent range are
//               not coded here: exponent 2..250 only.
//   zero        the SPU has no -0. A zero on the way only matters if a screen value ends up
//               zero, and those are made +0, which is what the SPU stores.
//   NaN, inf    not SPU values at all; they reach the screen values and are caught there.
bool
FastVertexGroup(const uint8_t *source, const VertexVectors &v, HostVertex records[8])
{
	// Vertexes 0..3 in the low halves, 4..7 in the high halves; x, y, z, unused in each record.
	const __m256i byteSwap = _mm256_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12, 3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
	__m256 row[4];
	for (uint32_t i = 0; i < 4u; i++)
	{
		const __m256i raw = _mm256_inserti128_si256(_mm256_castsi128_si256(Load128(source + 16u * i)),
			Load128(source + 16u * (i + 4u)), 1);
		row[i] = _mm256_castsi256_ps(_mm256_shuffle_epi8(raw, byteSwap));
	}
	const __m256 low01 = _mm256_unpacklo_ps(row[0], row[1]), high01 = _mm256_unpackhi_ps(row[0], row[1]);
	const __m256 low23 = _mm256_unpacklo_ps(row[2], row[3]), high23 = _mm256_unpackhi_ps(row[2], row[3]);
	const __m256 x = _mm256_shuffle_ps(low01, low23, 0x44), y = _mm256_shuffle_ps(low01, low23, 0xEE), z = _mm256_shuffle_ps(high01, high23, 0x44);
	__m256 clip[4];
	for (uint32_t i = 0; i < 4u; i++)
	{
		clip[i] = _mm256_fmadd_ps(z, v.matrix[i][2], _mm256_fmadd_ps(y, v.matrix[i][1], _mm256_fmadd_ps(x, v.matrix[i][0], v.matrix[i][3])));
	}
	// 1 / w: the estimate, interpolated, then one Newton step.
	const __m256 w = clip[3];
	const __m256 estimate = ReciprocalEstimate(w);
	const __m256 error = _mm256_fnmadd_ps(estimate, w, _mm256_set1_ps(1.0f));
	const __m256 reciprocal = _mm256_fmadd_ps(error, estimate, estimate);
	const __m256 normalX = _mm256_mul_ps(clip[0], reciprocal);
	const __m256 normalY = _mm256_mul_ps(clip[1], reciprocal);
	const __m256 normalZ = _mm256_mul_ps(clip[2], reciprocal);
	// x and y take the sign of w once more; z does not.
	const __m256 wSign = _mm256_and_ps(w, Broadcast(SignBit));
	__m256 screenX = _mm256_fmadd_ps(_mm256_xor_ps(normalX, wSign), v.scale[0], v.offset[0]);
	__m256 screenY = _mm256_fmadd_ps(_mm256_xor_ps(normalY, wSign), v.scale[1], v.offset[1]);
	const __m256 screenZ = _mm256_fmadd_ps(normalZ, v.scale[2], v.offset[2]);
	const __m256 zero = _mm256_setzero_ps();
	screenX = _mm256_and_ps(screenX, _mm256_cmp_ps(screenX, zero, _CMP_NEQ_UQ));
	screenY = _mm256_and_ps(screenY, _mm256_cmp_ps(screenY, zero, _CMP_NEQ_UQ));
	// the range checks (see above)
	const __m256i magnitudeX = Magnitude(screenX), magnitudeY = Magnitude(screenY);
	const __m256i largestPosition = _mm256_max_epu32(_mm256_max_epu32(Magnitude(x), Magnitude(y)), Magnitude(z));
	const __m256i largestScreen = _mm256_max_epu32(magnitudeX, magnitudeY);
	const __m256i largestResult = _mm256_max_epu32(_mm256_max_epu32(_mm256_max_epu32(Magnitude(normalX), Magnitude(normalY)), Magnitude(normalZ)),
		_mm256_max_epu32(largestScreen, Magnitude(screenZ)));
	const __m256i magnitudeW = Magnitude(w);
	__m256i unusual = _mm256_cmpgt_epi32(largestPosition, _mm256_set1_epi32((int)((127u + 40u) << 23) - 1));
	unusual = _mm256_or_si256(unusual, _mm256_cmpgt_epi32(largestResult, _mm256_set1_epi32((int)(254u << 23) - 1)));
	unusual = _mm256_or_si256(unusual, _mm256_cmpgt_epi32(_mm256_set1_epi32((int)(2u << 23)), magnitudeW));
	unusual = _mm256_or_si256(unusual, _mm256_cmpgt_epi32(magnitudeW, _mm256_set1_epi32((int)(251u << 23) - 1)));
	if (!_mm256_testz_si256(unusual, unusual))
	{
		return false;
	}
	// Fixed point with 3 fraction bits, snapped to the sample grid, packed beside the w bit.
	const __m256i snappedX = _mm256_and_si256(ToFixed3(screenX), v.snapMask);
	const __m256i snappedY = _mm256_and_si256(ToFixed3(screenY), v.snapMask);
	__m256i packed = _mm256_and_si256(_mm256_castps_si256(_mm256_cmp_ps(w, zero, _CMP_GT_OQ)), _mm256_set1_epi32((int)SignBit));
	packed = _mm256_or_si256(packed, _mm256_slli_epi32(_mm256_and_si256(snappedX, _mm256_set1_epi32(0x7FFF)), 16));
	packed = _mm256_or_si256(packed, _mm256_and_si256(snappedY, _mm256_set1_epi32(0xFFFF)));
	__m256i code = CodeWhereGreater(v.depthLow, screenZ, CodeNear);
	code = _mm256_or_si256(code, CodeWhereGreater(v.boxLeft, screenX, CodeLeft));
	code = _mm256_or_si256(code, CodeWhereGreater(v.boxTop, screenY, CodeTop));
	code = _mm256_or_si256(code, CodeWhereGreater(screenX, v.boxRight, CodeRight));
	code = _mm256_or_si256(code, CodeWhereGreater(screenY, v.boxBottom, CodeBottom));
	code = _mm256_or_si256(code, CodeWhereGreater(screenZ, v.depthHigh, CodeFar));
	const __m256i big = _mm256_cmpgt_epi32(largestScreen, _mm256_set1_epi32((int)BigCoordinateBits - 1));
	code = _mm256_or_si256(code, _mm256_and_si256(big, _mm256_set1_epi32((int)CodeBigCoordinate)));
	// back to one record a vertex
	const __m256 lowXY = _mm256_unpacklo_ps(screenX, screenY), highXY = _mm256_unpackhi_ps(screenX, screenY);
	const __m256 lowCP = _mm256_unpacklo_ps(_mm256_castsi256_ps(code), _mm256_castsi256_ps(packed));
	const __m256 highCP = _mm256_unpackhi_ps(_mm256_castsi256_ps(code), _mm256_castsi256_ps(packed));
	const __m256 out[4] = {_mm256_shuffle_ps(lowXY, lowCP, 0x44), _mm256_shuffle_ps(lowXY, lowCP, 0xEE), _mm256_shuffle_ps(highXY, highCP, 0x44),
		_mm256_shuffle_ps(highXY, highCP, 0xEE)};
	for (uint32_t i = 0; i < 4u; i++)
	{
		Store128(&records[i], _mm_castps_si128(_mm256_castps256_ps128(out[i])));
		Store128(&records[i + 4u], _mm_castps_si128(_mm256_extractf128_ps(out[i], 1)));
	}
	return true;
}

// Byte shuffles for closing the index list up, for each position 0..15 inside a 16-byte
// quad: "moved" puts source byte i at position + i and zero below; "kept" selects the bytes
// below the position.
struct WriteOutTables
{
	alignas(16) uint8_t moved[16][16];
	alignas(16) uint8_t kept[16][16];

	WriteOutTables()
	{
		for (uint32_t position = 0; position < 16u; position++)
		{
			for (uint32_t i = 0; i < 16u; i++)
			{
				moved[position][i] = i < position ? 0x80u : (uint8_t)(i - position);
				kept[position][i] = i < position ? 0xFFu : 0u;
			}
		}
	}
};

const WriteOutTables s_writeOut;

// Twice the signed area of a triangle on screen, with the SPU reference arithmetic (MXCSR:
// host default): two separate products, then their difference.
uint32_t
ReferenceArea(const HostVertex &a, const HostVertex &b, const HostVertex &c)
{
	const u128 first = spu_fm(spu_fs(Splat(b.screenX), Splat(a.screenX)), spu_fs(Splat(c.screenY), Splat(a.screenY)));
	const u128 second = spu_fm(spu_fs(Splat(b.screenY), Splat(a.screenY)), spu_fs(Splat(c.screenX), Splat(a.screenX)));
	return spu_fs(first, second)._u32[0];
}

// A record read from the local store (for an index beyond the records of this call).
HostVertex
LoadRecord(const uint8_t *localStore, uint32_t address)
{
	HostVertex record;
	record.screenX = ReadBe32(localStore + address);
	record.screenY = ReadBe32(localStore + address + 4);
	record.code = (ReadBe32(localStore + address + 8) & CodeMask) | BigCoordinateFlag(record.screenX, record.screenY);
	record.packed = ReadBe32(localStore + address + 12);
	return record;
}

} // namespace

// See mnc_edge_cull_native.h.
void
EdgeCull_SetReferenceOnly(bool referenceOnly)
{
	s_referenceOnly = referenceOnly;
}

// See mnc_edge_cull_native.h.
EdgeCullStats
EdgeCull_GetStats()
{
	return t_stats;
}

// mnc: job 0x91DB LS 0x83E0. See mnc_edge_cull_native.h and the top of this file.
bool
EdgeCull_Run(uint8_t *localStore, const EdgeCullCall &call, uint32_t *visibleIndexCount)
{
	const uint32_t contextAddress = call.argument[0];
	const uint32_t mode = call.argument[1];
	// --- what this code does not take on -------------------------------------------------
	if (mode < 1u || mode > 3u || call.argument[2] != 0u)
	{
		return false;
	}
	if ((contextAddress & 15u) || contextAddress > LocalStoreBytes - CtxBytes)
	{
		return false;
	}
	uint8_t *context = localStore + contextAddress;
	const uint32_t flags = context[CtxFlags];
	const uint32_t vertexCount = ReadBe16(context + CtxVertexCount);
	const uint32_t roundedVertexCount = (vertexCount + 7u) & ~7u; // the job works in groups and rounds up to 8
	const uint32_t triangleCount = ReadBe16(context + CtxIndexCount) / 3u;
	const uint32_t indexBytes = 6u * triangleCount;
	const uint32_t roundedIndexBytes = (indexBytes + 15u) & ~15u;
	const uint32_t indexBuffer = ReadBe32(context + CtxIndexBuffer);
	const uint32_t positions = ReadBe32(context + CtxPositions);
	const bool inPlace = (flags & 0x10u) != 0;
	const uint32_t recordArray = inPlace ? positions : ReadBe32(context + CtxTableSlots + 4u * (flags & 15u));
	if (context[CtxSampleFlavor] == 5u || vertexCount == 0u || triangleCount == 0u)
	{
		return false;
	}
	const uint32_t vertexBytes = 16u * roundedVertexCount;
	if (((indexBuffer | positions | recordArray) & 15u) || indexBuffer > LocalStoreBytes - roundedIndexBytes ||
		positions > LocalStoreBytes - vertexBytes || recordArray > LocalStoreBytes - vertexBytes)
	{
		return false;
	}
	// The records must not land on the positions still to be read, nor on the index list.
	if (!inPlace && recordArray < positions + vertexBytes && positions < recordArray + vertexBytes)
	{
		return false;
	}
	if (recordArray < indexBuffer + roundedIndexBytes && indexBuffer < recordArray + vertexBytes)
	{
		return false;
	}

	const uint32_t callerMxcsr = _mm_getcsr();
	_mm_setcsr(MxcsrDefault);
	CullConstants constants;
	const bool fastVertexes = ReadConstants(context, constants) && !s_referenceOnly;
	const VertexVectors vectors(constants);
	uint64_t referenceVertexGroups = 0, referenceTriangles = 0;

	// --- vertex stage --------------------------------------------------------------------
	if (t_vertices.size() < roundedVertexCount)
	{
		t_vertices.resize(roundedVertexCount);
	}
	HostVertex *vertices = t_vertices.data();
	const uint8_t *source = localStore + positions;
	uint8_t *destination = localStore + recordArray;
	// The record as the job stores it: big endian, our flag bit taken out of the code word.
	const __m256i codeOnly = _mm256_setr_epi32(-1, -1, (int)CodeMask, -1, -1, -1, (int)CodeMask, -1);
	const __m256i byteSwap = _mm256_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12, 3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
	_mm_setcsr(MxcsrSpu);
	for (uint32_t first = 0; first < roundedVertexCount; first += 8u)
	{
		HostVertex *records = vertices + first;
		if (!fastVertexes || !FastVertexGroup(source + 16u * first, vectors, records))
		{
			// All eight positions are read before a record is stored: the records may go where
			// the positions are.
			uint32_t xyz[8][3];
			for (uint32_t i = 0; i < 8u; i++)
			{
				const uint8_t *position = source + 16u * (first + i);
				xyz[i][0] = ReadBe32(position);
				xyz[i][1] = ReadBe32(position + 4);
				xyz[i][2] = ReadBe32(position + 8);
			}
			_mm_setcsr(MxcsrDefault);
			ReferenceVertexGroup(xyz, constants, records);
			ReferenceVertexGroup(xyz + 4, constants, records + 4);
			_mm_setcsr(MxcsrSpu);
			referenceVertexGroups += 2u;
		}
		for (uint32_t pair = 0; pair < 4u; pair++)
		{
			const __m256i two = _mm256_and_si256(Load256(records + 2u * pair), codeOnly);
			Store256(destination + 16u * first + 32u * pair, _mm256_shuffle_epi8(two, byteSwap));
		}
	}

	// --- triangle stage: which triangles go -----------------------------------------------
	// Facing test: mode 2 and mode 3 drop opposite faces; winding classes 0 and 2 swap them.
	const bool facingTest = mode != 1u;
	const uint32_t windingClass = context[CtxWindingClass] >> 4;
	const uint32_t areaFlip = (mode == 3u ? SignBit : 0u) ^ ((windingClass == 0u || windingClass == 2u) ? SignBit : 0u);
	if (t_rejected.size() < triangleCount)
	{
		t_rejected.resize(triangleCount);
	}
	if (t_indexCopy.size() < indexBytes + 16u)
	{
		t_indexCopy.resize(indexBytes + 16u); // the loops below read 8 bytes at a 6-byte triple
	}
	uint8_t *rejected = t_rejected.data();
	uint8_t *indexCopy = t_indexCopy.data();
	uint8_t *indexes = localStore + indexBuffer;
	memcpy(indexCopy, indexes, indexBytes);
	// The job shifts the twelve indexes of four triangles into address words; three of the
	// twelve positions keep only 12 bits. Indexes below 4096 never notice.
	static const uint32_t firstIndexMask[4] = {0xFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu};
	static const uint32_t thirdIndexMask[4] = {0xFFFu, 0xFFFFu, 0xFFFu, 0xFFFFu};
	for (uint32_t triangle = 0; triangle < triangleCount; triangle++)
	{
		uint64_t triple;
		memcpy(&triple, indexCopy + 6u * triangle, 8);
		triple = __builtin_bswap64(triple);
		const uint32_t index[3] = {(uint32_t)(triple >> 48) & firstIndexMask[triangle & 3u], (uint32_t)(triple >> 32) & 0xFFFFu,
			(uint32_t)(triple >> 16) & thirdIndexMask[triangle & 3u]};
		const HostVertex *corner[3] = {vertices + index[0], vertices + index[1], vertices + index[2]};
		HostVertex outside[3];
		if (__builtin_expect(index[0] >= roundedVertexCount || index[1] >= roundedVertexCount || index[2] >= roundedVertexCount, 0))
		{
			// An index past this mesh: the job reads whatever record-sized memory it names.
			for (uint32_t i = 0; i < 3u; i++)
			{
				if (index[i] >= roundedVertexCount)
				{
					outside[i] = LoadRecord(localStore, (recordArray + 16u * index[i]) & LocalStoreQuadMask);
					corner[i] = &outside[i];
				}
			}
		}
		const HostVertex &a = *corner[0], &b = *corner[1], &c = *corner[2];
		const uint32_t anyCode = a.code | b.code | c.code;
		uint32_t area;
		if (__builtin_expect(s_referenceOnly || (anyCode & CodeBigCoordinate), 0))
		{
			_mm_setcsr(MxcsrDefault);
			area = ReferenceArea(a, b, c);
			_mm_setcsr(MxcsrSpu);
			referenceTriangles++;
		}
		else
		{
			// (bx - ax) * (cy - ay) - (by - ay) * (cx - ax), each step cut toward zero
			const __m128 ax = _mm_castsi128_ps(_mm_cvtsi32_si128((int)a.screenX)), ay = _mm_castsi128_ps(_mm_cvtsi32_si128((int)a.screenY));
			const __m128 bx = _mm_castsi128_ps(_mm_cvtsi32_si128((int)b.screenX)), by = _mm_castsi128_ps(_mm_cvtsi32_si128((int)b.screenY));
			const __m128 cx = _mm_castsi128_ps(_mm_cvtsi32_si128((int)c.screenX)), cy = _mm_castsi128_ps(_mm_cvtsi32_si128((int)c.screenY));
			const __m128 first = _mm_mul_ss(_mm_sub_ss(bx, ax), _mm_sub_ss(cy, ay));
			const __m128 second = _mm_mul_ss(_mm_sub_ss(by, ay), _mm_sub_ss(cx, ax));
			area = (uint32_t)_mm_cvtsi128_si32(_mm_castps_si128(_mm_sub_ss(first, second)));
		}
		const bool noArea = (area & ExponentMask) == 0u;
		// No pixel centre can be inside when all three corners share the snapped x (the w bit
		// compared along with it) or the snapped y.
		const uint32_t differing = (a.packed ^ b.packed) | (b.packed ^ c.packed);
		const bool noPixel = (differing >> 16) == 0u || (differing & 0xFFFFu) == 0u;
		const bool allOutside = (a.code & b.code & c.code & CodeMask) != 0u;
		// Facing only counts when the whole triangle is in front of the eye and of the near side.
		const uint32_t facingArea = area ^ areaFlip;
		const bool allInFront = (a.packed & b.packed & c.packed & SignBit) != 0u && (anyCode & CodeNear) == 0u;
		const bool facesAway = facingTest && allInFront && (facingArea & SignBit) == 0u && (facingArea & ExponentMask) != 0u;
		rejected[triangle] = (noArea || noPixel || allOutside || facesAway) ? 1u : 0u;
	}
	_mm_setcsr(callerMxcsr);

	// --- triangle stage: closing the index list up ----------------------------------------
	// The job writes it four triangles at a time through a 32-byte window (the kept triples of
	// the group, then zero bytes) laid over the output position in three 16-byte stores, the
	// second and third only while they stay inside the rounded list. Bytes behind the kept
	// triangles therefore end up as zeros or as a repeat of window bytes, and the job's index
	// output sends a few of them on; they are reproduced as written. Two windows of zeros come
	// first, a leftover of the job's loop pipeline.
	uint32_t outputBytes = 0;
	const uint32_t groups = (triangleCount + 3u) >> 2;
	alignas(16) uint8_t window[64];
	const __m128i zeros = _mm_setzero_si128();
	for (uint32_t i = 0; i < 64u; i += 16u)
	{
		Store128(window + i, zeros);
	}
	for (uint32_t pass = 0; pass < groups + 2u; pass++)
	{
		uint32_t kept = 0;
		if (pass >= 2u)
		{
			const uint32_t firstTriangle = 4u * (pass - 2u);
			const uint32_t endTriangle = firstTriangle + 4u < triangleCount ? firstTriangle + 4u : triangleCount;
			// Every triple is copied to where the next kept one goes, and stays only if kept.
			for (uint32_t triangle = firstTriangle; triangle < endTriangle; triangle++)
			{
				memcpy(window + 6u * kept, indexCopy + 6u * triangle, 8);
				kept += rejected[triangle] ^ 1u;
			}
			Store128(window + 6u * kept, zeros);
			Store128(window + 6u * kept + 16u, zeros);
		}
		// "within" bytes of the quad at the output position are already final.
		const uint32_t within = outputBytes & 15u;
		const __m128i moved = Load128(s_writeOut.moved[within]);
		const __m128i keptBytes = Load128(s_writeOut.kept[within]);
		uint8_t *target = indexes + (outputBytes - within);
		const uint32_t quad = outputBytes - within;
		Store128(target, _mm_or_si128(_mm_and_si128(Load128(target), keptBytes),
							 _mm_shuffle_epi8(Load128(window), moved)));
		if (quad + 32u <= roundedIndexBytes)
		{
			Store128(target + 16, Load128(window + 16u - within));
		}
		if (quad + 48u <= roundedIndexBytes)
		{
			// the end of the window, then its second half once more
			Store128(target + 32, _mm_or_si128(_mm_and_si128(Load128(window + 32u - within), keptBytes),
									  _mm_shuffle_epi8(Load128(window + 16), moved)));
		}
		outputBytes += 6u * kept;
	}

	// --- results ---------------------------------------------------------------------------
	const uint32_t visibleIndexes = outputBytes / 2u;
	WriteBe32(context + CtxVisibleCount, visibleIndexes);
	if (!inPlace)
	{
		WriteBe32(context + CtxFreePointer, (indexBuffer + outputBytes + 15u) & ~15u);
	}
	t_stats.vertexGroups += roundedVertexCount / 4u;
	t_stats.referenceVertexGroups += referenceVertexGroups;
	t_stats.triangles += triangleCount;
	t_stats.referenceTriangles += referenceTriangles;
	*visibleIndexCount = visibleIndexes;
	return true;
}
