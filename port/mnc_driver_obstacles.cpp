// mnc: passes over the obstacles that a rival's line does not come near. A native version of a part of the rivals' planner.
//
// What the game does. For every way point of a rival's line the planner looks at all the obstacles, up to 32 other cars and things
// on the road: where are they at the time the rival gets there, and does the line go through them? Before it does
// that in full for an obstacle, it asks a few cheap questions: does the obstacle go too far, is it too far away, is it on another
// level of the road? Most obstacles end there. Asked for one after the other, the cheap questions were most of the work.
//
// What this file does. It asks them for eight obstacles at once. An obstacle that is near is looked at in full: a box that
// drives on, against the straight way between the two points. The loop moves on to the first obstacle the line goes through. That one
// is left to the translated code, which moves the way point out of it.
//
// How it is hooked. The hook stands at the start of the loop's body (spu_lifter.py --native-entry 0x2BF8-0x31B0). It returns 0 for
// the translated body to run next, with the index as we leave it, or 1 to go on behind the loop when no obstacle is left.
// The answers are the SPU's bit for bit: an obstacle with a number the SPU treats in its own way (mnc_driver_plan.h) is left to the translated code. MNC_DRIVER_LINE=0 leaves
// all of them to it. MNC_DRIVER_OBSTACLES=compare is for checks: every obstacle goes to the translated code, and stderr says how often
// it had another opinion.

#include "mnc_driver_plan.h"
#include "mnc_spu_math.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// The hook the translated planner calls.
extern "C" int mnc_driver_pass_obstacles(spu_context *ctx);

using namespace DriverPlan;

