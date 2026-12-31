// mnc: how fast a rival can drive its line. Native versions of two functions of the rivals' planner.
//
// What the game does. Each rival in a race plans its line some 20 way points ahead. The planner, an SPU program (0xF8ED in
// mnc_spu_jobs.cmake), moves one way point, works out what the whole line costs, keeps the change or takes it
// back, and goes on, hundreds of times a second for each rival (mnc_driver_planner.cpp). The cost is above all time, so
// each try needs the speed of the car all along the line:
//   backward  from the end of the line to the car: how fast it may be at each point to be able to brake in time
//   forward   from the car to the end: how fast it gets with its engine, its grip and those limits
//
// Why it is here. The two were the largest part of the planner, and the planner the largest single piece of real
// work in a race on a machine with few cores. As translated code each way point costs a hundred SPU registers
// going to memory and back.
//
// How it is hooked. Each hook stands at the start of a lifted function (spu_lifter.py --native-entry) and does all of
// it. When there is a number the SPU treats in its own way (an infinity or NaN to us, a denormal, a result too
// large), or nothing to do, the hook leaves everything as it was and returns 0, and the translated code
// runs. MNC_DRIVER_LINE=0 does that always.
//
// The results are the SPU's bit for bit: the same operations in the same order, rounded the SPU's way.

#include "mnc_driver_plan.h"
#include "mnc_spu_math.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

// The hooks the translated planner calls.
extern "C" int mnc_driver_speeds_backward(spu_context *ctx);
extern "C" int mnc_driver_speeds_forward(spu_context *ctx);

using namespace DriverPlan;
using SpuMath::Divide;
using SpuMath::SquareRoot;

namespace
{

// ---- the line of one rival --------------------------------------------------------------------------------------

// The blocks a hook was given and the pieces from the car's on, in our own order.
struct Line
{
	const uint8_t *planner = nullptr;
	const uint8_t *car = nullptr;
	uint8_t *plan = nullptr;
	uint32_t count = 0; // pieces of the line, the car's is [0]
	uint32_t pieceCount = 0; // the plan's own count, with those behind the car
	std::array<Piece, MostPieces> pieces;

