// mnc: what the road is like along the line of a rival. A native version of a function of the rivals' planner.
//
// What the game does. The planner tries another place for one way point after the other (mnc_driver_planner.cpp). Before
// it can tell how fast the car gets along the new line (mnc_driver_speeds.cpp), it goes along the line in
// steps, a few in each passage from one point to the next. At each step it finds the road surface under the line and writes down
// how sharp the bend is, how steep and how uneven the road, what grip there is, and what speed the car can hold
// in such a bend. Only the passages near a point that has moved are done again.
//
// Before that the planner makes a curve for each passage, by the points at its ends and one more on each side. That is
// native too.
//
// How it is hooked. A hook stands at the start of the lifted function (spu_lifter.py --native-entry) and does all of
// it, or leaves everything as it was and returns 0 (mnc_driver_plan.h). Another one stands at the start of the loop that makes
// the curves. It makes all but the loop's last one and returns 0, so the translated code ends the loop.
// MNC_DRIVER_LINE=0 leaves everything to the translated code.

#include "mnc_driver_plan.h"
#include "mnc_spu_math.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>

// The hooks the translated planner calls.
extern "C" int mnc_driver_road_measure(spu_context *ctx);
extern "C" int mnc_driver_road_curves(spu_context *ctx);

using namespace DriverPlan;
using SpuMath::Divide;
using SpuMath::IsDivisor;
using SpuMath::SquareRoot;
using SpuMath::SquareRootOrZero;

namespace
{

// ---- vectors ------------------------------------------------------------------------------------------------------

// In meters. y is up.
struct Vector3
{
	float x;
	float y;
	float z;
};

// From b to a.
Vector3
operator-(const Vector3 &a, const Vector3 &b)
{
	return {a.x - b.x, a.y - b.y, a.z - b.z};
}

// The two orders in which the game adds up a scalar product. The last bit depends on it.
float
DotFromX(const Vector3 &a, const Vector3 &b)
{
	return MultiplyAdd(a.z, b.z, MultiplyAdd(a.y, b.y, a.x * b.x));
}

float
DotFromY(const Vector3 &a, const Vector3 &b)
{
	return MultiplyAdd(a.z, b.z, MultiplyAdd(a.x, b.x, a.y * b.y));
}

constexpr float Negligible = 0x1.197998p-40f; // 1e-12

// The vector with a length of 1, or 0 when it is too short to have a direction.
Vector3
Normalized(const Vector3 &vector)
{
	const float square = DotFromX(vector, vector);
	if (!(square > Negligible))
	{
		return {0.0f, 0.0f, 0.0f};
	}
	const float scale = SpuMath::InverseSquareRoot(square);
	return {WithoutSignOfZero(scale * vector.x), WithoutSignOfZero(scale * vector.y), WithoutSignOfZero(scale * vector.z)};
}

constexpr float Pi = 0x1.921fb4p1f; // as the game has it, one step below the nearest

// The angle whose cosine is given, 0 to pi. The formula is number 4.4.46 of Abramowitz and Stegun, Handbook of Mathematical
// Functions: sqrt(1 - |c|) times a polynomial. The game takes it in two halves that are put together.
float
AngleOfCosine(const float cosine)
{
	const float size = std::fabs(cosine);
	const float square = size * size;
	const float high = MultiplyAdd(MultiplyAdd(MultiplyAdd(-0x1.4af458p-10f, size, 0x1.b5218ap-8f), size, -0x1.17f8ccp-6f), size, 0x1.fa21fp-6f);
	const float low = MultiplyAdd(MultiplyAdd(MultiplyAdd(-0x1.9b0724p-5f, size, 0x1.6c753cp-4f), size, -0x1.b77f94p-3f), size, 0x1.921fb4p0f);
	const float curve = MultiplyAdd(high, square * square, low);
	const float root = SquareRootOrZero(1.0f - size);
	return cosine < 0.0f ? MultiplyAdd(-root, curve, Pi) : root * curve;
}

// The angle between two vectors, from their scalar product and the product of the squares of their lengths. 0 when one
// of them is too short.
float
AngleBetween(const float product, const float squares)
{
	const float lengths = SquareRootOrZero(squares);
	if (0.0f > lengths - Negligible)
	{
		return 0.0f;
	}
	return AngleOfCosine(AtLeast(Lower(Divide(product, lengths), 1.0f), -1.0f));
}

// ---- the game's data ----------------------------------------------------------------------------------------------

// One of the game's rings: a fixed number of places, and the items in them have running numbers.
class Ring
{
  public:
	Ring(const uint8_t *firstPlace, const uint32_t placeCount, const uint32_t bytesEach)
		: places(firstPlace), count(static_cast<int32_t>(placeCount)), itemBytes(bytesEach),
		  // behind the places: int32 unknown, first place in use minus 1, items in use, number of the first
		  before(LoadWord(firstPlace + placeCount * bytesEach + 4) - LoadWord(firstPlace + placeCount * bytesEach + 12) + 1)
	{
	}

