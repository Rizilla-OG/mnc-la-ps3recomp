/*
ppu_vector_ops.h: PS3 vector instructions and floating point arithmetic in few PC instructions,
for the functions that tools/ppu_registers has converted. Only that code includes it.

ps3recomp's translator spells these instructions out, byte by byte or word by word, which the
compiler does not turn back into the one or two instructions they are on a PC. Each function here
gives the same result, bit for bit.

A vector register holds its 16 bytes in the PS3's order: byte 0 is the first in memory and the
most significant one. Moving bytes around therefore needs no swapping, arithmetic does.

The destination may be one of the sources: everything is read before anything is written.
*/

#pragma once

#include <immintrin.h> // needs SSE4.1, and is at its best with AVX2 and FMA
#include <cmath>
#include <cstdint>

// Always inlined: a register whose address goes to a real call has to live in memory.
#define VEC_INLINE static inline __attribute__((always_inline))

// The translator's own versions, at the top of every translated file: for a result that is not a number.
static inline double ppu_fp_bin(double a, double b, double r);
static inline double ppu_fmadd_core(double a, double c, double b, int neg_b, int neg_res);

VEC_INLINE __m128i
Vec_Get(const void *from)
{
	return _mm_loadu_si128(static_cast<const __m128i *>(from));
}

VEC_INLINE void
Vec_Put(void *to, __m128i value)
{
	_mm_storeu_si128(static_cast<__m128i *>(to), value);
}

// The byte numbers 0 to 15.
VEC_INLINE __m128i
Vec_Iota()
{
	return _mm_setr_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
}

/*
Vec_Permute

vperm: each byte of `control` picks, with its low five bits, one of the 32 bytes of `first` and `second`.
*/
VEC_INLINE void
Vec_Permute(void *to, const void *first, const void *second, const void *control)
{
	const __m128i pick = _mm_and_si128(Vec_Get(control), _mm_set1_epi8(0x1F));
	const __m128i fromFirst = _mm_shuffle_epi8(Vec_Get(first), pick); // looks at the low four bits
	if (first == second)
	{
		Vec_Put(to, fromFirst);
		return;
	}
	const __m128i fromSecond = _mm_shuffle_epi8(Vec_Get(second), pick);
	Vec_Put(to, _mm_blendv_epi8(fromFirst, fromSecond, _mm_cmpgt_epi8(pick, _mm_set1_epi8(15))));
}

/*
Vec_ShiftBytes

vsldoi: 16 of the 32 bytes of `first` and `second`, from byte COUNT on.
*/
template <int COUNT>
VEC_INLINE void
Vec_ShiftBytesBy(void *to, const void *first, const void *second)
{
	Vec_Put(to, _mm_alignr_epi8(Vec_Get(second), Vec_Get(first), COUNT));
}
#define Vec_ShiftBytes(to, first, second, count) Vec_ShiftBytesBy<(count)>(to, first, second)

/*
Vec_SplatWord

vspltw: word WORD of `from`, four times.
*/
template <int WORD>
VEC_INLINE void
Vec_SplatWordOf(void *to, const void *from)
{
	Vec_Put(to, _mm_shuffle_epi32(Vec_Get(from), WORD * 0x55));
}
#define Vec_SplatWord(to, from, word) Vec_SplatWordOf<(word)>(to, from)

// vmrghw: words 0 and 1 of both, in turn.
VEC_INLINE void
Vec_MergeHighWords(void *to, const void *first, const void *second)
{
	Vec_Put(to, _mm_unpacklo_epi32(Vec_Get(first), Vec_Get(second)));
}

// vmrglw: words 2 and 3 of both, in turn.
VEC_INLINE void
Vec_MergeLowWords(void *to, const void *first, const void *second)
{
	Vec_Put(to, _mm_unpackhi_epi32(Vec_Get(first), Vec_Get(second)));
}

// vor
VEC_INLINE void
Vec_Or(void *to, const void *first, const void *second)
{
	Vec_Put(to, _mm_or_si128(Vec_Get(first), Vec_Get(second)));
}

