// mnc: what the native parts of the rivals' planner share: the game's data, and how to compute as the SPU does.
//
// The planner is an SPU program (0xF8ED in mnc_spu_jobs.cmake). Native are the first look at the obstacles
// (mnc_driver_obstacles.cpp), the road along a rival's line (mnc_driver_road.cpp) and the speeds on it
// (mnc_driver_speeds.cpp). All their results are the SPU's bit for bit.
// When there is a number that the SPU treats in its own way, they leave everything as it was and let the translated
// code do it: Reader and ResultWatch notice that.

#ifndef MNC_DRIVER_PLAN_H
#define MNC_DRIVER_PLAN_H

#include "mnc_spu_values.h"

#include <bit>
#include <cstdint>
#include <cstdlib>

// ps3recomp's in-run comparison (libs/spurs/cellSpurs.c, SPURS_AB=line) flips this while a run is measured: nonzero =
// the translated code.
extern "C" volatile int g_spu_driver_line_off;

namespace DriverPlan
{

using namespace SpuValues;

// Whether to do the work natively (MNC_DRIVER_LINE, on unless set to 0).
inline bool
Enabled()
{
	static const bool enabled = []
	{
		const char *const setting = getenv("MNC_DRIVER_LINE");
		return setting == nullptr || atoi(setting) != 0;
	}();
	return enabled && g_spu_driver_line_off == 0;
}

// ---- the game's data -------------------------------------------------------------------------------------------

// The way from one way point to the next, in the plan. Meters, seconds and radians.
// mnc: guess, the names are from what the planner does with the numbers.
struct Piece
{
	float speed; // +0 at the end of the piece
	float limit; // +4 most speed at the end of the piece, below 0 = none
	float bendLimit; // +8 most speed for its bend, with the grip there is
	float tableLimit; // +12 most speed for its bend by the car's table alone
	float unload; // +16 how the road takes weight off the wheels, for the square of the speed
	float bend; // +20 1 / radius, with a sign
	float along; // +24 pull along the road, m/s^2
	float across; // +28 pull across it
	float grip; // +32 most the tires hold, m/s^2
	float length; // +36
	float climb; // +40 how steep it is, the upward part of its direction
	float height; // +44 of its end
	float secondCost; // +48 what a second on it costs
	float marginMark; // +52 below 0 = drive up to the limit, no margin
};
static_assert(sizeof(Piece) == 56);

// The plan, offsets in bytes.
constexpr uint32_t PlanPoints = 0; // ring of 64 way points, 16 bytes each
constexpr uint32_t PlanSurfaces = 0x410; // ring of 64 int32, the road surface under each point, times 2, + 1 = with a margin
constexpr uint32_t PlanPieces = 0x520;
constexpr uint32_t PlanPieceCount = 0x1390; // int32
constexpr uint32_t PlanFirstPiece = 0x1394; // int32, the one the car is on
constexpr uint32_t PlanCost = 0x1398; // float
constexpr uint32_t PlanTime = 0x139C; // float
constexpr uint32_t PlanLimits = 0x13B0; // ring of 64 int32, for each point which of the planner's limits holds, -1 = none
constexpr uint32_t PlanNextPoint = 0x14D0; // int32, the first point ahead of the car
constexpr uint32_t PlanPassagesDone = 0x14D8; // int32, all the passages measured in this run
constexpr uint32_t PlanPiecesDone = 0x14DC; // int32, all the pieces the forward pass has done in this run
constexpr uint32_t PlanBytes = 0x14F0;
constexpr uint32_t MostPieces = (PlanPieceCount - PlanPieces) / sizeof(Piece);

// The planner's own block, offsets in bytes. All floats but those marked.
constexpr uint32_t PlannerSurfaces = 0; // ring of 128 road surfaces, 176 bytes each
constexpr uint32_t PlannerSurfaceMarks = 0x5810; // ring of 128 bytes, bit 7 = it costs more beside the surface
constexpr uint32_t PlannerLimits = 0x58A0; // ring of 8 limits, 32 bytes each
constexpr uint32_t PlannerPlace = 0x6230; // x, y, z: where the car is
constexpr uint32_t PlannerDirection = 0x6240; // x, y, z: where it goes
constexpr uint32_t PlannerSpeed = 0x6290; // the car's speed now
constexpr uint32_t PlannerTopSpeed = 0x6294; // below 0 = none
constexpr uint32_t PlannerLongBoost = 0x62A0; // times the square of the seconds left
constexpr uint32_t PlannerLongBoostSeconds = 0x62A8;
constexpr uint32_t PlannerShortBoost = 0x62B0; // times the third power of the seconds left
constexpr uint32_t PlannerShortBoostSeconds = 0x62B8;
constexpr uint32_t PlannerGravity = 0x62BC;
constexpr uint32_t PlannerUnloadFactor = 0x62C0;
constexpr uint32_t PlannerMostPoints = 0x62C4; // int32, how far to look ahead, below 0 = to the end
constexpr uint32_t PlannerStepLength = 0x62D4; // meters of a full passage
constexpr uint32_t PlannerSteps = 0x62D8; // int32, pieces in each passage
constexpr uint32_t PlannerUnevenCost = 0x62DC; // for pieces of different lengths
constexpr uint32_t PlannerBesideCost = 0x62E0; // more for a second beside the surface
constexpr uint32_t PlannerSharpCost = 0x62E4; // for bends sharper than the car can turn
constexpr uint32_t PlannerBendSpeed = 0x630C; // times the speed from the car's table
constexpr uint32_t PlannerDriveShare = 0x6310; // of the grip, for speeding up
constexpr uint32_t PlannerBrakeShare = 0x6314; // of the grip, for braking
constexpr uint32_t PlannerBrakePower = 0x6318; // of the brakes
constexpr uint32_t PlannerLengthCost = 0x631C;
constexpr uint32_t PlannerMargin = 0x632C; // m/s below the limit
constexpr uint32_t PlannerBytes = 0x6330;

// The car, offsets in bytes. All floats.
constexpr uint32_t CarTopSpeed = 0x00;
constexpr uint32_t CarGripBend = 0x04; // 1 / radius from which the grip counts
constexpr uint32_t CarSharpestBend = 0x08; // 1 / radius
constexpr uint32_t CarGrip = 0x0C; // m/s^2
constexpr uint32_t CarBrakes = 0x10; // m/s^2
constexpr uint32_t CarDragStart = 0x14; // the drag is the fourth power of this
constexpr uint32_t CarDragSpeed = 0x18; // ... and this for each m/s
constexpr uint32_t CarDragBend = 0x1C; // ... and this for each m/s and 1 / radius
constexpr uint32_t CarSlightStep = 0x20; // entries of the table of slight bends for each 1 / radius
constexpr uint32_t CarSlightEnd = 0x24; // the bend the other table starts at
constexpr uint32_t CarSharpStep = 0x28;
constexpr uint32_t CarPullStep = 0x2C; // entries of the table for each m/s
constexpr uint32_t CarPull = 0x4C; // what the engine gives, m/s^2, by speed
constexpr float LastPull = 0x1.f86666p6f; // 126.1, the end of the table
constexpr uint32_t CarSharpBends = 0x1E4C; // 64 speeds by bend
constexpr uint32_t CarSlightBends = 0x1F4C; // 64 more
constexpr float LastBend = 0x1.f0ccccp5f; // 62.1, the end of both
constexpr uint32_t CarBytes = CarSlightBends + 64 * FloatBytes;

// Before a square root or a division; also the least speed. One step below 0.1f, as the game has it.
constexpr float Least = 0x1.999998p-4f;

// ---- numbers --------------------------------------------------------------------------------------------------

// One of the two numbers as it is, the SPU's way of comparing and selecting.
inline float
Lower(const float value, const float other)
{
	return value > other ? other : value;
}

// The same for the higher one.
inline float
AtLeast(const float value, const float least)
{
	return least > value ? least : value;
}

// a * b + c, rounded once
inline float
MultiplyAdd(const float a, const float b, const float c)
{
	return __builtin_fmaf(a, b, c);
}

// The SPU's zeros have no sign. A result of ours can be -0, and adding 0 takes that away.
inline float
WithoutSignOfZero(const float value)
{
	return value + 0.0f;
}

// Whether a block of the game's data starts at a whole vector, as all of them do, and lies in the local store in one piece.
inline bool
IsBlock(const uint32_t address, const uint32_t bytes)
{
	return (address & (VectorBytes - 1)) == 0 && Inside(address, bytes);
}

// Which of these are not the same number to us and to the SPU: infinities, NaNs and denormals.
inline __m256i
FindOdd(const __m256i values)
{
	const __m256i magnitude = _mm256_and_si256(values, _mm256_set1_epi32(0x7FFFFFFF));
	const __m256i large = _mm256_cmpgt_epi32(magnitude, _mm256_set1_epi32(0x7F7FFFFF));
	const __m256i small = _mm256_and_si256(_mm256_cmpgt_epi32(magnitude, _mm256_setzero_si256()),
		_mm256_cmpgt_epi32(_mm256_set1_epi32(0x00800000), magnitude));
	return _mm256_or_si256(large, small);
}

// Reads single floats and remembers whether one was odd.
class Reader
{
  public:
	explicit Reader(const uint8_t *from) : base(from)
	{
	}