	// Where an item is. When its number is from before the ring's start, which the game never has, badNumber is set.
	const uint8_t *
	Find(const int32_t number, bool &badNumber) const
	{
		const int32_t place = static_cast<int32_t>(static_cast<uint32_t>(number) + before) % count;
		badNumber |= place < 0;
		return places + static_cast<uint32_t>(place < 0 ? 0 : place) * itemBytes;
	}

  private:
	const uint8_t *places;
	int32_t count;
	uint32_t itemBytes;
	uint32_t before;
};

constexpr uint32_t PointCount = 64; // places in each ring of the plan
constexpr uint32_t PointBytes = 16; // x, y, z and one more
constexpr uint32_t PointsUsed = 0x408; // int32 in the ring of points: items in use
constexpr uint32_t PointsFirst = 0x40C; // int32, number of the first

constexpr uint32_t LimitCount = 8;
constexpr uint32_t LimitBytes = 32;
constexpr uint32_t LimitSpeed = 28; // float

// A road surface: a flat piece of road with a border on each side, and two more to its neighbors. Offsets in bytes, all x, y, z.
constexpr uint32_t SurfaceCount = 128;
constexpr uint32_t SurfaceBytes = 176;
constexpr uint32_t SurfaceStart = 0x00; // a point on its first border and on one side
constexpr uint32_t SurfaceOtherSide = 0x10;
constexpr uint32_t SurfaceUp = 0x40; // the directions the planes look at
constexpr uint32_t SurfaceToNext = 0x50;
constexpr uint32_t SurfaceToLast = 0x60;
constexpr uint32_t SurfaceSide = 0x70;
constexpr uint32_t SurfaceSide2 = 0x80;
constexpr uint32_t SurfacesUsed = 0x5808; // int32 in the ring of surfaces
constexpr uint32_t SurfacesFirst = 0x580C;

// The planner's curves, from function 0x39C8. Offsets in bytes.
constexpr uint32_t CurvesMoved = 0x4E80; // a bit for each point from the one behind the car on: it has moved
constexpr uint32_t CurvesFirst = 0x4E90; // for each passage c0 to c3, 16 bytes each: c0 t^3 + c1 t^2 + c2 t + c3
constexpr uint32_t CurveBytes = 64;
constexpr uint32_t CurvesBytes = CurvesFirst + PointCount * CurveBytes;

constexpr int32_t MostSteps = 6; // in a passage. The game has a table with room for so many.

// The blocks the hook was given.
struct Blocks
{
	const uint8_t *planner;
	const uint8_t *car;
	uint8_t *plan;
	uint8_t *curves;
};

// Where the line is at a step and where it goes.
struct Step
{
	Vector3 place;
	Vector3 direction;
};

// ---- measuring --------------------------------------------------------------------------------------------------

class RoadMeasure
{
  public:
	explicit RoadMeasure(const Blocks &given)
		: blocks(given), planner(given.planner), car(given.car),
		  points(given.plan + PlanPoints, PointCount, PointBytes), pointSurfaces(given.plan + PlanSurfaces, PointCount, FloatBytes),
		  pointLimits(given.plan + PlanLimits, PointCount, FloatBytes), limits(given.planner + PlannerLimits, LimitCount, LimitBytes),
		  surfaces(given.planner + PlannerSurfaces, SurfaceCount, SurfaceBytes), surfaceMarks(given.planner + PlannerSurfaceMarks, SurfaceCount, 1)
	{
	}

	bool Measure();
	void Store() const;

  private:
	// Some pieces that were measured, one after the other.
	struct Span
	{
		uint32_t first;
		uint32_t count;
	};