// vxor
VEC_INLINE void
Vec_Xor(void *to, const void *first, const void *second)
{
	Vec_Put(to, _mm_xor_si128(Vec_Get(first), Vec_Get(second)));
}

// vand
VEC_INLINE void
Vec_And(void *to, const void *first, const void *second)
{
	Vec_Put(to, _mm_and_si128(Vec_Get(first), Vec_Get(second)));
}

// vandc: `first` without the bits of `second`
VEC_INLINE void
Vec_AndNot(void *to, const void *first, const void *second)
{
	Vec_Put(to, _mm_andnot_si128(Vec_Get(second), Vec_Get(first)));
}

// vsel: the bits of `second` where `mask` has ones, of `first` where it has zeros
VEC_INLINE void
Vec_Select(void *to, const void *first, const void *second, const void *mask)
{
	const __m128i bits = Vec_Get(mask);
	Vec_Put(to, _mm_or_si128(_mm_andnot_si128(bits, Vec_Get(first)), _mm_and_si128(bits, Vec_Get(second))));
}

// The four words in the PC's byte order, or back in the PS3's.
VEC_INLINE __m128i
Vec_SwapWords(__m128i value)
{
	return _mm_shuffle_epi8(value, _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12));
}

// vadduwm
VEC_INLINE void
Vec_AddWords(void *to, const void *first, const void *second)
{
	Vec_Put(to, Vec_SwapWords(_mm_add_epi32(Vec_SwapWords(Vec_Get(first)), Vec_SwapWords(Vec_Get(second)))));
}

// vsubuwm
VEC_INLINE void
Vec_SubtractWords(void *to, const void *first, const void *second)
{
	Vec_Put(to, Vec_SwapWords(_mm_sub_epi32(Vec_SwapWords(Vec_Get(first)), Vec_SwapWords(Vec_Get(second)))));
}

// vspltisw and its relatives: a small number in all four words
VEC_INLINE void
Vec_SplatSigned(void *to, int32_t value)
{
	Vec_Put(to, Vec_SwapWords(_mm_set1_epi32(value)));
}

/*
Vec_Block

The 16 bytes of guest memory that `address` lies in. `memory` is where guest address 0 is. An aligned
load of 16 bytes is one access on every CPU with AVX, as it is on the PS3.
*/
VEC_INLINE __m128i *
Vec_Block(uint8_t *memory, uint64_t address)
{
	return reinterpret_cast<__m128i *>(memory + (static_cast<uint32_t>(address) & ~15u));
}

// lvx
VEC_INLINE void
Vec_Load(void *to, uint8_t *memory, uint64_t address)
{
	Vec_Put(to, _mm_load_si128(Vec_Block(memory, address)));
}

// stvx
VEC_INLINE void
Vec_Store(uint8_t *memory, uint64_t address, const void *from)
{
	_mm_store_si128(Vec_Block(memory, address), Vec_Get(from));
}

/*
Vec_LoadLeft

lvlx: the bytes from `address` to the end of its 16 byte block, then zeros. Byte i comes from place
i + shift of the block. The shuffle gives zero for a number with the top bit set, and adding 0x70
sets that from 16 on.
*/
VEC_INLINE void
Vec_LoadLeft(void *to, uint8_t *memory, uint64_t address)
{
	const char shift = static_cast<char>(address & 15);
	const __m128i pick = _mm_add_epi8(Vec_Iota(), _mm_set1_epi8(static_cast<char>(shift + 0x70)));
	Vec_Put(to, _mm_shuffle_epi8(_mm_load_si128(Vec_Block(memory, address)), pick));
}

/*
Vec_LoadRight

lvrx: zeros, then the bytes from the start of the block up to `address`, so that lvlx at one address and
lvrx 16 bytes on make one unaligned load. Place i + shift - 16 is negative for the zeros.
*/
VEC_INLINE void
Vec_LoadRight(void *to, uint8_t *memory, uint64_t address)
{
	const int shift = static_cast<int>(address & 15);
	const __m128i pick = _mm_add_epi8(Vec_Iota(), _mm_set1_epi8(static_cast<char>(shift - 16)));
	Vec_Put(to, _mm_shuffle_epi8(_mm_load_si128(Vec_Block(memory, address)), pick));
}