	// Where a piece of the line lies in the plan.
	uint8_t *
	PieceInPlan(const uint32_t index) const
	{
		return plan + PlanPieces + (pieceCount - count + index) * sizeof(Piece);
	}
};

// Takes the addresses from the registers, r3 = planner, r4 = car, r5 = plan, and reads the pieces. False when
// this is nothing for us.
bool
LoadLine(const spu_context *ctx, Line &line)
{
	const uint32_t planner = Word(ctx, 3);
	const uint32_t car = Word(ctx, 4);
	const uint32_t plan = Word(ctx, 5);
	if (!Inside(planner, PlannerBytes) || !IsBlock(car, CarBytes) || !IsBlock(plan, PlanBytes))
	{
		return false;
	}
	line.planner = LocalStore(ctx, planner);
	line.car = LocalStore(ctx, car);
	line.plan = LocalStore(ctx, plan);
	line.pieceCount = LoadWord(line.plan + PlanPieceCount);
	const uint32_t first = LoadWord(line.plan + PlanFirstPiece);
	if (line.pieceCount > MostPieces || first >= line.pieceCount || line.pieceCount - first < 2)
	{
		return false;
	}
	line.count = line.pieceCount - first;
	return LoadPieces(line.PieceInPlan(0), line.count, line.pieces.data());
}

// What the tires can still give along the road at a speed: the part of the grip that is asked for, less what the bend
// takes.
inline float
GripAlong(const Piece &piece, const float speed, const float unloadFactor, const float share)
{
	const float square = speed * speed;
	const float loaded = AtLeast(Lower(MultiplyAdd(-(square * piece.unload), unloadFactor, 1.0f), 1.0f), 0.0f);
	const float all = loaded * piece.grip * share;
	const float across = MultiplyAdd(square, piece.bend, piece.across);
	return SquareRoot(AtLeast(MultiplyAdd(all, all, -(across * across)), Least));
}

// The speed after a piece: v^2 + 2 * a * s.
inline float
SpeedAfter(const float speed, const float acceleration, const float length)
{
	return SquareRoot(AtLeast(MultiplyAdd(speed, speed, (acceleration + acceleration) * length), Least));
}

// Lowers the limits of the pieces, from the last to the car's. length = that of the line without the car's piece. Returns
// false when there was a number that the SPU treats in its own way; then the results are of no use.
// Not inline: the results have to be done before the caller looks at the processor's marks.
[[gnu::noinline]] bool
LimitSpeeds(Line &line, float &length)
{
	Reader planner(line.planner);
	Reader car(line.car);
	const float speedNow = planner(PlannerSpeed);
	const float topSpeed = planner(PlannerTopSpeed);
	const float unloadFactor = planner(PlannerUnloadFactor);
	const float share = planner(PlannerBrakeShare);
	const float brakes = car(CarBrakes);
	const float brakePower = planner(PlannerBrakePower);
	const auto limitOf = [topSpeed](const Piece &piece, const float speed)
	{
		float limit = speed;
		if (!(0.0f > piece.limit))
		{
			limit = Lower(limit, piece.limit);
		}
		return 0.0f > topSpeed ? limit : Lower(limit, topSpeed);
	};
	line.pieces[0].speed = AtLeast(speedNow, Least);
	Piece *piece = &line.pieces[line.count - 1];
	piece->limit = limitOf(*piece, piece->bendLimit);
	length = 0.0f;
	for (; piece != line.pieces.data(); piece--)
	{
		Piece &before = piece[-1];
		const float speed = piece->limit;
		const float braking = MultiplyAdd(brakes, brakePower, -piece->along);
		const float slowing = Lower(braking, GripAlong(*piece, speed, unloadFactor, share));
		before.limit = limitOf(before, Lower(SpeedAfter(speed, slowing, piece->length), before.bendLimit));
		length += piece->length;
	}
	return !planner.FoundOdd() && !car.FoundOdd();
}

// What the forward pass finds out about the whole line.
struct LineTotals
{
	float cost = 0.0f;
	float time = 0.0f; // seconds
	float way = 0.0f; // the sum of time * speed
	float uneven = 0.0f; // how far the lengths of the pieces are from their mean, all together
};

// Works out the speeds of the pieces, from the car's to the last, and the cost of the line.
// Not inline, as above.
[[gnu::noinline]] bool
DriveLine(Line &line, const float meanLength, LineTotals &totals)
{
	Reader planner(line.planner);
	Reader car(line.car);
	Reader plan(line.plan);
	const float shortBoost = planner(PlannerShortBoost);
	const float longBoost = planner(PlannerLongBoost);
	const float unloadFactor = planner(PlannerUnloadFactor);
	const float share = planner(PlannerDriveShare);
	const float margin = planner(PlannerMargin);
	const float sharpCost = planner(PlannerSharpCost);
	const float dragStart = car(CarDragStart);
	const float dragSpeed = car(CarDragSpeed);
	const float dragBend = car(CarDragBend);
	const float pullStep = car(CarPullStep);
	const float sharpestBend = car(CarSharpestBend);
	float shortSeconds = planner(PlannerShortBoostSeconds);
	float longSeconds = planner(PlannerLongBoostSeconds);
	totals.cost = plan(PlanCost);
	totals.time = plan(PlanTime);
	if (!SpuMath::IsDivisor(sharpestBend))
	{
		return false;
	}
	const float widestRadius = Divide(1.0f, sharpestBend);
	float speed = line.pieces[0].speed;
	for (uint32_t index = 1; index < line.count; index++)
	{
		Piece &piece = line.pieces[index];
		const float bend = std::fabs(piece.bend);

		// What drives the car: the engine at this speed, what is left of its boosts, the slope, less the drag.
		const float place = AtLeast(speed * pullStep, 0.0f);
		const int32_t entry = _mm_cvttss_si32(_mm_set_ss(Lower(place, LastPull)));
		const float lowPull = car(CarPull + static_cast<uint32_t>(entry) * FloatBytes);
		const float highPull = car(CarPull + static_cast<uint32_t>(entry + 1) * FloatBytes);
		const float pull = AtLeast(MultiplyAdd(place - static_cast<float>(entry), highPull - lowPull, lowPull), Least);
		const float shortLeft = AtLeast(shortSeconds, 0.0f);
		const float longLeft = AtLeast(longSeconds, 0.0f);
		const float boost = MultiplyAdd(longLeft * longLeft, longBoost, shortLeft * shortLeft * shortLeft * shortBoost);
		const float drag = AtLeast(MultiplyAdd(speed, MultiplyAdd(bend, dragBend, dragSpeed), dragStart), 0.0f);
		const float drive = MultiplyAdd(-(drag * drag * drag), drag, boost + piece.along + pull);

		const float acceleration = Lower(drive, GripAlong(piece, speed, unloadFactor, share));
		const float limited = Lower(SpeedAfter(speed, acceleration, piece.length), piece.limit);
		const float after = AtLeast(limited - (0.0f > piece.marginMark ? 0.0f : margin), Least);
		piece.speed = after;

		const float seconds = (piece.length + piece.length) * Divide(1.0f, AtLeast(speed + after, Least));
		const float sharp = AtLeast(MultiplyAdd(widestRadius, bend, -1.0f), 0.0f);
		totals.time += seconds;
		totals.cost = MultiplyAdd(sharp, sharpCost, MultiplyAdd(seconds, piece.secondCost, totals.cost));
		totals.way = MultiplyAdd(seconds, after, totals.way);
		totals.uneven += std::fabs(piece.length - meanLength);
		shortSeconds -= seconds;
		longSeconds -= seconds;
		speed = after;
	}

	// The whole line: long ones cost more, and so do lines with pieces of different lengths.
	constexpr float Tiny = 0x1.0c6f7ap-20f; // 0.000001
	const float unevenCost = planner(PlannerUnevenCost);
	const float lengthCost = planner(PlannerLengthCost);
	const float allSeconds = AtLeast(totals.time, Tiny);
	const float averageSpeed = SpuMath::IsDivisor(allSeconds) ? Divide(totals.way, allSeconds) : 0.0f;
	if (averageSpeed > Tiny && SpuMath::IsDivisor(averageSpeed))
	{
		totals.cost += Divide(meanLength * static_cast<float>(line.pieceCount - 1) * lengthCost, averageSpeed);
	}
	const float inner = AtLeast(static_cast<float>(line.pieceCount - 2) * meanLength, Tiny);
	if (!SpuMath::IsDivisor(allSeconds) || !SpuMath::IsDivisor(inner))
	{
		return false;
	}
	totals.cost *= Divide(totals.uneven * unevenCost, inner) + 1.0f;
	return !planner.FoundOdd() && !car.FoundOdd() && !plan.FoundOdd();
}

} // namespace