	Vector3 Load(const uint8_t *from);
	Vector3 PointAt(int32_t number);
	int32_t SurfaceAt(int32_t point);
	bool IsBehind(const uint8_t *anchor, const uint8_t *normal, const Vector3 &place);
	bool FindSurface(int32_t one, int32_t other, const Vector3 &place);
	bool HasMoved(int32_t place) const;
	bool PassageMoved(int32_t passage) const;
	Step OnCurve(int32_t passage, float part);
	void MeasureCar(Piece &piece);
	void MeasurePiece(const Step &last, const Step &now, Piece &piece);
	void SetGrip(const Vector3 &up, Piece &piece);
	bool MeasurePassage(int32_t passage, int32_t steps, bool follows, Piece *to);

	Blocks blocks;
	Reader planner;
	Reader car;
	Ring points;
	Ring pointSurfaces;
	Ring pointLimits;
	Ring limits;
	Ring surfaces;
	Ring surfaceMarks;

	int32_t nextPoint = 0; // the first one ahead of the car
	int32_t endPoint = 0; // the one after the last
	int32_t surface = 0; // the number of the one found last
	int32_t surfaceFrom = 0; // the one to look from, together with that of the point ahead
	Step before = {}; // the last step
	float pitch = 0.0f; // the angle between its direction and straight up
	bool odd = false; // a number that is not for us, see mnc_driver_plan.h

