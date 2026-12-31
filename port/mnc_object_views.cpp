// mnc: which views see an object. A native version of the visibility test in one of the game's SPU jobs.
//
// What the game does. Before a frame is drawn, SPU job 0x5452 (EBOOT 0x00A41800) asks for every object in range which of the
// frame's views need it: the main view, the two halves of a second one, a third one, the four parts of the shadow map. The answer is a halfword
// with a bit for each. An object is a box; most questions are asked of the sphere around it. The main view also asks whether
// one of a list of hulls hides the box.
//
// Why replace the test. It runs for every object in every frame and is all short vector sums. As translated code it was 3 % of all CPU
// time in a race (measured 2026-12-30): each step loads 16 bytes, turns them and puts them back, and the numbers the test
// needs are written to the local store on the way.
//
// How it is hooked. The lifter asks mnc_object_views_entry at the start of the function at LS 0x16B0 (spu_lifter.py --native-entry).
// Two rare questions, the sphere against the hulls and the smallest size in the third view, are left to the translated
// function: the hook finds that out before it has changed anything. The answers are the same as the SPU's bit for bit, since all sums are done in its order and with its rounding.
//
// MNC_OBJECT_VIEWS picks what the hook does.
//   unset     the native test
//   0         the translated one
//   compare   both, and the game gets the translated one's answer. Totals go to stderr every ComparisonReport objects.
// SPURS_AB=oviews switches between native and translated within one run (libs/spurs/cellSpurs.c).

#include "mnc_spu_math.h"

#include <spu_context.h>

#include <immintrin.h>

#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// The hooks the translated job calls.
extern "C" int mnc_object_views_entry(spu_context *ctx);
extern "C" void mnc_object_views_exit(const spu_context *ctx);

// Nonzero while a comparison run wants the translated test.
extern "C" volatile int g_spu_object_views_off;

namespace
{

constexpr uint32_t LocalStoreMask = 0x3FFF0; // addresses of 16-byte words

// The bits of the answer, and of the halfword that says which are wanted. What a view is for is a guess for the reflections.
enum ViewBit : uint32_t
{
	SeenByMainView = 0x0002,
	SeenBySecondFront = 0x0004, // mnc: guess, reflections: the half in front of the plane
	SeenBySecondBack = 0x0008,
	SeenByShadow0 = 0x0010, // the first of four
	NearForMainView = 0x0100, // nearer than the limits at LimitsNear
	NearOnTheGround = 0x0200, // nearer than the limits at LimitsFlat, the height left out
	SeenByThirdView = 0x0400,
	MiddleForMainView = 0x0800, // nearer than the limits at LimitsMiddle
};
constexpr uint32_t BitsPassedOn = 0xF4FC; // of the wanted ones, before any test
constexpr uint32_t ShadowBits = 0x00F0;
constexpr uint32_t AnswerBits = 0xFFFF;

// Offsets in the view block, which register 3 points to.
enum ViewOffset : uint32_t
{
	Eye = 0x000, // x, y, z in meters
	MainView = 0x010, // a frustum block
	SecondView = 0x3F0, // a frustum block
	ThirdView = 0x7D0, // a frustum block
	SecondViewPlane = 0xBB0, // x, y, z, distance: between its two halves
	LightDirection = 0xC00, // x, y, z
	LimitsShadow = 0xC10, // four distances in meters each
	LimitsSecond = 0xC20,
	LimitsFlat = 0xC30,
	LimitsNear = 0xC50,
	LimitsMiddle = 0xC60,
	SmallestArea = 0xC74, // float: smaller objects are not in the third view. 0: all are
	BoxAgainstHulls = 0xC78, // byte: 1 the box is tested, 0 the sphere
	ShadowViews = 0xC80, // four frustum blocks, for SeenByShadow0 and up
	Wanted = 0x1C00, // halfword of ViewBit
	MainViewPlanes = 0x1C02, // byte: 1 the main view's own planes are tested too
	HullCount = 0x1C04, // word
	Hulls = 0x1C0C, // word: local store address
	HullList = 0x1C18, // words: numbers of the hulls
};

// Offsets in a frustum block.
constexpr uint32_t FrustumBlockBytes = 0x3E0;
constexpr uint32_t FrustumPlanes = 0x360; // twice 0x40 bytes: x of four planes, y, z, distance
constexpr uint32_t FrustumPlaneGroupBytes = 0x40;
constexpr uint32_t ShadowPlanes = 0x300; // three planes of x, y, z, distance

// Offsets in a hull, and in the first of them the main view's own six planes.
constexpr uint32_t HullBytes = 400;
constexpr uint32_t HullCorners = 0x40; // words: which corner of the box to ask, for each plane
constexpr uint32_t HullPlanes = 0x80; // x, y, z, distance each
constexpr uint32_t HullPlaneCount = 0x180; // word
constexpr int32_t PlanesAtOnce = 4;
constexpr uint32_t OwnPlaneCorners = 0x00; // words
constexpr uint32_t OwnPlanes = 0x80;

constexpr uint32_t VectorBytes = 16;
constexpr int AllLanes = 0xF;
constexpr int LanesPerVector = 4;
constexpr int CornerCount = 8;

constexpr uint64_t ComparisonReport = 2000000;

// Reads the game's data out of a local store. Its numbers are big endian.
class Store
{
  public:
	explicit Store(const uint8_t *const from) : bytes(from)
	{
	}