// mnc: planner 0x1280, r3 = planner, r4 = car, r5 = plan. Returns the mean length of the pieces in r3.
int
mnc_driver_speeds_backward(spu_context *ctx)
{
	Line line;
	if (!Enabled())
	{
		return 0;
	}
	spu_float_rz_enter();
	if (!LoadLine(ctx, line))
	{
		return 0;
	}
	const ResultWatch watch;
	float length = 0.0f;
	if (!LimitSpeeds(line, length) || !watch.AllFit())
	{
		return 0;
	}
	for (uint32_t index = 0; index < line.count; index++)
	{
		StoreFloat(line.PieceInPlan(index) + offsetof(Piece, limit), line.pieces[index].limit);
	}
	StoreFloat(line.PieceInPlan(0), line.pieces[0].speed);
	StoreFloat(line.plan + PlanTime, 0.0f);
	SetFloat(ctx, 3, WithoutSignOfZero(Divide(length, static_cast<float>(line.pieceCount - 1))));
	return 1;
}

// mnc: planner 0x1680, the same registers and r6 = the mean length.
int
mnc_driver_speeds_forward(spu_context *ctx)
{
	Line line;
	if (!Enabled())
	{
		return 0;
	}
	spu_float_rz_enter();
	if (!LoadLine(ctx, line))
	{
		return 0;
	}
	const ResultWatch watch;
	LineTotals totals = {};
	if (!DriveLine(line, Float(ctx, 6), totals) || !watch.AllFit())
	{
		return 0;
	}
	for (uint32_t index = 1; index < line.count; index++)
	{
		StoreFloat(line.PieceInPlan(index), line.pieces[index].speed);
	}
	StoreFloat(line.plan + PlanCost, WithoutSignOfZero(totals.cost));
	StoreFloat(line.plan + PlanTime, totals.time);
	StoreWord(line.plan + PlanPiecesDone, LoadWord(line.plan + PlanPiecesDone) + line.count - 1);
	return 1;
}