	uint32_t pieceCount = 0;
	uint32_t firstPiece = 0;
	int32_t passagesDone = 0;
	uint32_t spanCount = 0;
	std::array<Span, PointCount> spans = {};
	std::array<Piece, MostPieces> pieces;
};

// Reads a place or a direction and notes an odd number in it.
Vector3
RoadMeasure::Load(const uint8_t *from)
{
	const __m128i values = SwapBytes(_mm_loadu_si128(reinterpret_cast<const __m128i *>(from)));
	// the fourth number is not always one
	const __m128i three = _mm_and_si128(values, _mm_setr_epi32(-1, -1, -1, 0));
	odd |= _mm256_testz_si256(FindOdd(_mm256_castsi128_si256(three)), _mm256_setr_epi32(-1, -1, -1, 0, 0, 0, 0, 0)) == 0;
	std::array<float, 4> all;
	_mm_storeu_ps(all.data(), _mm_castsi128_ps(three));
	return {all[0], all[1], all[2]};
}

// A way point of the line.
Vector3
RoadMeasure::PointAt(const int32_t number)
{
	return Load(points.Find(number, odd));
}

// The number of the road surface under a way point.
int32_t
RoadMeasure::SurfaceAt(const int32_t point)
{
	return static_cast<int32_t>(LoadWord(pointSurfaces.Find(point, odd))) >> 1;
}

// Whether a place is behind a plane through a point, or on it.
bool
RoadMeasure::IsBehind(const uint8_t *anchor, const uint8_t *normal, const Vector3 &place)
{
	constexpr float Tiny = 0x1.0c6f7ap-20f; // 0.000001
	return Tiny > DotFromX(Load(normal), place - Load(anchor));
}

// Finds the surface under a place, between those of two points, from the one found last. It goes by halves: is the place past the
// border to the next surface, or before the one to the last? False when this does not end, for the
// translated code to sort out.
// mnc: planner 0x948.
bool
RoadMeasure::FindSurface(const int32_t one, const int32_t other, const Vector3 &place)
{
	const int32_t first = planner.Integer(SurfacesFirst);
	const int32_t used = planner.Integer(SurfacesUsed);
	int32_t low = std::max(std::min(one, other), first);
	int32_t high = std::min(std::max(one, other), first + used - 2);
	surface = low > surface ? low : std::min(surface, high);
	for (uint32_t turn = 0; turn < SurfaceCount; turn++)
	{
		if (low == high)
		{
			return true;
		}
		while (surface <= high)
		{
			const uint8_t *const here = surfaces.Find(surface, odd);
			if (IsBehind(surfaces.Find(surface + 1, odd) + SurfaceStart, here + SurfaceToNext, place))
			{
				high = surface;
				break;
			}
			if (surface >= high)
			{
				return true;
			}
			low = surface + 1;
			surface += (high - surface + 1) / 2;
		}
		while (surface >= low)
		{
			const uint8_t *const here = surfaces.Find(surface, odd);
			if (IsBehind(here + SurfaceStart, here + SurfaceToLast, place))
			{
				low = surface;
				break;
			}
			if (surface <= low)
			{
				return true;
			}
			high = surface - 1;
			surface -= (surface - low + 1) / 2;
		}
	}
	return false;
}

// Whether a point has moved, by its place in the line. The one behind the car is 0.
bool
RoadMeasure::HasMoved(const int32_t place) const
{
	const uint32_t bit = static_cast<uint32_t>(place);
	return ((LoadWord(blocks.curves + CurvesMoved + (bit >> 5) * FloatBytes) >> (bit & 31)) & 1) != 0;
}

// The curve of a passage goes by the points at its ends and one more on each side.
bool
RoadMeasure::PassageMoved(const int32_t passage) const
{
	const int32_t place = passage - nextPoint;
	const int32_t last = endPoint - nextPoint;
	return HasMoved(std::max(place, 0)) || HasMoved(place + 1) || HasMoved(std::min(place + 2, last)) || HasMoved(std::min(place + 3, last));
}

// Where the line is after a part of a passage, 0 to 1.
Step
RoadMeasure::OnCurve(const int32_t passage, const float part)
{
	const uint8_t *const curve = blocks.curves + CurvesFirst + static_cast<uint32_t>(passage - nextPoint + 1) * CurveBytes;
	const Vector3 c0 = Load(curve);
	const Vector3 c1 = Load(curve + 16);
	const Vector3 c2 = Load(curve + 32);
	const Vector3 c3 = Load(curve + 48);
	const float square = part * part;
	const float cube = part * square;
	const auto place = [=](const float a, const float b, const float c, const float d)
	{
		return WithoutSignOfZero(MultiplyAdd(part, c, MultiplyAdd(cube, a, square * b)) + d);
	};
	const auto direction = [square, twice = part + part](const float a, const float b, const float c)
	{
		return MultiplyAdd(a, square * 3.0f, b * twice) + c;
	};
	return {{place(c0.x, c1.x, c2.x, c3.x), place(c0.y, c1.y, c2.y, c3.y), place(c0.z, c1.z, c2.z, c3.z)},
		{direction(c0.x, c1.x, c2.x), direction(c0.y, c1.y, c2.y), direction(c0.z, c1.z, c2.z)}};
}

// How far a surface pulls a car to the side that goes in a direction, before the gravity.
float
SlopeAcross(const Vector3 &up, const Vector3 &direction)
{
	return MultiplyAdd(-up.z, direction.x, up.x * direction.z);
}

// The first piece: where the car is now.
void
RoadMeasure::MeasureCar(Piece &piece)
{
	constexpr float Tiny = 0x1.0c6f7ap-20f;
	const Vector3 up = Load(surfaces.Find(surface, odd) + SurfaceUp);
	const float gravity = planner(PlannerGravity);
	const float topSpeed = car(CarTopSpeed);
	pitch = AngleBetween(before.direction.y, DotFromY(before.direction, before.direction));
	piece = {};
	piece.bendLimit = topSpeed;
	piece.tableLimit = topSpeed;
	piece.along = WithoutSignOfZero(before.direction.y * gravity);
	piece.across = WithoutSignOfZero(SlopeAcross(up, before.direction) * gravity);
	piece.grip = WithoutSignOfZero(car(CarGrip) * AtLeast(up.y, Tiny));
	piece.climb = before.direction.y;
	piece.height = before.place.y;
	piece.secondCost = 1.0f;
	piece.marginMark = -1.0f;
}

// What a piece is like, from the step before it to the one at its end.
void
RoadMeasure::MeasurePiece(const Step &last, const Step &now, Piece &piece)
{
	const Vector3 up = Load(surfaces.Find(surface, odd) + SurfaceUp);
	const float gravity = planner(PlannerGravity);
	const Vector3 &direction = now.direction;

	const float pitchBefore = pitch;
	const float flat = MultiplyAdd(direction.y, direction.y, direction.x * direction.x) + direction.z * direction.z;
	pitch = AngleBetween(direction.y, flat);

	const Vector3 way = now.place - last.place;
	const float waySquare = DotFromY(way, way);
	float length = 0x1.0c6f7ap-20f; // 0.000001
	float inverse = 0x1.7d784p26f; // 100000000
	if (!(0.0f > waySquare - Negligible))
	{
		inverse = Divide(1.0f, SquareRoot(waySquare));
		length = inverse * waySquare;
	}

	// The bend, seen from above.
	const float side = MultiplyAdd(direction.x, last.direction.z, -(direction.z * last.direction.x));
	const float ahead = MultiplyAdd(direction.x, last.direction.x, direction.z * last.direction.z);
	const float squareBefore = MultiplyAdd(last.direction.x, last.direction.x, last.direction.z * last.direction.z);
	const float squareNow = direction.x * direction.x + direction.z * direction.z;
	const float yaw = (0.0f > side ? -1.0f : 1.0f) * AngleBetween(ahead, squareBefore * squareNow);

	float turn = pitch - pitchBefore;
	if (turn - Pi > 0.0f)
	{
		turn -= Pi + Pi;
	}
	if (0.0f > turn + Pi)
	{
		turn += Pi + Pi;
	}

	piece.length = length;
	piece.bend = WithoutSignOfZero(yaw * inverse);
	piece.unload = WithoutSignOfZero(-turn * inverse);
	piece.along = WithoutSignOfZero(direction.y * gravity);
	piece.across = WithoutSignOfZero(SlopeAcross(up, direction) * gravity);
	piece.climb = direction.y;
	piece.height = now.place.y;
	piece.secondCost = 1.0f;
	SetGrip(up, piece);
}

// The grip on a piece and the speed for its bend.
void
RoadMeasure::SetGrip(const Vector3 &up, Piece &piece)
{
	constexpr float Tiny = 0x1.0c6f7ap-20f;
	const float bend = std::fabs(piece.bend);
	const float slightEnd = car(CarSlightEnd);
	const bool slight = slightEnd > bend;
	const float place = slight ? bend * car(CarSlightStep) : (bend - slightEnd) * car(CarSharpStep);
	odd |= 0.0f > place;
	const uint32_t entry = static_cast<uint32_t>(_mm_cvttss_si32(_mm_set_ss(Lower(AtLeast(place, 0.0f), LastBend))));
	const uint32_t table = (slight ? CarSlightBends : CarSharpBends) + entry * FloatBytes;
	const float low = car(table);
	const float speed = AtLeast(MultiplyAdd(place - static_cast<float>(entry), car(table + FloatBytes) - low, low), 0.0f);
	const float factor = planner(PlannerBendSpeed);
	piece.tableLimit = WithoutSignOfZero(speed * factor);

	const bool gripCounts = !(0.0f > bend - car(CarGripBend));
	piece.grip = car(CarGrip);
	if (gripCounts)
	{
		piece.grip = WithoutSignOfZero(Lower(speed * speed * bend, piece.grip) * AtLeast(up.y, Tiny));
	}

	// The road takes weight off the wheels on a crest, more so the faster the car: at what speed is the grip used up?
	piece.bendLimit = piece.tableLimit;
	if (gripCounts)
	{
		const float needed = AtLeast(MultiplyAdd(piece.grip * piece.unload, planner(PlannerUnloadFactor), bend), Tiny);
		odd |= !IsDivisor(needed) || 0.0f > piece.grip;
		piece.bendLimit = Lower(piece.tableLimit, WithoutSignOfZero(factor * SquareRootOrZero(piece.grip * Divide(1.0f, needed))));
	}
}

// Measures the pieces of one passage. follows: there is another passage behind it. False when it is not for us.
bool
RoadMeasure::MeasurePassage(const int32_t passage, const int32_t steps, const bool follows, Piece *to)
{
	const float stepPart = Divide(1.0f, static_cast<float>(steps));
	float number = 1.0f;
	for (int32_t step = 0; step < steps; step++, number += 1.0f)
	{
		const bool atPoint = step == steps - 1;
		Step now;
		if (atPoint && follows)
		{
			now.place = PointAt(passage + 1);
			now.direction = PointAt(passage + 2) - PointAt(passage);
			surface = SurfaceAt(passage + 1);
		}
		else
		{
			now = OnCurve(passage, number * stepPart);
			if (!FindSurface(surfaceFrom, SurfaceAt(passage + 1), now.place))
			{
				return false;
			}
		}
		now.direction = Normalized(now.direction);
		surfaceFrom = surface;
		Piece &piece = to[step];
		MeasurePiece(before, now, piece);
		piece.limit = -1.0f;
		piece.marginMark = -1.0f;
		if (atPoint)
		{
			if ((LoadWord(pointSurfaces.Find(passage + 1, odd)) & 1) != 0)
			{
				piece.marginMark = 1.0f;
			}
			const int32_t limit = static_cast<int32_t>(LoadWord(pointLimits.Find(passage + 1, odd)));
			if (limit != -1)
			{
				piece.limit = LoadFloat(limits.Find(limit, odd) + LimitSpeed);
			}
		}
		if ((*surfaceMarks.Find(surface, odd) & 0x80) != 0)
		{
			const uint8_t *const here = surfaces.Find(surface, odd);
			if (!IsBehind(here + SurfaceStart, here + SurfaceSide, now.place) || !IsBehind(here + SurfaceOtherSide, here + SurfaceSide2, now.place))
			{
				piece.secondCost += planner(PlannerBesideCost);
			}
		}
		before = now;
	}
	return true;
}

// Goes along the line. Not inline: the results have to be done before the caller looks at the processor's marks.
[[gnu::noinline]] bool
RoadMeasure::Measure()
{
	const Reader plan(blocks.plan);
	const int32_t steps = planner.Integer(PlannerSteps);
	nextPoint = plan.Integer(PlanNextPoint);
	const int32_t allPoints = plan.Integer(PointsFirst) + plan.Integer(PointsUsed);
	// How far to look ahead. A number below 0 stands for all of it, and as one without a sign it is larger than any other.
	const uint32_t mostPoints = LoadWord(blocks.planner + PlannerMostPoints);
	const int32_t passages = static_cast<int32_t>(std::min(static_cast<uint32_t>(allPoints - nextPoint), mostPoints)); // with the one the car is in
	endPoint = nextPoint + passages;
	const float stepLength = planner(PlannerStepLength);
	if (steps < 1 || 2 * steps > MostSteps || allPoints <= nextPoint || passages < 1 || passages >= static_cast<int32_t>(PointCount) || !IsDivisor(stepLength))
	{
		return false;
	}
	pieceCount = static_cast<uint32_t>((passages + 1) * steps + 1);
	if (pieceCount > MostPieces)
	{
		return false;
	}

	// The passage the car is in gets steps by its length, up to twice as many as the others.
	const Vector3 first = PointAt(nextPoint) - PointAt(nextPoint - 1);
	const float length = SquareRootOrZero(DotFromY(first, first));
	const int32_t wanted = _mm_cvttss_si32(_mm_set_ss(Divide(length * static_cast<float>(steps), stepLength) + 0.5f));
	const int32_t firstSteps = wanted > 0 ? std::min(wanted, 2 * steps) : 1;
	firstPiece = static_cast<uint32_t>(2 * steps - firstSteps);

	surface = SurfaceAt(nextPoint - 1);
	surfaceFrom = surface;
	before = {Load(blocks.planner + PlannerPlace), Load(blocks.planner + PlannerDirection)};
	MeasureCar(pieces[firstPiece]);

	bool known = true; // before is the end of the last passage
	uint32_t index = firstPiece + 1;
	for (int32_t passage = nextPoint - 1; passage < endPoint - 1; passage++)
	{
		const int32_t stepsHere = passage < nextPoint ? firstSteps : steps;
		if (PassageMoved(passage))
		{
			if (!known)
			{
				before = {PointAt(passage), PointAt(passage + 1) - PointAt(passage - 1)};
				pitch = AngleBetween(before.direction.y, DotFromY(before.direction, before.direction));
				surfaceFrom = SurfaceAt(passage);
			}
			if (!MeasurePassage(passage, stepsHere, passage < endPoint - 2, &pieces[index]))
			{
				return false;
			}
			spans[spanCount++] = {index, static_cast<uint32_t>(stepsHere)};
			passagesDone++;
			known = true;
		}
		else
		{
			known = false;
		}
		index += static_cast<uint32_t>(stepsHere);
	}
	return !odd && !planner.FoundOdd() && !car.FoundOdd();
}

// Writes a piece to the plan, without its speed, which is not known yet, and for the car's own also without its limit.
void
StorePiece(uint8_t *to, const Piece &piece, const bool withLimit)
{
	const __m256i swap = _mm256_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12,
		3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
	const uint8_t *const from = reinterpret_cast<const uint8_t *>(&piece);
	const uint32_t start = withLimit ? offsetof(Piece, limit) : offsetof(Piece, bendLimit);
	// two times eight numbers that overlap
	for (const uint32_t offset : {start, static_cast<uint32_t>(sizeof(Piece) - sizeof(__m256i))})
	{
		const __m256i values = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(from + offset));
		_mm256_storeu_si256(reinterpret_cast<__m256i *>(to + offset), _mm256_shuffle_epi8(values, swap));
	}
}