	__m128
	Vector(const uint32_t address) const
	{
		const __m128i swapped = _mm_load_si128(reinterpret_cast<const __m128i *>(bytes + (address & LocalStoreMask)));
		return _mm_castsi128_ps(_mm_shuffle_epi8(swapped, _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12)));
	}

	uint32_t
	Word(const uint32_t address) const
	{
		uint32_t word;
		memcpy(&word, bytes + (address & (LocalStoreMask | 0xC)), sizeof(word));
		return __builtin_bswap32(word);
	}

	float
	Float(const uint32_t address) const
	{
		return std::bit_cast<float>(Word(address));
	}

	uint8_t
	Byte(const uint32_t address) const
	{
		return bytes[address & (LocalStoreMask | 0xF)];
	}

  private:
	const uint8_t *bytes;
};

struct Sphere
{
	float x, y, z;
	float radius;
};

struct Answer
{
	bool known; // false: a question for the translated function
	uint32_t bits;
};

// a * b + c, rounded once.
inline float
MultiplyAdd(const float a, const float b, const float c)
{
	return _mm_cvtss_f32(_mm_fmadd_ss(_mm_set_ss(a), _mm_set_ss(b), _mm_set_ss(c)));
}

// One of a vector's four numbers.
inline float
Lane(const __m128 vector, const int lane)
{
	alignas(VectorBytes) float lanes[LanesPerVector];
	_mm_store_ps(lanes, vector);
	return lanes[lane];
}

// The sphere around a box. mnc: job LS 0xEE8.
Sphere
SphereAround(const __m128 smallest, const __m128 largest)
{
	const __m128 middle = _mm_mul_ps(_mm_add_ps(smallest, largest), _mm_set1_ps(0.5f));
	const __m128 half = _mm_sub_ps(middle, smallest);
	const float halfX = Lane(half, 0);
	const float halfY = Lane(half, 1);
	const float halfZ = Lane(half, 2);
	const float square = MultiplyAdd(halfZ, halfZ, MultiplyAdd(halfX, halfX, halfY * halfY));
	return {Lane(middle, 0), Lane(middle, 1), Lane(middle, 2), SpuMath::SquareRootOrZero(square)};
}

// The square root of a square, in the way the job takes it for distances.
inline float
Distance(const float square)
{
	return square == 0.0f ? 0.0f : square * SpuMath::InverseSquareRoot(square);
}

// True when all four limits are larger than the value.
inline bool
AllOver(const __m128 limits, const float value)
{
	return _mm_movemask_ps(_mm_cmpgt_ps(limits, _mm_set1_ps(value))) == AllLanes;
}

// True when all four limits are smaller than the value.
inline bool
AllUnder(const __m128 limits, const float value)
{
	return _mm_movemask_ps(_mm_cmplt_ps(limits, _mm_set1_ps(value))) == AllLanes;
}