namespace
{

// The registers of the translated loop.
enum LoopRegister : int
{
	RegDirection = 84, // x, y, z: of the passage, y is 0
	RegSide = 86, // x, y, z: the same turned by a quarter, to the right (mnc: guess)
	RegDuration = 97, // seconds the car takes for the passage
	RegLastPoint = 104, // int32, number of the last point but one that is asked for
	RegWidthMargin = 110, // meters, three times
	RegLengthMargin = 111, // meters, three times
	RegPlan = 80,
	RegThreeWords = 81, // a mask: x, y, z
	RegPoint = 82, // int32, number of the way point at the passage's end
	RegMark = 83, // address of the obstacle's mark, less MarkOffset
	RegObstacleOffset = 85, // from the first obstacle
	RegIndex = 87,
	RegPointBefore = 89, // int32, number of the point at the passage's start
	RegObstacles = 90, // address of the first one
	RegTimeAfter = 91, // seconds until the car is at the passage's end, in every slot
	RegTimeBefore = 92, // ... at its start
	RegFlat = 93, // a mask: x and z, and the fourth word, which nothing asks for
	RegCount = 96,
	// The limits, floats, each three times:
	RegLowest = 100, // height difference: an obstacle below this is on another level
	RegFarthest = 101, // square of the flat distance
	RegMostMoved = 102, // square of the way it goes until the car is there
	RegHighest = 103,
	RegAllTrue = 106, // the same mask as RegThreeWords: what the translated code compares its answer with
};

constexpr uint32_t MarkOffset = 0x70;
constexpr uint32_t ObstacleBytes = 64;
constexpr uint32_t ObstacleSpeed = 0x10; // x, y, z in m/s; the place is at 0
constexpr uint32_t ObstacleFront = 0x20; // x, y, z: the way it faces
constexpr uint32_t ObstacleSizes = 0x30; // meters, half of each: x to its side, z to its front
constexpr int32_t MostObstacles = 32;
constexpr int32_t AtOnce = 8;

constexpr uint32_t PlanLooksDone = 0x14D4; // int32 in the plan: obstacles looked at in full in this run

constexpr uint32_t PointCount = 64; // places in the plan's ring of way points
constexpr uint32_t PointBytes = 16;
constexpr uint32_t RingStart = 0x404; // int32, first place in use minus 1
constexpr uint32_t RingFirst = 0x40C; // int32, number of the first point

// Eight vectors, one number of each in a lane.
struct Vectors
{
	__m256 x;
	__m256 y;
	__m256 z;
};

// Loads the vectors at the same place in eight obstacles, and marks those with an odd number in odd.
Vectors
LoadVectors(const uint8_t *from, __m256i &odd)
{
	const __m256i swap = _mm256_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12,
		3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
	constexpr uint32_t Rows = 4;
	__m256 rows[Rows]; // obstacles 0 and 4, 1 and 5, ...
	for (uint32_t row = 0; row < Rows; row++)
	{
		const uint8_t *const low = from + row * ObstacleBytes;
		const __m256i both = _mm256_inserti128_si256(_mm256_castsi128_si256(_mm_loadu_si128(reinterpret_cast<const __m128i *>(low))),
			_mm_loadu_si128(reinterpret_cast<const __m128i *>(low + Rows * ObstacleBytes)), 1);
		rows[row] = _mm256_castsi256_ps(_mm256_shuffle_epi8(both, swap));
	}
	const __m256 xyLow = _mm256_unpacklo_ps(rows[0], rows[1]);
	const __m256 xyHigh = _mm256_unpacklo_ps(rows[2], rows[3]);
	const __m256 zwLow = _mm256_unpackhi_ps(rows[0], rows[1]);
	const __m256 zwHigh = _mm256_unpackhi_ps(rows[2], rows[3]);
	const Vectors vectors = {
		_mm256_shuffle_ps(xyLow, xyHigh, _MM_SHUFFLE(1, 0, 1, 0)),
		_mm256_shuffle_ps(xyLow, xyHigh, _MM_SHUFFLE(3, 2, 3, 2)),
		_mm256_shuffle_ps(zwLow, zwHigh, _MM_SHUFFLE(1, 0, 1, 0))};
	odd = _mm256_or_si256(odd, FindOdd(_mm256_castps_si256(vectors.x)));
	odd = _mm256_or_si256(odd, FindOdd(_mm256_castps_si256(vectors.y)));
	odd = _mm256_or_si256(odd, FindOdd(_mm256_castps_si256(vectors.z)));
	return vectors;
}

// Results that may have been too large for a float. Rounded towards zero they stop at the largest one.
__m256i
FindLarge(const __m256 values)
{
	const __m256i magnitude = _mm256_and_si256(_mm256_castps_si256(values), _mm256_set1_epi32(0x7FFFFFFF));
	return _mm256_cmpgt_epi32(magnitude, _mm256_set1_epi32(0x7EFFFFFF));
}

// The passage and what an obstacle has to be like to matter there.
struct Passage
{
	std::array<float, 4> before; // the way point at its start: x, y, z and one more
	std::array<float, 4> after;
	std::array<float, 4> timeBefore;
	std::array<float, 4> timeAfter;
	float mostMoved;
	float farthest;
	float lowest;
	float highest;