// Writes what was found to the plan.
void
RoadMeasure::Store() const
{
	uint8_t *const to = blocks.plan + PlanPieces;
	StorePiece(to + firstPiece * sizeof(Piece), pieces[firstPiece], false);
	for (uint32_t span = 0; span < spanCount; span++)
	{
		for (uint32_t index = spans[span].first; index < spans[span].first + spans[span].count; index++)
		{
			StorePiece(to + index * sizeof(Piece), pieces[index], true);
		}
	}
	StoreWord(blocks.plan + PlanPieceCount, pieceCount);
	StoreWord(blocks.plan + PlanFirstPiece, firstPiece);
	StoreWord(blocks.plan + PlanPassagesDone, LoadWord(blocks.plan + PlanPassagesDone) + static_cast<uint32_t>(passagesDone));
	StoreWord(blocks.curves + CurvesMoved, 0); // the game does so for the first 32 points only
}

// ---- the curves ---------------------------------------------------------------------------------------------------

// The registers of the loop that makes them.
enum CurveRegister : int
{
	RegStack = 1,
	RegRingFirst = 13, // int32, number of the first point in the plan's ring
	RegRingStart = 14, // int32, first place in use minus 1
	RegCurveOffset = 50, // from the first curve
	RegPoints = 51, // address of the ring
	RegCurves = 52, // address of the first curve
	RegPassage = 53, // int32, the number of the point the passage starts at
	RegLastPassage = 54, // int32
	RegCurveNumber = 55, // counts along
	RegThreeWords = 57, // a mask: x, y, z
};