// lvsl: the control for Vec_Permute that shifts left by the low four bits of an address
VEC_INLINE void
Vec_ShiftLeftControl(void *to, uint64_t address)
{
	Vec_Put(to, _mm_add_epi8(Vec_Iota(), _mm_set1_epi8(static_cast<char>(address & 15))));
}

/*
Floating point on four lanes. The functions of ppu_vmx.h are the reference, and still do the rare
case: VSCR[NJ], which makes the PS3 take tiny numbers for zero. The game never sets that flag, so one
look at it is all it costs here. They work on copies, because they are real calls.

A NaN among the operands is not rare: the game's three-part vectors often have one in the fourth lane.
Those lane by lane calls were 5 % of its main thread, so Vec_ChooseNaNs does it four lanes at once.
*/

// The four lanes as the PC's floats.
VEC_INLINE __m128
Vec_GetFloats(const void *from)
{
	return _mm_castsi128_ps(Vec_SwapWords(Vec_Get(from)));
}

VEC_INLINE void
Vec_PutFloats(void *to, __m128 value)
{
	Vec_Put(to, Vec_SwapWords(_mm_castps_si128(value)));
}

VEC_INLINE bool
Vec_FlushesTiny(uint32_t vscr)
{
	return __builtin_expect((vscr & VMX_NJ) != 0, 0);
}

VEC_INLINE bool
Vec_AnyNaN(__m128 value)
{
	return __builtin_expect(_mm_movemask_ps(_mm_cmpunord_ps(value, value)) != 0, 0);
}

// NaNs become the PS3's default one, positive and without a payload.
VEC_INLINE __m128
Vec_DefaultNaNs(__m128 value)
{
	return _mm_blendv_ps(value, _mm_castsi128_ps(_mm_set1_epi32(0x7FC00000)), _mm_cmpunord_ps(value, value));
}

/*
Vec_ChooseNaNs

The NaNs of an operation on two vectors, as the PS3 has them: `first`'s own, made quiet, before
`second`'s, and the default one where neither is a NaN but the result is. The other lanes stay. A call,
to keep the converted functions short, but one that passes everything in registers.
*/
__attribute__((noinline)) static __m128
Vec_ChooseNaNs(__m128 result, __m128 first, __m128 second)
{
	const __m128 quiet = _mm_castsi128_ps(_mm_set1_epi32(0x7FC00000));
	__m128 chosen = Vec_DefaultNaNs(result);
	chosen = _mm_blendv_ps(chosen, _mm_or_ps(second, quiet), _mm_cmpunord_ps(second, second));
	return _mm_blendv_ps(chosen, _mm_or_ps(first, quiet), _mm_cmpunord_ps(first, first));
}

/*
Vec_ByReference

Runs a function of ppu_vmx.h on copies of the operands, all given in the PS3's byte order.
*/
template <typename Operation, typename... Rest>
__attribute__((cold, noinline)) static __m128i
Vec_ByReference(Operation operation, __m128i first, __m128i second, Rest... rest)
{
	__m128i result;
	operation(&result, &first, &second, rest...);
	return result;
}

template <typename Operation, typename... Rest>
__attribute__((cold, noinline)) static __m128i
Vec_ByReference3(Operation operation, __m128i first, __m128i second, __m128i third, Rest... rest)
{
	__m128i result;
	operation(&result, &first, &second, &third, rest...);
	return result;
}

template <typename Operation, typename... Rest>
__attribute__((noinline)) static __m128i
Vec_ByReference1(Operation operation, __m128i from, Rest... rest)
{
	__m128i result;
	operation(&result, &from, rest...);
	return result;
}