// Whether any of a sphere is within the eight planes of the frustum block at address. mnc: job LS 0x1C8.
bool
IsInFrustum(const Store &store, const uint32_t address, const Sphere &sphere)
{
	const uint32_t first = address + FrustumPlanes;
	const uint32_t second = first + FrustumPlaneGroupBytes;
	const auto both = [&store, first, second](const uint32_t offset)
	{ return _mm256_set_m128(store.Vector(second + offset), store.Vector(first + offset)); };
	__m256 side = _mm256_fmadd_ps(_mm256_set1_ps(sphere.z), both(2 * VectorBytes), both(3 * VectorBytes));
	side = _mm256_fmadd_ps(_mm256_set1_ps(sphere.y), both(VectorBytes), side);
	side = _mm256_fmadd_ps(_mm256_set1_ps(sphere.x), both(0), side);
	return _mm256_movemask_ps(_mm256_cmp_ps(_mm256_set1_ps(0.0f - sphere.radius), side, _CMP_GT_OQ)) == 0;
}

// Whether what a sphere casts a shadow on lies outside the main view, so that nobody would see it. mnc: job LS 0x1280 and 0x11F0.
bool
ShadowIsOutside(const Store &store, const uint32_t view, const Sphere &sphere)
{
	const __m128 light = store.Vector(view + LightDirection);
	const float lightX = Lane(light, 0);
	const float lightY = Lane(light, 1);
	const float lightZ = Lane(light, 2);
	for (uint32_t number = 0; number < 3; number++)
	{
		const __m128 plane = store.Vector(view + MainView + ShadowPlanes + number * VectorBytes);
		const float planeX = 0.0f - Lane(plane, 0);
		const float planeY = 0.0f - Lane(plane, 1);
		const float planeZ = 0.0f - Lane(plane, 2);
		const float along = MultiplyAdd(lightZ, planeZ, MultiplyAdd(lightX, planeX, lightY * planeY));
		if (!(along > 0.0f))
		{
			continue;
		}
		const float height = MultiplyAdd(planeZ, sphere.z, MultiplyAdd(planeY, sphere.y, planeX * sphere.x));
		if (height - Lane(plane, 3) > sphere.radius)
		{
			return true;
		}
	}
	return false;
}

// The corners of a box, each also turned by one lane, for the sums in IsOutside.
struct Corners
{
	__m128 at[CornerCount];
	__m128 turned[CornerCount];
};

// Each number moves down by one lane, the first to the end.
inline __m128
TurnByOne(const __m128 vector)
{
	return _mm_permute_ps(vector, _MM_SHUFFLE(0, 3, 2, 1));
}

// Corner n has the box's largest z when n & 1, its largest y when n & 2, its largest x when n & 4. The fourth number is -1, so
// that a sum over four lanes subtracts a plane's distance. mnc: job LS 0xE78.
void
FindCorners(const __m128 smallest, const __m128 largest, Corners &corners)
{
	const __m128 minusOne = _mm_set1_ps(-1.0f);
	const __m128 low = _mm_blend_ps(smallest, minusOne, 0x8);
	const __m128 high = _mm_blend_ps(largest, minusOne, 0x8);
	corners.at[0] = low;
	corners.at[1] = _mm_blend_ps(low, high, 0x4);
	corners.at[2] = _mm_blend_ps(low, high, 0x2);
	corners.at[3] = _mm_blend_ps(low, high, 0x6);
	corners.at[4] = _mm_blend_ps(low, high, 0x1);
	corners.at[5] = _mm_blend_ps(low, high, 0x5);
	corners.at[6] = _mm_blend_ps(low, high, 0x3);
	corners.at[7] = high;
	for (int number = 0; number < CornerCount; number++)
	{
		corners.turned[number] = TurnByOne(corners.at[number]);
	}
}

// The lanes in which a corner is outside a plane. All hold the same sum, added up from another lane on, so with other last bits. The job
// wants all four to agree.
inline __m128
IsOutside(const Corners &corners, const uint32_t corner, const __m128 plane)
{
	const uint32_t number = corner % CornerCount;
	const __m128 pairs = _mm_fmadd_ps(TurnByOne(plane), corners.turned[number], _mm_mul_ps(plane, corners.at[number]));
	const __m128 sum = _mm_add_ps(_mm_permute_ps(pairs, _MM_SHUFFLE(1, 0, 3, 2)), pairs);
	return _mm_cmpgt_ps(sum, _mm_setzero_ps());
}