constexpr uint32_t FactorTable = 0x8C10; // in the planner's own data: for c0 to c3 the factors of the four points, 16 bytes each
constexpr uint32_t PointsKept = 0x30; // on the stack: the first three points of the passage, 16 bytes each
constexpr uint32_t CurvePoints = 4;
constexpr float LargestUsual = 0x1p127f; // a result beyond may have been too large for a float

// Whether all numbers in eight are the same to us and to the SPU.
bool
AreOrdinary(const __m256 values)
{
	const __m256i odd = FindOdd(_mm256_castps_si256(values));
	return _mm256_testz_si256(odd, odd) != 0;
}

// Makes curves until only the last one of the loop is left or a number is not for us. Returns how many.
[[gnu::noinline]] uint32_t
MakeCurves(const spu_context *ctx, const uint32_t most)
{
	const uint8_t *const ring = LocalStore(ctx, Word(ctx, RegPoints));
	uint8_t *const kept = LocalStore(ctx, Word(ctx, RegStack) + PointsKept);
	uint8_t *const curves = LocalStore(ctx, Word(ctx, RegCurves) + Word(ctx, RegCurveOffset));
	const uint32_t firstPlace = Word(ctx, RegPassage) + 2 - Word(ctx, RegRingFirst) + Word(ctx, RegRingStart) + 1;
	const __m128 threeWords = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0));
	const __m256 noSign = _mm256_setzero_ps();
	const auto twice = [](const __m128 values)
	{ return _mm256_set_m128(values, values); };

	// The factors of each point: for c0 and c1, and for c2 and c3.
	__m256 firstFactors[CurvePoints];
	__m256 lastFactors[CurvePoints];
	std::array<std::array<float, 4>, CurvePoints> table;
	bool usable = true;
	for (uint32_t row = 0; row < CurvePoints; row++)
	{
		const __m128 factors = LoadVector(ctx->ls + FactorTable + row * VectorBytes);
		usable = usable && AreOrdinary(twice(factors));
		_mm_storeu_ps(table[row].data(), factors);
	}
	for (uint32_t point = 0; point < CurvePoints; point++)
	{
		firstFactors[point] = _mm256_set_m128(_mm_set1_ps(table[1][point]), _mm_set1_ps(table[0][point]));
		lastFactors[point] = _mm256_set_m128(_mm_set1_ps(table[3][point]), _mm_set1_ps(table[2][point]));
	}
	__m256 points[CurvePoints];
	for (uint32_t point = 0; point < CurvePoints - 1; point++)
	{
		points[point] = twice(LoadVector(kept + point * VectorBytes));
		usable = usable && AreOrdinary(points[point]);
	}
	if (!usable)
	{
		return 0;
	}

	uint32_t made = 0;
	for (; made < most; made++)
	{
		const uint8_t *const next = ring + (firstPlace + made) % PointCount * PointBytes;
		points[3] = twice(_mm_and_ps(LoadVector(next), threeWords));
		const auto sum = [&points](const __m256 *factors)
		{
			const __m256 two = _mm256_fmadd_ps(points[0], factors[0], _mm256_mul_ps(points[1], factors[1]));
			return _mm256_fmadd_ps(points[3], factors[3], _mm256_fmadd_ps(points[2], factors[2], two));
		};
		const __m256 firstTwo = _mm256_add_ps(sum(firstFactors), noSign);
		const __m256 lastTwo = _mm256_add_ps(sum(lastFactors), noSign);
		const __m256 largest = _mm256_max_ps(_mm256_max_ps(firstTwo, lastTwo), _mm256_sub_ps(noSign, _mm256_min_ps(firstTwo, lastTwo)));
		if (!AreOrdinary(points[3]) || _mm256_movemask_ps(_mm256_cmp_ps(largest, _mm256_set1_ps(LargestUsual), _CMP_GE_OQ)) != 0)
		{
			break;
		}
		// The fourth word of each vector is not the curve's.
		uint8_t *const curve = curves + made * CurveBytes;
		const __m128 vectors[] = {_mm256_castps256_ps128(firstTwo), _mm256_extractf128_ps(firstTwo, 1),
			_mm256_castps256_ps128(lastTwo), _mm256_extractf128_ps(lastTwo, 1)};
		for (uint32_t vector = 0; vector < std::size(vectors); vector++)
		{
			uint8_t *const to = curve + vector * VectorBytes;
			const uint32_t fourth = LoadWord(to + 3 * FloatBytes);
			StoreVector(to, vectors[vector]);
			StoreWord(to + 3 * FloatBytes, fourth);
		}
		points[0] = points[1];
		points[1] = points[2];
		points[2] = points[3];
	}
	for (uint32_t point = 0; made > 0 && point < CurvePoints - 1; point++)
	{
		StoreVector(kept + point * VectorBytes, _mm256_castps256_ps128(points[point]));
	}
	return made;
}

} // namespace