// vaddfp
VEC_INLINE void
Vec_Add(void *to, const void *first, const void *second, uint32_t vscr)
{
	const __m128 a = Vec_GetFloats(first), b = Vec_GetFloats(second);
	const __m128 sum = _mm_add_ps(a, b);
	if (Vec_FlushesTiny(vscr))
		Vec_Put(to, Vec_ByReference(vmx_vaddfp, Vec_Get(first), Vec_Get(second), vscr));
	else
		Vec_PutFloats(to, Vec_AnyNaN(sum) ? Vec_ChooseNaNs(sum, a, b) : sum);
}

// vsubfp
VEC_INLINE void
Vec_Subtract(void *to, const void *first, const void *second, uint32_t vscr)
{
	const __m128 a = Vec_GetFloats(first), b = Vec_GetFloats(second);
	const __m128 difference = _mm_sub_ps(a, b);
	if (Vec_FlushesTiny(vscr))
		Vec_Put(to, Vec_ByReference(vmx_vsubfp, Vec_Get(first), Vec_Get(second), vscr));
	else
		Vec_PutFloats(to, Vec_AnyNaN(difference) ? Vec_ChooseNaNs(difference, a, b) : difference);
}

#if defined(__FMA__)
// vmaddfp: first * third + second in one rounding
VEC_INLINE void
Vec_MultiplyAdd(void *to, const void *first, const void *second, const void *third, uint32_t vscr)
{
	if (Vec_FlushesTiny(vscr))
		Vec_Put(to, Vec_ByReference3(vmx_vmaddfp, Vec_Get(first), Vec_Get(second), Vec_Get(third), vscr));
	else
		Vec_PutFloats(to, Vec_DefaultNaNs(_mm_fmadd_ps(Vec_GetFloats(first), Vec_GetFloats(third), Vec_GetFloats(second))));
}

// vnmsubfp: -(first * third - second) in one rounding
VEC_INLINE void
Vec_NegativeMultiplySubtract(void *to, const void *first, const void *second, const void *third, uint32_t vscr)
{
	if (Vec_FlushesTiny(vscr))
	{
		Vec_Put(to, Vec_ByReference3(vmx_vnmsubfp, Vec_Get(first), Vec_Get(second), Vec_Get(third), vscr));
		return;
	}
	const __m128 difference = _mm_fmsub_ps(Vec_GetFloats(first), Vec_GetFloats(third), Vec_GetFloats(second));
	Vec_PutFloats(to, Vec_DefaultNaNs(_mm_xor_ps(difference, _mm_set1_ps(-0.0f))));
}
#define vmx_vmaddfp Vec_MultiplyAdd
#define vmx_vnmsubfp Vec_NegativeMultiplySubtract
#endif

/*
Vec_Maximum

vmaxfp. The PC's instruction gives its second operand when both are zero, whatever their signs, so
it is done both ways round: "and" then gives +0 if either is, and changes nothing else.
*/
VEC_INLINE void
Vec_Maximum(void *to, const void *first, const void *second, uint32_t vscr)
{
	const __m128 a = Vec_GetFloats(first), b = Vec_GetFloats(second);
	const __m128 greater = _mm_and_ps(_mm_max_ps(a, b), _mm_max_ps(b, a));
	if (Vec_FlushesTiny(vscr))
		Vec_Put(to, Vec_ByReference(vmx_vmaxfp, Vec_Get(first), Vec_Get(second), vscr));
	else
		Vec_PutFloats(to, Vec_AnyNaN(_mm_cmpunord_ps(a, b)) ? Vec_ChooseNaNs(greater, a, b) : greater);
}

// vminfp: the same with "or", which gives -0 if either is.
VEC_INLINE void
Vec_Minimum(void *to, const void *first, const void *second, uint32_t vscr)
{
	const __m128 a = Vec_GetFloats(first), b = Vec_GetFloats(second);
	const __m128 less = _mm_or_ps(_mm_min_ps(a, b), _mm_min_ps(b, a));
	if (Vec_FlushesTiny(vscr))
		Vec_Put(to, Vec_ByReference(vmx_vminfp, Vec_Get(first), Vec_Get(second), vscr));
	else
		Vec_PutFloats(to, Vec_AnyNaN(_mm_cmpunord_ps(a, b)) ? Vec_ChooseNaNs(less, a, b) : less);
}