// Whether a corner is outside one of count planes. corners: address of the words that say which corner to ask for each plane.
bool
IsOutsideOne(const Store &store, const Corners &corners, const uint32_t cornerWords, const uint32_t planes, const uint32_t count)
{
	__m128 outside = _mm_setzero_ps();
	for (uint32_t number = 0; number < count; number++)
	{
		const uint32_t corner = store.Word(cornerWords + number * sizeof(uint32_t));
		outside = _mm_or_ps(outside, IsOutside(corners, corner, store.Vector(planes + number * VectorBytes)));
	}
	return _mm_movemask_ps(outside) == AllLanes;
}

// Whether a hull does not hide the box. mnc: job LS 0xA58 to 0xBC8.
bool
IsSeenPast(const Store &store, const Corners &corners, const uint32_t hull)
{
	const auto count = static_cast<int32_t>(store.Word(hull + HullPlaneCount));
	for (int32_t first = 0; first < count; first += PlanesAtOnce)
	{
		const uint32_t offset = static_cast<uint32_t>(first);
		if (IsOutsideOne(store, corners, hull + HullCorners + offset * sizeof(uint32_t), hull + HullPlanes + offset * VectorBytes, PlanesAtOnce))
		{
			return true;
		}
	}
	return false;
}

// Whether the main view sees a box: it is not outside the view, and no hull hides it. mnc: job LS 0xA20.
bool
IsBoxSeen(const Store &store, const uint32_t view, const __m128 smallest, const __m128 largest)
{
	Corners corners;
	FindCorners(smallest, largest, corners);
	const uint32_t hulls = store.Word(view + Hulls);
	if (store.Byte(view + MainViewPlanes) != 0)
	{
		// In two steps, as the job does it: the four lanes have to agree within one step.
		constexpr uint32_t Step = 3;
		if (IsOutsideOne(store, corners, hulls + OwnPlaneCorners, hulls + OwnPlanes, Step) ||
			IsOutsideOne(store, corners, hulls + OwnPlaneCorners + Step * sizeof(uint32_t), hulls + OwnPlanes + Step * VectorBytes, Step))
		{
			return false;
		}
	}
	const auto count = static_cast<int32_t>(store.Word(view + HullCount));
	for (int32_t place = 0; place < count; place++)
	{
		const uint32_t number = store.Word(view + HullList + static_cast<uint32_t>(place) * sizeof(uint32_t));
		if (!IsSeenPast(store, corners, hulls + number * HullBytes))
		{
			return false;
		}
	}
	return true;
}