	float
	operator()(const uint32_t offset)
	{
		const uint32_t bits = LoadWord(base + offset);
		const uint32_t magnitude = bits & 0x7FFFFFFF;
		odd |= magnitude != 0 && magnitude - 0x00800000 >= 0x7F000000;
		return std::bit_cast<float>(bits);
	}

	// A whole number, never odd.
	int32_t
	Integer(const uint32_t offset) const
	{
		return static_cast<int32_t>(LoadWord(base + offset));
	}

	// Whether one of the floats read so far is not the same number to us and to the SPU.
	bool
	FoundOdd() const
	{
		return odd;
	}

  private:
	const uint8_t *base;
	bool odd = false;
};

// Reads pieces of the plan. False when a number in them is odd.
inline bool
LoadPieces(const uint8_t *from, const uint32_t count, Piece *to)
{
	// A piece has 14 floats. Two loads of eight that overlap cover it.
	constexpr uint32_t SecondHalf = sizeof(Piece) - sizeof(__m256i);
	const __m256i swap = _mm256_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12,
		3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
	__m256i odd = _mm256_setzero_si256();
	for (uint32_t index = 0; index < count; index++)
	{
		const uint8_t *const source = from + index * sizeof(Piece);
		uint8_t *const target = reinterpret_cast<uint8_t *>(to + index);
		for (const uint32_t offset : {0U, SecondHalf})
		{
			const __m256i values = _mm256_shuffle_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i *>(source + offset)), swap);
			_mm256_storeu_si256(reinterpret_cast<__m256i *>(target + offset), values);
			odd = _mm256_or_si256(odd, FindOdd(values));
		}
	}
	return _mm256_testz_si256(odd, odd) != 0;
}

// Notices results that are too large for a float, or none at all. The processor keeps a mark of them.
class ResultWatch
{
  public:
	ResultWatch()
	{
		_mm_setcsr(_mm_getcsr() & ~static_cast<uint32_t>(_MM_EXCEPT_MASK));
	}

	static bool
	AllFit()
	{
		return (_mm_getcsr() & (_MM_EXCEPT_OVERFLOW | _MM_EXCEPT_INVALID)) == 0;
	}
};

} // namespace DriverPlan

#endif // MNC_DRIVER_PLAN_H