// vrefp: 1 / x, exact where the PS3 estimates. A NaN comes out quiet, on the PC as on the PS3.
VEC_INLINE void
Vec_Reciprocal(void *to, const void *from, uint32_t vscr)
{
	if (Vec_FlushesTiny(vscr))
		Vec_Put(to, Vec_ByReference1(vmx_vrefp, Vec_Get(from), vscr));
	else
		Vec_PutFloats(to, _mm_div_ps(_mm_set1_ps(1.0f), Vec_GetFloats(from)));
}

// vrsqrtefp: 1 / square root of x. That of a negative number is a new NaN, left to the slow way.
VEC_INLINE void
Vec_ReciprocalRoot(void *to, const void *from, uint32_t vscr)
{
	const __m128 result = _mm_div_ps(_mm_set1_ps(1.0f), _mm_sqrt_ps(Vec_GetFloats(from)));
	if (Vec_FlushesTiny(vscr) || Vec_AnyNaN(result))
		Vec_Put(to, Vec_ByReference1(vmx_vrsqrtefp, Vec_Get(from), vscr));
	else
		Vec_PutFloats(to, result);
}

/*
Compares: all ones in a lane where it holds. The result is what the PS3 puts in condition field 6:
8 when it holds in all lanes, 2 when it holds in none.
*/
VEC_INLINE uint32_t
Vec_PutCompared(void *to, __m128i holds)
{
	Vec_Put(to, holds);
	const int lanes = _mm_movemask_ps(_mm_castsi128_ps(holds));
	return (lanes == 15 ? 8u : 0u) | (lanes == 0 ? 2u : 0u);
}

// vcmpeqfp
VEC_INLINE uint32_t
Vec_CompareEqual(void *to, const void *first, const void *second)
{
	return Vec_PutCompared(to, _mm_castps_si128(_mm_cmpeq_ps(Vec_GetFloats(first), Vec_GetFloats(second))));
}

// vcmpgefp
VEC_INLINE uint32_t
Vec_CompareGreaterEqual(void *to, const void *first, const void *second)
{
	return Vec_PutCompared(to, _mm_castps_si128(_mm_cmpge_ps(Vec_GetFloats(first), Vec_GetFloats(second))));
}

// vcmpgtfp
VEC_INLINE uint32_t
Vec_CompareGreater(void *to, const void *first, const void *second)
{
	return Vec_PutCompared(to, _mm_castps_si128(_mm_cmpgt_ps(Vec_GetFloats(first), Vec_GetFloats(second))));
}

// vcmpequw
VEC_INLINE uint32_t
Vec_CompareEqualWords(void *to, const void *first, const void *second)
{
	return Vec_PutCompared(to, _mm_cmpeq_epi32(Vec_Get(first), Vec_Get(second)));
}

// vcmpgtuw: the PC only compares signed numbers, so both are moved down by half the range
VEC_INLINE uint32_t
Vec_CompareGreaterWords(void *to, const void *first, const void *second)
{
	const __m128i half = _mm_set1_epi32(static_cast<int>(0x80000000u));
	const __m128i a = _mm_xor_si128(Vec_SwapWords(Vec_Get(first)), half);
	const __m128i b = _mm_xor_si128(Vec_SwapWords(Vec_Get(second)), half);
	return Vec_PutCompared(to, _mm_cmpgt_epi32(a, b));
}

// vcfsx: signed numbers to floats, divided by 2 to the power of `scale`
VEC_INLINE void
Vec_SignedToFloat(void *to, const void *from, unsigned int scale)
{
	const __m128 factor = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>((127 - (scale & 31)) << 23)));
	Vec_PutFloats(to, _mm_mul_ps(_mm_cvtepi32_ps(Vec_SwapWords(Vec_Get(from))), factor));
}