	// For the full look:
	float directionX;
	float directionZ;
	float sideX;
	float sideZ;
	float duration;
	float widthMargin;
	float lengthMargin;
	bool isBeyond; // it is not the one the car is in
	bool endCanMove; // its end is not one of the last points
};

// Eight obstacles, a bit for each.
struct Nearness
{
	uint32_t near; // has to be looked at in full
	uint32_t odd; // has a number that is not for us
};

// Reads a way point. False when its number is from before the ring's start or it has an odd number.
bool
LoadPoint(const uint8_t *plan, const uint32_t number, std::array<float, 4> &point)
{
	const int32_t place = static_cast<int32_t>(number - LoadWord(plan + RingFirst) + LoadWord(plan + RingStart) + 1);
	if (place < 0)
	{
		return false;
	}
	const uint8_t *const from = plan + (static_cast<uint32_t>(place) % PointCount) * PointBytes;
	Reader reader(from);
	for (uint32_t axis = 0; axis < 3; axis++)
	{
		point[axis] = reader(axis * FloatBytes);
	}
	return !reader.FoundOdd();
}

// Whether the first three numbers of a register are the same to us and to the SPU.
bool
IsOrdinary(const spu_context *ctx, const int registerNumber)
{
	const uint32_t *const words = ctx->gpr[registerNumber]._u32;
	return std::all_of(words, words + 3, [](const uint32_t word)
		{
		const uint32_t magnitude = word & 0x7FFFFFFF;
		return magnitude == 0 || magnitude - 0x00800000 < 0x7F000000; });
}

// Whether numbers are so far from the largest floats that no sum or product in the full look gets there. Says no to
// infinities and the like. lanes: a bit for each number to ask for.
bool
IsModest(const __m128 values, const int lanes = 0xF)
{
	constexpr float Large = 0x1p40f;
	const __m128 magnitude = _mm_andnot_ps(_mm_set1_ps(-0.0f), values);
	return (_mm_movemask_ps(_mm_cmplt_ps(magnitude, _mm_set1_ps(Large))) & lanes) == lanes;
}

// Reads what the full look needs of the passage. False when some of it is not for us.
bool
LoadCourse(const spu_context *ctx, const uint8_t *plan, Passage &passage)
{
	const __m128 direction = Vector(ctx, RegDirection);
	const __m128 side = Vector(ctx, RegSide);
	const uint32_t *const directionWords = ctx->gpr[RegDirection]._u32;
	const uint32_t *const sideWords = ctx->gpr[RegSide]._u32;
	constexpr uint32_t WithoutSign = 0x7FFFFFFF;
	passage.directionX = _mm_cvtss_f32(direction);
	passage.directionZ = _mm_cvtss_f32(_mm_movehl_ps(direction, direction));
	passage.sideX = _mm_cvtss_f32(side);
	passage.sideZ = _mm_cvtss_f32(_mm_movehl_ps(side, side));
	passage.duration = Float(ctx, RegDuration);
	passage.widthMargin = Float(ctx, RegWidthMargin);
	passage.lengthMargin = Float(ctx, RegLengthMargin);
	const int32_t point = static_cast<int32_t>(Word(ctx, RegPoint));
	passage.isBeyond = point > static_cast<int32_t>(LoadWord(plan + PlanNextPoint));
	passage.endCanMove = static_cast<int32_t>(Word(ctx, RegLastPoint)) > point;
	return ((directionWords[1] | sideWords[1]) & WithoutSign) == 0 && IsModest(_mm_loadu_ps(passage.before.data())) &&
		   IsModest(_mm_loadu_ps(passage.after.data())) && IsModest(_mm_loadu_ps(passage.timeBefore.data())) &&
		   IsModest(_mm_loadu_ps(passage.timeAfter.data())) &&
		   IsModest(_mm_setr_ps(passage.directionX, passage.directionZ, passage.sideX, passage.sideZ)) &&
		   IsModest(_mm_setr_ps(passage.duration, passage.widthMargin, passage.lengthMargin, 0.0f));
}

// Reads all that the questions are asked with. False when some of it is not for us.
bool
LoadPassage(const spu_context *ctx, const uint8_t *plan, Passage &passage)
{
	constexpr std::array Limits = {RegLowest, RegFarthest, RegMostMoved, RegHighest, RegWidthMargin, RegLengthMargin};
	const bool limitsAreUsual = std::all_of(Limits.begin(), Limits.end(), [ctx](const int limit)
		{
		const uint32_t *const words = ctx->gpr[limit]._u32;
		return IsOrdinary(ctx, limit) && words[0] == words[1] && words[0] == words[2]; });
	const bool pointsAreUsual = LoadPoint(plan, Word(ctx, RegPointBefore), passage.before) && LoadPoint(plan, Word(ctx, RegPoint), passage.after);
	if (!limitsAreUsual || !pointsAreUsual || !IsOrdinary(ctx, RegTimeBefore) || !IsOrdinary(ctx, RegTimeAfter))
	{
		return false;
	}
	_mm_storeu_ps(passage.timeBefore.data(), Vector(ctx, RegTimeBefore));
	_mm_storeu_ps(passage.timeAfter.data(), Vector(ctx, RegTimeAfter));
	passage.mostMoved = Float(ctx, RegMostMoved);
	passage.farthest = Float(ctx, RegFarthest);
	passage.lowest = Float(ctx, RegLowest);
	passage.highest = Float(ctx, RegHighest);
	return LoadCourse(ctx, plan, passage);
}

// Asks the questions for eight obstacles.
Nearness
FindNear(const uint8_t *obstacles, const Passage &passage)
{
	__m256i odd = _mm256_setzero_si256();
	const Vectors place = LoadVectors(obstacles, odd);
	const Vectors speed = LoadVectors(obstacles + ObstacleSpeed, odd);

	// How far each one goes until the car is at the start, and where it is then.
	const __m256 movedX = _mm256_mul_ps(speed.x, _mm256_set1_ps(passage.timeBefore[0]));
	const __m256 movedY = _mm256_mul_ps(speed.y, _mm256_set1_ps(passage.timeBefore[1]));
	const __m256 movedZ = _mm256_mul_ps(speed.z, _mm256_set1_ps(passage.timeBefore[2]));
	const __m256 moved = _mm256_fmadd_ps(movedZ, movedZ, _mm256_fmadd_ps(movedY, movedY, _mm256_mul_ps(movedX, movedX)));

	const __m256 startX = _mm256_sub_ps(_mm256_set1_ps(passage.before[0]), _mm256_add_ps(movedX, place.x));
	const __m256 startY = _mm256_sub_ps(_mm256_set1_ps(passage.before[1]), _mm256_add_ps(movedY, place.y));
	const __m256 startZ = _mm256_sub_ps(_mm256_set1_ps(passage.before[2]), _mm256_add_ps(movedZ, place.z));
	const __m256 startSquare = _mm256_fmadd_ps(startZ, startZ, _mm256_mul_ps(startX, startX));

	// The same for the end.
	const __m256 endX = _mm256_sub_ps(_mm256_set1_ps(passage.after[0]), _mm256_fmadd_ps(speed.x, _mm256_set1_ps(passage.timeAfter[0]), place.x));
	const __m256 endY = _mm256_sub_ps(_mm256_set1_ps(passage.after[1]), _mm256_fmadd_ps(speed.y, _mm256_set1_ps(passage.timeAfter[1]), place.y));
	const __m256 endZ = _mm256_sub_ps(_mm256_set1_ps(passage.after[2]), _mm256_fmadd_ps(speed.z, _mm256_set1_ps(passage.timeAfter[2]), place.z));
	const __m256 endSquare = _mm256_fmadd_ps(endZ, endZ, _mm256_mul_ps(endX, endX));

	for (const __m256 result : {moved, startSquare, endSquare, startY, endY})
	{
		odd = _mm256_or_si256(odd, FindLarge(result));
	}

	const __m256 staysClose = _mm256_cmp_ps(_mm256_set1_ps(passage.mostMoved), moved, _CMP_GT_OQ);
	const __m256 tooFar = _mm256_cmp_ps(_mm256_min_ps(startSquare, endSquare), _mm256_set1_ps(passage.farthest), _CMP_GT_OQ);
	const __m256 above = _mm256_cmp_ps(_mm256_min_ps(startY, endY), _mm256_set1_ps(passage.highest), _CMP_GT_OQ);
	const __m256 below = _mm256_cmp_ps(_mm256_set1_ps(passage.lowest), _mm256_max_ps(startY, endY), _CMP_GT_OQ);
	const __m256 near = _mm256_andnot_ps(_mm256_or_ps(tooFar, _mm256_or_ps(above, below)), staysClose);
	return {static_cast<uint32_t>(_mm256_movemask_ps(near)), static_cast<uint32_t>(_mm256_movemask_ps(_mm256_castsi256_ps(odd)))};
}

// The place on the ground, x and z.
struct Flat
{
	float x;
	float z;
};

// The scalar product, added up in the game's order.
inline float
Dot(const Flat &one, const Flat &other)
{
	return MultiplyAdd(one.z, other.z, one.x * other.x);
}

// A vector without its height.
inline Flat
FlatPart(const __m128 vector)
{
	return {_mm_cvtss_f32(vector), _mm_cvtss_f32(_mm_movehl_ps(vector, vector))};
}

// Half of how far a box reaches along an axis: the longer one of its two half diagonals counts.
inline float
Reach(const Flat &axis, const Flat &diagonal, const Flat &otherDiagonal, const float margin)
{
	return std::max(std::fabs(Dot(axis, diagonal)), std::fabs(Dot(axis, otherDiagonal))) + margin;
}

// How much of the passage is behind the car when it is level with the obstacle, 0 to 1. before and after: how far along the
// passage the car is ahead of it at the start and at the end.
inline float
ShareWhenLevel(const float before, const float after)
{
	const float change = before - after;
	if (change == 0.0f)
	{
		return before > 0.0f ? 1.0f : 0.0f;
	}
	const float inverse = change > 0.0f ? SpuMath::Inverse(change) : -SpuMath::Inverse(-change);
	const float share = inverse * before;
	const float most = share > 1.0f ? 1.0f : share;
	return most > 0.0f ? most : 0.0f;
}

enum class Look
{
	Passed, // the line goes past it
	Hit, // the line goes through it
	NotForUs, // it has a number the SPU treats in its own way
};

// mnc: planner 0x2DA8 to 0x33C8 and 0x34C4: looks at one obstacle in full. onlyBeside: do not ask whether they meet at all, only
// how close the line is (bit 7 of the obstacle's mark).
Look
LookAt(const uint8_t *obstacle, const Passage &passage, const bool onlyBeside)
{
	const __m128 placeVector = LoadVector(obstacle);
	const __m128 speedVector = LoadVector(obstacle + ObstacleSpeed);
	const __m128 frontVector = LoadVector(obstacle + ObstacleFront);
	const __m128 sizeVector = LoadVector(obstacle + ObstacleSizes);
	constexpr int OnTheGround = 0x5; // x and z. The fourth number is not set by the game.
	if (!IsModest(placeVector, OnTheGround) || !IsModest(speedVector, OnTheGround) || !IsModest(frontVector, OnTheGround) || !IsModest(sizeVector, OnTheGround))
	{
		return Look::NotForUs;
	}
	const Flat place = FlatPart(placeVector);
	const Flat speed = FlatPart(speedVector);
	const Flat front = FlatPart(frontVector);
	const Flat size = FlatPart(sizeVector);
	const Flat ahead = {front.x * size.z, front.z * size.z};
	const Flat diagonal = {MultiplyAdd(-front.z, size.x, ahead.x), MultiplyAdd(front.x, size.x, ahead.z)};
	const Flat otherDiagonal = {MultiplyAdd(front.z, size.x, ahead.x), MultiplyAdd(-front.x, size.x, ahead.z)};

	// From the obstacle to the line's two points, each at the time the car is there.
	const Flat pointBefore = {passage.before[0], passage.before[2]};
	const Flat pointAfter = {passage.after[0], passage.after[2]};
	Flat start = {pointBefore.x - (speed.x * passage.timeBefore[0] + place.x), pointBefore.z - (speed.z * passage.timeBefore[2] + place.z)};
	Flat end = {pointAfter.x - MultiplyAdd(speed.x, passage.timeAfter[0], place.x), pointAfter.z - MultiplyAdd(speed.z, passage.timeAfter[2], place.z)};

	if (!onlyBeside)
	{
		const Flat direction = {passage.directionX, passage.directionZ};
		const float reach = Reach(direction, diagonal, otherDiagonal, passage.lengthMargin);
		const float before = Dot(direction, start);
		const float after = Dot(direction, end);
		if (std::min(before, after) > reach || 0.0f - reach > std::max(before, after))
		{
			return Look::Passed;
		}
		const float change = std::fabs(before - after);
		if (change != 0.0f && !SpuMath::IsDivisor(change))
		{
			return Look::NotForUs;
		}
		// From here on both points are held against where the obstacle is at the time they are level.
		const float time = MultiplyAdd(passage.duration, ShareWhenLevel(before, after), passage.timeBefore[0]);
		const Flat then = {MultiplyAdd(speed.x, time, place.x), MultiplyAdd(speed.z, time, place.z)};
		start = {pointBefore.x - then.x, pointBefore.z - then.z};
		end = {pointAfter.x - then.x, pointAfter.z - then.z};
	}

	const Flat side = {passage.sideX, passage.sideZ};
	const float reach = Reach(side, diagonal, otherDiagonal, passage.widthMargin);
	const float besideStart = Dot(side, start);
	const float besideEnd = Dot(side, end);
	const bool isLeft = 0.0f > besideStart; // mnc: guess, which side is which
	const bool startIsClose = isLeft ? besideStart > 0.0f - reach : reach > besideStart;
	const bool endIsClose = isLeft ? besideEnd > 0.0f - reach : reach > besideEnd;
	return (passage.isBeyond && startIsClose) || (passage.endCanMove && endIsClose) ? Look::Hit : Look::Passed;
}

// What came of looking at some obstacles.
struct Progress
{
	int32_t passed; // so many from the first one on
	uint32_t looks; // so many of them in full
};

// Goes on from the first obstacle given to the first one that is for the translated code, at most as many as given.
[[gnu::noinline]] Progress
PassObstacles(const spu_context *ctx, const int32_t most)
{
	const uint8_t *const plan = LocalStore(ctx, Word(ctx, RegPlan));
	const uint8_t *const marks = LocalStore(ctx, Word(ctx, RegMark) + MarkOffset);
	const uint8_t *const obstacles = LocalStore(ctx, Word(ctx, RegObstacles) + Word(ctx, RegObstacleOffset));
	Passage passage = {};
	if (!LoadPassage(ctx, plan, passage))
	{
		return {0, 0};
	}
	uint32_t looks = 0;
	for (int32_t passed = 0; passed < most; passed += AtOnce)
	{
		constexpr uint32_t AllEight = (1U << AtOnce) - 1;
		const uint8_t *const eight = obstacles + static_cast<uint32_t>(passed) * ObstacleBytes;
		const uint32_t marked = static_cast<uint32_t>(_mm_movemask_epi8(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(marks + passed))));
		const uint32_t given = most - passed < AtOnce ? (1U << (most - passed)) - 1 : AllEight;
		// Beyond the passage the car is in, an obstacle with bit 7 in its mark does not matter.
		const uint32_t canMatter = given & ~(passage.isBeyond ? marked : 0);
		if (canMatter == 0)
		{
			continue;
		}
		const Nearness nearness = FindNear(eight, passage);
		for (uint32_t left = canMatter & (nearness.near | nearness.odd); left != 0; left &= left - 1)
		{
			const uint32_t place = static_cast<uint32_t>(__builtin_ctz(left));
			const uint32_t bit = 1U << place;
			if ((nearness.odd & bit) != 0 || LookAt(eight + place * ObstacleBytes, passage, (marked & bit) != 0) != Look::Passed)
			{
				return {passed + static_cast<int32_t>(place), looks};
			}
			looks++;
		}
	}
	return {most, looks};
}