// mnc: planner 0x3D20, the start of the body of the loop over the passages, in function 0x39C8. Always returns 0, see above.
int
mnc_driver_road_curves(spu_context *ctx)
{
	const int32_t passage = static_cast<int32_t>(Word(ctx, RegPassage));
	const int32_t most = static_cast<int32_t>(Word(ctx, RegLastPassage)) - passage - 1; // not the last one
	const int32_t firstPlace = passage + 3 - static_cast<int32_t>(Word(ctx, RegRingFirst)) + static_cast<int32_t>(Word(ctx, RegRingStart));
	const uint32_t firstCurve = Word(ctx, RegCurves) + Word(ctx, RegCurveOffset);
	const uint32_t *const mask = ctx->gpr[RegThreeWords]._u32;
	const bool maskIsUsual = (mask[0] & mask[1] & mask[2]) == ~0U && mask[3] == 0;
	const bool blocksAreUsual = IsBlock(Word(ctx, RegPoints), PointCount * PointBytes) && IsBlock(Word(ctx, RegStack), PointsKept + CurvePoints * VectorBytes);
	if (!Enabled() || most < 1 || most > static_cast<int32_t>(PointCount) || firstPlace < 0 || !maskIsUsual || !blocksAreUsual || !IsBlock(firstCurve, static_cast<uint32_t>(most) * CurveBytes))
	{
		return 0;
	}
	spu_float_rz_enter();
	const uint32_t made = MakeCurves(ctx, static_cast<uint32_t>(most));
	AddToAllWords(ctx, RegPassage, made);
	AddToAllWords(ctx, RegCurveNumber, made);
	AddToAllWords(ctx, RegCurveOffset, made * CurveBytes);
	return 0;
}

// mnc: planner 0x46D0, r3 = planner, r4 = car, r5 = plan, r6 = curves.
int
mnc_driver_road_measure(spu_context *ctx)
{
	const uint32_t planner = Word(ctx, 3);
	const uint32_t car = Word(ctx, 4);
	const uint32_t plan = Word(ctx, 5);
	const uint32_t curves = Word(ctx, 6);
	const bool blocksAreUsual = IsBlock(planner, PlannerBytes) && IsBlock(car, CarBytes) && IsBlock(plan, PlanBytes) && IsBlock(curves, CurvesBytes);
	if (!Enabled() || !blocksAreUsual)
	{
		return 0;
	}
	spu_float_rz_enter();
	const ResultWatch watch;
	RoadMeasure road({LocalStore(ctx, planner), LocalStore(ctx, car), LocalStore(ctx, plan), LocalStore(ctx, curves)});
	if (!road.Measure() || !watch.AllFit())
	{
		return 0;
	}
	road.Store();
	return 1;
}