#if defined(__AVX2__)
// vslw: each word shifted left by the low five bits of its count
VEC_INLINE void
Vec_ShiftWordsLeft(void *to, const void *from, const void *counts)
{
	const __m128i count = _mm_and_si128(Vec_SwapWords(Vec_Get(counts)), _mm_set1_epi32(31));
	Vec_Put(to, Vec_SwapWords(_mm_sllv_epi32(Vec_SwapWords(Vec_Get(from)), count)));
}
#define vmx_vslw Vec_ShiftWordsLeft
#endif

// vupkhsh, vupklsh: four of the eight halfwords, from the first or the second half, as words
VEC_INLINE void
Vec_UnpackHalfwords(void *to, const void *from, int fromSecondHalf)
{
	__m128i halfwords = _mm_shuffle_epi8(Vec_Get(from), _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14));
	if (fromSecondHalf)
		halfwords = _mm_srli_si128(halfwords, 8);
	Vec_Put(to, Vec_SwapWords(_mm_cvtepi16_epi32(halfwords)));
}

#define vmx_vaddfp Vec_Add
#define vmx_vsubfp Vec_Subtract
#define vmx_vmaxfp Vec_Maximum
#define vmx_vminfp Vec_Minimum
#define vmx_vrefp Vec_Reciprocal
#define vmx_vrsqrtefp Vec_ReciprocalRoot
#define vmx_vcmpeqfp Vec_CompareEqual
#define vmx_vcmpgefp Vec_CompareGreaterEqual
#define vmx_vcmpgtfp Vec_CompareGreater
#define vmx_vcmpequw Vec_CompareEqualWords
#define vmx_vcmpgtuw Vec_CompareGreaterWords
#define vmx_vcfsx Vec_SignedToFloat
#define vmx_vupksh Vec_UnpackHalfwords

// Rare ones without a short form: only a copy of the register goes to the call.
#define vmx_vexptefp(to, from, vscr) Vec_Put(to, Vec_ByReference1(vmx_vexptefp, Vec_Get(from), vscr))
#define vmx_vlogefp(to, from, vscr) Vec_Put(to, Vec_ByReference1(vmx_vlogefp, Vec_Get(from), vscr))
#define vmx_vctuxs(to, from, scale, vscr) Vec_Put(to, Vec_ByReference1(vmx_vctuxs, Vec_Get(from), scale, vscr))
#define vmx_vctsxs(to, from, scale, vscr) Vec_Put(to, Vec_ByReference1(vmx_vctsxs, Vec_Get(from), scale, vscr))

/*
Arithmetic on doubles. The translator's versions look at every operand first, because the PS3 has
rules of its own for which NaN comes out. But a result is a NaN whenever an operand is one, so a
look at the result is enough, and the long way is only taken for a NaN.
*/
VEC_INLINE double
Fp_Add(double a, double b)
{
	const double result = a + b;
	return __builtin_expect(result != result, 0) ? ppu_fp_bin(a, b, result) : result;
}

VEC_INLINE double
Fp_Subtract(double a, double b)
{
	const double result = a - b;
	return __builtin_expect(result != result, 0) ? ppu_fp_bin(a, b, result) : result;
}

VEC_INLINE double
Fp_Multiply(double a, double b)
{
	const double result = a * b;
	return __builtin_expect(result != result, 0) ? ppu_fp_bin(a, b, result) : result;
}

VEC_INLINE double
Fp_Divide(double a, double b)
{
	const double result = a / b;
	return __builtin_expect(result != result, 0) ? ppu_fp_bin(a, b, result) : result;
}

/*
Fp_MultiplyAdd

a * c + b in one rounding, with b or the result negated on request.
*/
VEC_INLINE double
Fp_MultiplyAdd(double a, double c, double b, int negateB, int negateResult)
{
	const double result = fma(a, c, negateB ? -b : b);
	if (__builtin_expect(result != result, 0))
		return ppu_fmadd_core(a, c, b, negateB, negateResult);
	return negateResult ? -result : result;
}

#define ppu_fadd Fp_Add
#define ppu_fsub Fp_Subtract
#define ppu_fmul Fp_Multiply
#define ppu_fdiv Fp_Divide
#define ppu_fmadd_core Fp_MultiplyAdd