// ---- checks ---------------------------------------------------------------------------------------------------

// What the translated code should make of the obstacle it was given last, on this thread.
struct Expectation
{
	bool isSet;
	bool isPassed;
	int32_t nextIndex;
	std::array<uint8_t, PlanBytes> plan;
};

// Whether to check the results against the translated code (MNC_DRIVER_OBSTACLES=compare).
bool
IsComparing()
{
	static const bool comparing = []
	{
		const char *const setting = getenv("MNC_DRIVER_OBSTACLES");
		return setting != nullptr && strcmp(setting, "compare") == 0;
	}();
	return comparing;
}

// Holds the plan against what was expected of it, then finds out what to expect for the obstacle at index.
void
Compare(const spu_context *ctx, const int32_t index)
{
	static thread_local Expectation expected = {};
	static std::atomic<uint64_t> passes, wrongPasses, looksInAll, others, needless;
	constexpr uint64_t Report = 1000000;
	const uint8_t *const plan = LocalStore(ctx, Word(ctx, RegPlan));
	if (expected.isSet && expected.nextIndex == index)
	{
		const bool isSame = memcmp(expected.plan.data(), plan, PlanBytes) == 0;
		if (expected.isPassed)
		{
			wrongPasses += isSame ? 0 : 1;
			if (++passes % Report == 0)
			{
				fprintf(stderr, "[obstacles] %llu passed, %llu of them wrong, %llu looked at in full; %llu for the translated code, %llu of them needless\n",
					static_cast<unsigned long long>(passes), static_cast<unsigned long long>(wrongPasses),
					static_cast<unsigned long long>(looksInAll), static_cast<unsigned long long>(others), static_cast<unsigned long long>(needless));
			}
		}
		else
		{
			others++;
			// The translated code counts its look before it finds out.
			StoreWord(expected.plan.data() + PlanLooksDone, LoadWord(expected.plan.data() + PlanLooksDone) + 1);
			needless += memcmp(expected.plan.data(), plan, PlanBytes) == 0 ? 1 : 0;
		}
	}
	const Progress progress = PassObstacles(ctx, 1);
	expected.isSet = true;
	expected.isPassed = progress.passed == 1;
	expected.nextIndex = index + 1;
	memcpy(expected.plan.data(), plan, PlanBytes);
	StoreWord(expected.plan.data() + PlanLooksDone, LoadWord(plan + PlanLooksDone) + progress.looks);
	looksInAll += progress.looks;
}

