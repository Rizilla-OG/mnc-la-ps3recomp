// mnc: the SPU's way to divide and to take a square root, for native versions of code in SPU programs.
//
// The SPU has neither. It has an estimate of 1/x and of 1/sqrt(x) from a small table (frest, frsqest) with a step
// between the entries (fi), and the game's compiler improves that once with multiplications. The last bits of the
// result depend on the table, so for the same bits as the translated code we go the same way. The tables are the
// runtime's (spu_helpers.h).
//
// All of it wants the thread in the SPU's single precision mode (spu_float_rz_enter) and numbers of ordinary
// size. Needs FMA3.

#ifndef MNC_SPU_MATH_H
#define MNC_SPU_MATH_H

#include <spu_helpers.h>

#include <bit>
#include <cstdint>

namespace SpuMath
{

constexpr uint32_t FractionBits = 23;
constexpr uint32_t FractionMask = (1U << FractionBits) - 1;
constexpr uint32_t ExponentMask = 0xFF;

// The exponent field of a float.
inline uint32_t
Exponent(const float value)
{
	return (std::bit_cast<uint32_t>(value) >> FractionBits) & ExponentMask;
}

// The SPU's fi: goes on from an entry of a table towards the next one, by the low 19 bits of x. In an entry,
// bits 10 to 22 are its start and bits 0 to 9 the slope.
inline float
Interpolate(const float x, const uint32_t entry, const uint32_t exponent)
{
	const uint32_t start = (entry & 0x7FFC00) << 9;
	const uint32_t fall = (entry & 0x3FF) * (std::bit_cast<uint32_t>(x) & 0x7FFFF);
	const uint32_t aboveOne = start >= fall ? 1 : 0; // the result, 1.0 + start - fall, is 1 or more
	const uint32_t fraction = ((start - fall) >> (8 + aboveOne)) & FractionMask;
	return std::bit_cast<float>(((exponent - 1 + aboveOne) << FractionBits) | fraction);
}

// Whether Divide can take this divisor: above 0, and 1/x is an ordinary number.
inline bool
IsDivisor(const float value)
{
	return value > 0.0f && Exponent(value) - 1 < 250;
}

// dividend / divisor as the game divides: an estimate of 1 / divisor and one step of improvement. For a divisor that
// IsDivisor takes.
inline float
Divide(const float dividend, const float divisor)
{
	const uint32_t entry = spu_frest_fraction_lut[(std::bit_cast<uint32_t>(divisor) >> 18) & 0x1F];
	const float inverse = Interpolate(divisor, entry, 253 - Exponent(divisor));
	const float quotient = dividend * inverse;
	return __builtin_fmaf(__builtin_fmaf(-quotient, divisor, dividend), inverse, quotient);
}

// 1 / divisor, where the game needs the inverse itself. For a divisor that IsDivisor takes.
inline float
Inverse(const float divisor)
{
	const uint32_t entry = spu_frest_fraction_lut[(std::bit_cast<uint32_t>(divisor) >> 18) & 0x1F];
	const float inverse = Interpolate(divisor, entry, 253 - Exponent(divisor));
	return __builtin_fmaf(inverse, __builtin_fmaf(-inverse, divisor, 1.0f), inverse);
}

// Of a number above 0.
inline float
SquareRoot(const float value)
{
	constexpr float JustAboveOne = 0x1.000002p0f;
	const uint32_t entry = spu_frsqest_fraction_lut[(std::bit_cast<uint32_t>(value) >> 18) & 0x3F];
	const float inverse = Interpolate(value, entry, 190 - (Exponent(value) + 1) / 2);
	const float root = inverse * value;
	return __builtin_fmaf(__builtin_fmaf(-inverse, root, JustAboveOne), root * 0.5f, root);
}

// Of 0 or a number above it. The estimate for 0 is no ordinary number, and the SPU's result is 0.
inline float
SquareRootOrZero(const float value)
{
	return value == 0.0f ? 0.0f : SquareRoot(value);
}

// 1 / sqrt(value) of a number above 0, for the length of a vector.
inline float
InverseSquareRoot(const float value)
{
	const uint32_t entry = spu_frsqest_fraction_lut[(std::bit_cast<uint32_t>(value) >> 18) & 0x3F];
	const float inverse = Interpolate(value, entry, 190 - (Exponent(value) + 1) / 2);
	return __builtin_fmaf(__builtin_fmaf(-value, inverse * inverse, 1.0f), inverse * 0.5f, inverse);
}

} // namespace SpuMath

#endif // MNC_SPU_MATH_H