// The whole test for the box at address. The steps are those of the job, see the file's head.
Answer
FindViews(const Store &store, const uint32_t view, const uint32_t box)
{
	constexpr Answer AskTranslated = {false, 0};
	const __m128 smallest = store.Vector(box);
	const __m128 largest = store.Vector(box + VectorBytes);
	const Sphere sphere = SphereAround(smallest, largest);

	const __m128 eye = store.Vector(view + Eye);
	const float awayX = Lane(eye, 0) - sphere.x;
	const float awayY = Lane(eye, 1) - sphere.y;
	const float awayZ = Lane(eye, 2) - sphere.z;
	const float squareX = awayX * awayX;
	const float distance = Distance(MultiplyAdd(awayZ, awayZ, MultiplyAdd(awayY, awayY, squareX))) - sphere.radius;
	const float distanceFlat = Distance(MultiplyAdd(awayZ, awayZ, squareX)) - sphere.radius;

	const uint32_t wanted = store.Word(view + Wanted) >> 16;
	uint32_t bits = wanted & BitsPassedOn;

	if ((wanted & SeenByMainView) != 0 &&
		(store.Byte(view + MainViewPlanes) == 0 || IsInFrustum(store, view + MainView, sphere)))
	{
		if (store.Byte(view + BoxAgainstHulls) == 0)
		{
			return AskTranslated;
		}
		if (IsBoxSeen(store, view, smallest, largest))
		{
			bits |= SeenByMainView;
			bits |= AllUnder(store.Vector(view + LimitsMiddle), distance) ? 0 : wanted & MiddleForMainView;
			bits |= AllUnder(store.Vector(view + LimitsNear), distance) ? 0 : wanted & NearForMainView;
		}
	}

	bits |= AllUnder(store.Vector(view + LimitsFlat), distanceFlat) ? 0 : NearOnTheGround;

	constexpr uint32_t SecondBits = SeenBySecondFront | SeenBySecondBack;
	if (AllOver(store.Vector(view + LimitsSecond), distance) && IsInFrustum(store, view + SecondView, sphere))
	{
		const __m128 plane = store.Vector(view + SecondViewPlane);
		const float height = MultiplyAdd(Lane(plane, 2), sphere.z, MultiplyAdd(Lane(plane, 1), sphere.y, Lane(plane, 0) * sphere.x)) - Lane(plane, 3);
		const float below = 0.0f - height;
		if ((height > below ? height : below) - sphere.radius > 0.0f)
		{
			bits &= height < 0.0f ? ~SeenBySecondBack : ~SeenBySecondFront;
		}
	}
	else
	{
		bits &= ~SecondBits;
	}

	if ((bits & SeenByThirdView) != 0)
	{
		if (!IsInFrustum(store, view + ThirdView, sphere))
		{
			bits &= ~SeenByThirdView;
		}
		else if (store.Float(view + SmallestArea) > 0.0f)
		{
			return AskTranslated;
		}
	}

	if ((bits & ShadowBits) != 0)
	{
		if (AllOver(store.Vector(view + LimitsShadow), distance) && !ShadowIsOutside(store, view, sphere))
		{
			for (uint32_t part = 0; part < 4; part++)
			{
				const uint32_t bit = SeenByShadow0 << part;
				if ((bits & bit) != 0 && !IsInFrustum(store, view + ShadowViews + part * FrustumBlockBytes, sphere))
				{
					bits &= ~bit;
				}
			}
		}
		else
		{
			bits &= ~ShadowBits;
		}
	}
	return {true, bits & AnswerBits};
}

enum class Mode
{
	Translated,
	Native,
	Compare,
};

// Reads MNC_OBJECT_VIEWS (see the top of this file).
Mode
ReadMode()
{
	const char *const setting = getenv("MNC_OBJECT_VIEWS");
	if (setting == nullptr)
	{
		return Mode::Native;
	}
	return strcmp(setting, "compare") == 0 ? Mode::Compare : atoi(setting) == 0 ? Mode::Translated
																				: Mode::Native;
}

const Mode mode = ReadMode();

// For Mode::Compare: this thread's native answer to the test that the translated function is at.
thread_local Answer waiting = {false, 0};
std::atomic<uint64_t> compared, different, asked, nonzero;

} // namespace

// mnc: job 0x5452 LS 0x16B0: register 3 is the address of the view block, 4 that of the box. Returns 1 when the answer is in register 3,
// 0 to have the translated function find it.
int
mnc_object_views_entry(spu_context *ctx)
{
	if (mode == Mode::Translated || g_spu_object_views_off != 0)
	{
		return 0;
	}
	if (g_spu_float_rz == 0)
	{
		spu_float_rz_enter();
	}
	const Answer answer = FindViews(Store(ctx->ls), ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0]);
	if (mode == Mode::Compare)
	{
		waiting = answer;
		return 0;
	}
	if (!answer.known)
	{
		return 0;
	}
	ctx->gpr[3] = {};
	ctx->gpr[3]._u32[0] = answer.bits;
	return 1;
}

// mnc: the returns of the same function, for Mode::Compare: register 3 is the translated function's answer.
void
mnc_object_views_exit(const spu_context *ctx)
{
	if (mode != Mode::Compare)
	{
		return;
	}
	const uint32_t translated = ctx->gpr[3]._u32[0] & AnswerBits;
	nonzero += translated != 0 ? 1 : 0;
	if (!waiting.known)
	{
		asked++;
	}
	else if (waiting.bits != translated && different++ < 20)
	{
		fprintf(stderr, "[object views] native %04X, translated %04X\n", waiting.bits, translated);
	}
	if (++compared % ComparisonReport == 0)
	{
		fprintf(stderr, "[object views] %llu compared, %llu different, %llu left to the translated code, %llu seen\n",
			static_cast<unsigned long long>(compared), static_cast<unsigned long long>(different), static_cast<unsigned long long>(asked),
			static_cast<unsigned long long>(nonzero));
	}
}