// Whether the masks are what the questions take them for.
bool
HasUsualMasks(const spu_context *ctx)
{
	const uint32_t *const three = ctx->gpr[RegThreeWords]._u32;
	const uint32_t *const all = ctx->gpr[RegAllTrue]._u32;
	const uint32_t *const flat = ctx->gpr[RegFlat]._u32;
	return (three[0] & three[1] & three[2]) == ~0U && three[3] == 0 && (all[0] & all[1] & all[2]) == ~0U && all[3] == 0 && (flat[0] & flat[2]) == ~0U && flat[1] == 0;
}

} // namespace

// mnc: planner 0x2BF8, the start of the body of the loop over the obstacles, in function 0x25E0. Returns 1 when no obstacle is left, see above.
int
mnc_driver_pass_obstacles(spu_context *ctx)
{
	const int32_t index = static_cast<int32_t>(Word(ctx, RegIndex));
	const int32_t count = static_cast<int32_t>(Word(ctx, RegCount));
	const int32_t most = count - index;
	constexpr uint32_t AllBytes = (MostObstacles + AtOnce) * ObstacleBytes; // with those behind the last that come along
	const bool blocksAreUsual = IsBlock(Word(ctx, RegPlan), PlanBytes) && IsBlock(Word(ctx, RegObstacles), AllBytes);
	const bool placesAreUsual = Word(ctx, RegObstacleOffset) == static_cast<uint32_t>(index) * ObstacleBytes && (Word(ctx, RegMark) & LocalStoreMask) + MarkOffset + MostObstacles + AtOnce <= SPU_LS_SIZE;
	if (!Enabled() || index < 0 || count > MostObstacles || most < 1 || !blocksAreUsual || !placesAreUsual || !HasUsualMasks(ctx))
	{
		return 0;
	}
	spu_float_rz_enter();
	if (IsComparing())
	{
		Compare(ctx, index);
		return 0;
	}
	const Progress progress = PassObstacles(ctx, most);
	if (progress.looks != 0)
	{
		uint8_t *const looksDone = LocalStore(ctx, Word(ctx, RegPlan)) + PlanLooksDone;
		StoreWord(looksDone, LoadWord(looksDone) + progress.looks);
	}
	const uint32_t passed = static_cast<uint32_t>(progress.passed);
	AddToAllWords(ctx, RegIndex, passed);
	AddToAllWords(ctx, RegMark, passed);
	AddToAllWords(ctx, RegObstacleOffset, passed * ObstacleBytes);
	return progress.passed == most ? 1 : 0;
}
