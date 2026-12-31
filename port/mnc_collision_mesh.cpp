// mnc: finds the triangles of a mesh that a box may touch, for the game's collision task.
//
// What the game does. In every physics step the main thread starts six SPU tasks that work out where
// objects touch, and waits for all of them. Half of their time goes into one loop: a car is a box, the
// road and the buildings are meshes, and the loop takes the triangles near the box one by one. For each
// it copies the triangle and its three corners into its local store and does a few quick tests that show
// whether the two can touch at all. Nearly all triangles drop out there.
//
// What this file does. It runs those quick tests ahead of the loop, with the same results, and one more that the
// game does not have (EdgesLieBetween), and moves the loop on to the first triangle that is left. It reads the
// mesh where it is, in main memory: no copies, and no registers that go through memory between two steps. The
// exact work on a triangle that is left is still done by the translated code.
//
// How it is hooked. The lifter puts a call at the start of the loop (tools/spu_lifter.py --native-entry
// 0x19D0C=mnc_collision_mesh_entry), and one where a triangle has passed the tests
// (0x1A198=mnc_collision_mesh_kept), which only the check below needs.
//
// The tests use the SPU's own rounding, which the task's thread has switched on, so that a number comes out
// the same to the last bit. Where the SPU divides with an estimate of its own, a triangle that is close to
// the limit is left to the translated code.
//
// MNC_COLLISION_MESH=0 leaves all triangles to the translated loop. =check does too, and counts how often
// this file would have left out a triangle that the translated tests keep, and how often the test of our own would
// have left out one that touches the box. Both must be never.

#include <spu_context.h>

#include <immintrin.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// The hooks the translated task calls. A nonzero result means that the function is finished.
extern "C" int mnc_collision_mesh_entry(spu_context *ctx);
extern "C" int mnc_collision_mesh_kept(const spu_context *);

// ps3recomp's in-run comparison (libs/spurs/cellSpurs.c, SPURS_AB=cmesh) flips this while a run is
// measured: nonzero = the translated loop does all the tests.
extern "C" volatile int g_spu_collision_mesh_off;

// The same for SPURS_AB=cedge: nonzero = no test for an edge that lies between, only the game's own tests.
extern "C" volatile int g_spu_collision_edges_off;

// The start of the game's memory (ps3recomp's runtime).
extern "C" uint8_t *vm_base;

namespace
{

// mnc: SPU LS 0x19D0C: the registers of the loop.
constexpr int RegLink = 0; // where the function returns to
constexpr int RegStack = 1; // the function's stack frame
constexpr int RegResult = 3;
constexpr int RegFirstSaved = 80; // this one and all after it belong to the caller
constexpr int RegMesh = 89; // local store address of the mesh's record
constexpr int RegOffset = 90; // of the current triangle in the mesh's list, in bytes
constexpr int RegWork = 91; // local store address of what the exact work needs to know about the two bodies
constexpr int RegCurrent = 94; // triangles done so far
constexpr int RegFirst = 109; // number of the first triangle to look at
constexpr int RegCount = 127; // how many to look at
constexpr int Registers = 128;

// The mesh's record.
constexpr uint32_t MeshTriangles = 0x8C; // main memory address
constexpr uint32_t MeshScale = 0x90; // of the corners: position = number * scale + centre
constexpr uint32_t MeshCentre = 0xA0;
constexpr uint32_t MeshCorners = 0xB0; // main memory address

// The stack frame.
constexpr uint32_t FrameMotion = 0x40; // of the box, seen from the mesh
constexpr uint32_t FrameBoxCentre = 0x60; // in the mesh's space
constexpr uint32_t FrameBoxHalf = 0x70; // half the box's size
constexpr uint32_t FrameAxes = 0x460; // the box's x, y and z axis in the mesh's space, one after the other
constexpr uint32_t FrameMotionLimit = 0x4C0; // the same number four times
constexpr uint32_t FrameHit = 0x4D0; // word, low byte: the box touches something, the function's result
constexpr uint32_t FrameBytes = 2016;
constexpr uint32_t CallerLink = 0x10; // in the caller's frame

// Where the contacts of the two bodies are kept, a copy of a record in main memory.
constexpr uint32_t WorkContacts = 0x170; // word in the exact work's data: the record's local store address
constexpr uint32_t NoContact = 0xFFFFFFFFu;
constexpr uint32_t ContactsLatest = 0x4F0; // word in the record: number of the latest contact, -1 = none. The exact work
										   // sets it to -1 when it starts on a triangle

// A triangle in main memory.
constexpr uint32_t TriangleBytes = 16;
constexpr uint32_t TriangleCorners = 4; // three u16 after the area, a float
constexpr uint32_t TriangleKind = 2; // low two bits: 0 = a triangle, else another shape. In a triangle they lie in the area,
									 // where they are worth less than one part in 10000
constexpr uint32_t CornerBytes = 6; // three s16

// How far a value that depends on the SPU's division must be past its limit, as a share of the numbers
// that went into it. The estimate the SPU starts from leaves an error of about a ten millionth.
constexpr float Slack = 1e-5f;

// The same for the products of a corner and an edge, whose own rounding is a part of that share.
constexpr float EdgeSlack = 1e-5f;

// The least gap in metres for a plane along two edges to count. The exact work also reports a triangle that the box
// does not quite touch: in 3.5 million of its runs, 25 found a contact although there was such a plane, and the
// widest gap of the seven looked at was 0.027. With this limit there was none in 2 million.
constexpr float EdgeGap = 0.03f;

// MXCSR in the SPU's mode: round toward zero, no denormals, no exceptions (spu_helpers.h).
constexpr unsigned int SpuFloatMode = 0xFFC0u;

enum class Mode
{
	Off,
	On,
	Check
};

Mode
ReadMode()
{
	const char *const setting = getenv("MNC_COLLISION_MESH");
	if (setting == nullptr)
	{
		return Mode::On;
	}
	return strcmp(setting, "check") == 0 ? Mode::Check : atoi(setting) != 0 ? Mode::On
																			: Mode::Off;
}

const Mode mode = ReadMode();

const uint8_t *
LocalStore(const spu_context *ctx, const uint32_t address)
{
	return ctx->ls + (address & (SPU_LS_SIZE - 1));
}

uint32_t
LoadWord(const uint8_t *from)
{
	uint32_t value;
	memcpy(&value, from, sizeof value);
	return __builtin_bswap32(value);
}

uint32_t
LoadHalf(const uint8_t *from)
{
	uint16_t value;
	memcpy(&value, from, sizeof value);
	return __builtin_bswap16(value);
}

// Four big endian words as they lie in memory, x first.
__m128i
LoadWords(const uint8_t *from)
{
	const __m128i swapWords = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
	return _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i *>(from)), swapWords);
}

__m128
LoadVector(const uint8_t *from)
{
	return _mm_castsi128_ps(LoadWords(from));
}

__m128
Absolute(const __m128 value)
{
	return _mm_andnot_ps(_mm_set1_ps(-0.0f), value);
}

// The sum of x, y and z.
float
SumOfThree(const __m128 value)
{
	return _mm_cvtss_f32(_mm_add_ss(_mm_add_ss(value, _mm_movehdup_ps(value)), _mm_movehl_ps(value, value)));
}

// What the quick tests say about a triangle.
enum class Verdict
{
	MayTouch,
	CannotTouch, // the game's own quick tests say so too
	EdgeBetween // only the exact work would find out
};

// The cross product of two vectors.
__m128
Cross(const __m128 a, const __m128 b)
{
	const __m128 aYZX = _mm_shuffle_ps(a, a, _MM_SHUFFLE(3, 0, 2, 1));
	const __m128 bYZX = _mm_shuffle_ps(b, b, _MM_SHUFFLE(3, 0, 2, 1));
	const __m128 crossZXY = _mm_fmsub_ps(a, bYZX, _mm_mul_ps(aYZX, b));
	return _mm_shuffle_ps(crossZXY, crossZXY, _MM_SHUFFLE(3, 0, 2, 1));
}

// What the tests need to know about the box and the mesh.
struct MeshQuery
{
	const uint8_t *triangles; // the first one to look at
	const uint8_t *corners;
	__m128 scale, centre; // of the corners
	__m128 boxCentre, boxHalf;
	__m128 toBoxX, toBoxY, toBoxZ; // mesh space to box space: what x, y and z of a vector add to the result
	__m128 motion;
	float motionLimit;

	explicit MeshQuery(const spu_context *ctx);
	__m128 ToBox(__m128 vector) const;
	__m128 Corner(uint32_t number) const;
	bool EdgesLieBetween(const __m128 (&corner)[3]) const;
	Verdict Judge(const uint8_t *triangle) const;
};

MeshQuery::MeshQuery(const spu_context *ctx)
{
	const uint8_t *const mesh = LocalStore(ctx, ctx->gpr[RegMesh]._u32[0]);
	const uint8_t *const frame = LocalStore(ctx, ctx->gpr[RegStack]._u32[0]);
	triangles = vm_base + LoadWord(mesh + MeshTriangles) + (uint64_t)ctx->gpr[RegFirst]._u32[0] * TriangleBytes;
	corners = vm_base + LoadWord(mesh + MeshCorners);
	scale = LoadVector(mesh + MeshScale);
	centre = LoadVector(mesh + MeshCentre);
	boxCentre = LoadVector(frame + FrameBoxCentre);
	boxHalf = LoadVector(frame + FrameBoxHalf);
	toBoxX = LoadVector(frame + FrameAxes);
	toBoxY = LoadVector(frame + FrameAxes + 16);
	toBoxZ = LoadVector(frame + FrameAxes + 32);
	__m128 unused = _mm_setzero_ps();
	_MM_TRANSPOSE4_PS(toBoxX, toBoxY, toBoxZ, unused);
	motion = LoadVector(frame + FrameMotion);
	motionLimit = _mm_cvtss_f32(LoadVector(frame + FrameMotionLimit));
}

// The order of the additions is the one of the SPU code.
__m128
MeshQuery::ToBox(const __m128 vector) const
{
	const __m128 fromY = _mm_mul_ps(toBoxY, _mm_shuffle_ps(vector, vector, _MM_SHUFFLE(1, 1, 1, 1)));
	const __m128 fromXY = _mm_fmadd_ps(toBoxX, _mm_shuffle_ps(vector, vector, _MM_SHUFFLE(0, 0, 0, 0)), fromY);
	return _mm_fmadd_ps(toBoxZ, _mm_shuffle_ps(vector, vector, _MM_SHUFFLE(2, 2, 2, 2)), fromXY);
}

__m128
MeshQuery::Corner(const uint32_t number) const
{
	// Each s16 goes to the upper half of a word, and from there down with its sign.
	const __m128i toUpperHalves = _mm_setr_epi8(-1, -1, 1, 0, -1, -1, 3, 2, -1, -1, 5, 4, -1, -1, -1, -1);
	const __m128i raw = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(corners + (uint64_t)number * CornerBytes));
	const __m128i numbers = _mm_srai_epi32(_mm_shuffle_epi8(raw, toUpperHalves), 16);
	return _mm_fmadd_ps(_mm_cvtepi32_ps(numbers), scale, centre);
}

// mnc: ours, the game has no such test. Two convex bodies that do not touch have a plane between them that
// lies along a face of one of the two or along an edge of each. The quick tests try the faces; this
// one tries the nine pairs of an edge of the box and an edge of the triangle. Without it such a triangle goes to
// the exact work, which looks for the nearest points step by step and then finds them too far apart.
//
// The corners are given in the box's space, seen from its centre. For an edge e and the box's axis x, a plane
// along both has the normal x cross e. How far a point p lies along that normal is the x of p cross e, or its
// negative, and so for y and z: one cross product answers for three planes. The two ends of the edge give the
// same number, so the triangle covers what lies between one of them and the third corner.
bool
MeshQuery::EdgesLieBetween(const __m128 (&corner)[3]) const
{
	constexpr int LanesXYZ = 7;
	const __m128 halfYZX = _mm_shuffle_ps(boxHalf, boxHalf, _MM_SHUFFLE(3, 0, 2, 1));
	const __m128 halfZXY = _mm_shuffle_ps(boxHalf, boxHalf, _MM_SHUFFLE(3, 1, 0, 2));
	for (int i = 0; i < 3; i++)
	{
		const __m128 start = corner[i];
		const __m128 edge = _mm_sub_ps(corner[(i + 1) % 3], start);
		const __m128 third = corner[(i + 2) % 3];
		const __m128 size = Absolute(edge);
		const __m128 sizeYZX = _mm_shuffle_ps(size, size, _MM_SHUFFLE(3, 0, 2, 1));
		const __m128 sizeZXY = _mm_shuffle_ps(size, size, _MM_SHUFFLE(3, 1, 0, 2));
		const __m128 reach = _mm_fmadd_ps(halfYZX, sizeZXY, _mm_mul_ps(halfZXY, sizeYZX));

		// How much rounding may be in the numbers: a share of the largest product that went into them.
		const __m128 farthest = _mm_max_ps(Absolute(start), Absolute(third));
		const __m128 slack = _mm_mul_ps(_mm_set1_ps(EdgeSlack), _mm_mul_ps(_mm_set1_ps(SumOfThree(farthest)), _mm_set1_ps(SumOfThree(size))));

		const __m128 atStart = Cross(start, edge);
		const __m128 atThird = Cross(third, edge);
		// The normals are not of length one, so the gap grows with them.
		const __m128 square = _mm_mul_ps(edge, edge);
		const __m128 squareYZX = _mm_shuffle_ps(square, square, _MM_SHUFFLE(3, 0, 2, 1));
		const __m128 squareZXY = _mm_shuffle_ps(square, square, _MM_SHUFFLE(3, 1, 0, 2));
		const __m128 gap = _mm_mul_ps(_mm_set1_ps(EdgeGap), _mm_sqrt_ps(_mm_add_ps(squareYZX, squareZXY)));

		const __m128 limit = _mm_add_ps(_mm_add_ps(reach, slack), gap);
		const __m128 above = _mm_cmpgt_ps(_mm_min_ps(atStart, atThird), limit);
		const __m128 below = _mm_cmpgt_ps(_mm_sub_ps(_mm_setzero_ps(), limit), _mm_max_ps(atStart, atThird));
		if ((_mm_movemask_ps(_mm_or_ps(above, below)) & LanesXYZ) != 0)
		{
			return true;
		}
	}
	return false;
}

// Tries to show that the box does not touch the triangle.
Verdict
MeshQuery::Judge(const uint8_t *triangle) const
{
	constexpr int LanesXYZ = 7;
	const __m128 corner0 = Corner(LoadHalf(triangle + TriangleCorners));
	const __m128 corner1 = Corner(LoadHalf(triangle + TriangleCorners + 2));
	const __m128 corner2 = Corner(LoadHalf(triangle + TriangleCorners + 4));

	// A face of the box lies between the two.
	const __m128 fromCentre = _mm_sub_ps(corner0, boxCentre);
	const __m128 inBox0 = ToBox(fromCentre);
	const __m128 inBox1 = _mm_add_ps(ToBox(_mm_sub_ps(corner1, corner0)), inBox0);
	const __m128 inBox2 = _mm_add_ps(ToBox(_mm_sub_ps(corner2, corner0)), inBox0);
	const __m128 smallest = _mm_min_ps(_mm_min_ps(inBox0, inBox1), inBox2);
	const __m128 largest = _mm_max_ps(_mm_max_ps(inBox0, inBox1), inBox2);
	const __m128 above = _mm_cmpgt_ps(smallest, boxHalf);
	const __m128 below = _mm_cmpgt_ps(_mm_sub_ps(_mm_setzero_ps(), boxHalf), largest);
	if ((_mm_movemask_ps(_mm_or_ps(above, below)) & LanesXYZ) != 0)
	{
		return Verdict::CannotTouch;
	}

	// The normal, of length one: the cross product is as long as twice the area.
	const float area = _mm_cvtss_f32(_mm_castsi128_ps(_mm_cvtsi32_si128((int)LoadWord(triangle))));
	if (!(area > 1e-6f))
	{
		return Verdict::MayTouch;
	}
	const __m128 edge0 = _mm_sub_ps(corner0, corner1);
	const __m128 edge2 = _mm_sub_ps(corner2, corner1);
	const __m128 normal = _mm_div_ps(Cross(edge2, edge0), _mm_set1_ps(area + area));

	// The box moves away from the triangle's front.
	const __m128 along = _mm_mul_ps(normal, motion);
	if (SumOfThree(along) > motionLimit + Slack * (SumOfThree(Absolute(along)) + fabsf(motionLimit)))
	{
		return Verdict::CannotTouch;
	}

	// The triangle's plane lies beside the box.
	const __m128 distance = _mm_mul_ps(normal, fromCentre);
	const float reach = SumOfThree(_mm_mul_ps(boxHalf, Absolute(ToBox(normal))));
	const float slack = Slack * (SumOfThree(Absolute(distance)) + SumOfThree(boxHalf));
	if (fabsf(SumOfThree(distance)) > reach + slack)
	{
		return Verdict::CannotTouch;
	}
	return g_spu_collision_edges_off == 0 && EdgesLieBetween({inBox0, inBox1, inBox2}) ? Verdict::EdgeBetween : Verdict::MayTouch;
}

// The number of the latest contact in the record of the two bodies.
uint8_t *
LatestContact(const spu_context *ctx)
{
	const uint32_t contacts = LoadWord(LocalStore(ctx, ctx->gpr[RegWork]._u32[0] + WorkContacts));
	return ctx->ls + ((contacts + ContactsLatest) & (SPU_LS_SIZE - 4));
}

// The end of the translated function: result, the caller's registers and stack frame.
void
Leave(spu_context *ctx)
{
	const uint32_t frame = ctx->gpr[RegStack]._u32[0];
	const uint32_t callersFrame = frame + FrameBytes;
	const __m128i result = _mm_and_si128(LoadWords(LocalStore(ctx, frame + FrameHit)), _mm_set1_epi32(0xFF));
	const __m128i stack = _mm_loadu_si128(reinterpret_cast<const __m128i *>(&ctx->gpr[RegStack]));
	uint32_t saved = callersFrame;
	for (int number = RegFirstSaved; number < Registers; number++)
	{
		saved -= 16;
		_mm_storeu_si128(reinterpret_cast<__m128i *>(&ctx->gpr[number]), LoadWords(LocalStore(ctx, saved)));
	}
	_mm_storeu_si128(reinterpret_cast<__m128i *>(&ctx->gpr[RegLink]), LoadWords(LocalStore(ctx, callersFrame + CallerLink)));
	_mm_storeu_si128(reinterpret_cast<__m128i *>(&ctx->gpr[RegStack]), _mm_add_epi32(stack, _mm_set1_epi32((int)FrameBytes)));
	_mm_storeu_si128(reinterpret_cast<__m128i *>(&ctx->gpr[RegResult]), result);
}

// For the check: what this file says about the triangle the translated loop is working on, and what became of it.
struct CheckCounts
{
	std::atomic<uint64_t> triangles{0}, leftOut{0}, kept{0}, wrong{0}, wrongLatest{0};
	std::atomic<uint64_t> ofKind[4]{}; // triangles, balls, capsules, boxes
	std::atomic<uint64_t> toExact[2][2]{}; // triangles that got the exact work: [an edge lies between][they touch]
};
CheckCounts counts;

// The triangle before this one. The frame has one mark for all triangles, so it is taken away before each,
// and put back after it.
struct CheckedTriangle
{
	bool isWaiting = false; // for its result
	bool isKept = false; // the game's quick tests left it in
	Verdict verdict = Verdict::MayTouch;
	uint32_t frame = 0, number = 0;
	__m128i hitBefore = _mm_setzero_si128(); // the frame's mark for all triangles before it
};
thread_local CheckedTriangle checked;

void
CheckTriangle(spu_context *ctx)
{
	const uint32_t current = ctx->gpr[RegCurrent]._u32[0];
	const uint32_t frame = ctx->gpr[RegStack]._u32[0];
	__m128i *const hitMark = reinterpret_cast<__m128i *>(ctx->ls + ((frame + FrameHit) & (SPU_LS_SIZE - 1)));
	if (checked.isWaiting && checked.frame == frame && checked.number + 1 == current)
	{
		const __m128i hit = _mm_loadu_si128(hitMark);
		const bool touches = (LoadWord(reinterpret_cast<const uint8_t *>(hitMark)) & 0xFF) != 0;
		if (checked.isKept)
		{
			const bool edgeBetween = checked.verdict == Verdict::EdgeBetween;
			if (edgeBetween && LoadWord(LatestContact(ctx)) != NoContact && ++counts.wrongLatest <= 20)
			{
				fprintf(stderr, "[collision mesh] WRONG: the exact work leaves another number for the latest contact\n");
			}
			if (++counts.toExact[edgeBetween][touches] <= 20 && edgeBetween && touches)
			{
				fprintf(stderr, "[collision mesh] WRONG: an edge lies between the box and a triangle that touches it\n");
			}
		}
		_mm_storeu_si128(hitMark, _mm_or_si128(hit, checked.hitBefore));
	}
	const MeshQuery query(ctx);
	const uint8_t *const triangle = query.triangles + (uint64_t)current * TriangleBytes;
	const int kind = triangle[TriangleKind] & 3;
	counts.ofKind[kind]++;
	checked = CheckedTriangle{};
	checked.verdict = kind == 0 ? query.Judge(triangle) : Verdict::MayTouch;
	counts.leftOut += checked.verdict == Verdict::CannotTouch ? 1 : 0;
	// After the last triangle the loop ends elsewhere, and the mark has to be there.
	if (kind == 0 && current + 1 != ctx->gpr[RegCount]._u32[0])
	{
		checked.isWaiting = true;
		checked.frame = frame;
		checked.number = current;
		checked.hitBefore = _mm_loadu_si128(hitMark);
		_mm_storeu_si128(hitMark, _mm_setzero_si128());
	}
	constexpr uint64_t Report = 1u << 20;
	if (++counts.triangles % Report == 0)
	{
		fprintf(stderr,
			"[collision mesh] %llu triangles, %llu balls, %llu capsules, %llu boxes: we leave out %llu, the game keeps "
			"%llu, WRONG %llu. Exact work: %llu touch, %llu do not; with an edge between: %llu touch (WRONG), %llu do not\n",
			(unsigned long long)counts.ofKind[0], (unsigned long long)counts.ofKind[1], (unsigned long long)counts.ofKind[2],
			(unsigned long long)counts.ofKind[3], (unsigned long long)counts.leftOut, (unsigned long long)counts.kept,
			(unsigned long long)counts.wrong, (unsigned long long)counts.toExact[0][1], (unsigned long long)counts.toExact[0][0],
			(unsigned long long)counts.toExact[1][1], (unsigned long long)counts.toExact[1][0]);
	}
}

} // namespace

// mnc: collision task 0x50619AB3, SPU LS 0x19D0C, the start of the loop over the triangles.
extern "C" int
mnc_collision_mesh_entry(spu_context *ctx)
{
	if (mode == Mode::Off || g_spu_collision_mesh_off != 0 || (_mm_getcsr() & SpuFloatMode) != SpuFloatMode)
	{
		return 0;
	}
	if (mode == Mode::Check)
	{
		CheckTriangle(ctx);
		return 0;
	}
	const MeshQuery query(ctx);
	const uint32_t count = ctx->gpr[RegCount]._u32[0];
	uint32_t current = ctx->gpr[RegCurrent]._u32[0];
	const uint8_t *triangle = query.triangles + (uint64_t)current * TriangleBytes;
	bool isExactWorkSaved = false;
	while (current != count && (triangle[TriangleKind] & 3) == 0)
	{
		const Verdict verdict = query.Judge(triangle);
		if (verdict == Verdict::MayTouch)
		{
			break;
		}
		isExactWorkSaved = isExactWorkSaved || verdict == Verdict::EdgeBetween;
		current++;
		triangle += TriangleBytes;
	}
	if (isExactWorkSaved)
	{
		// The one thing the exact work leaves behind when it finds no contact.
		memcpy(LatestContact(ctx), &NoContact, sizeof(NoContact));
	}
	if (current == count)
	{
		Leave(ctx);
		return 1;
	}
	ctx->gpr[RegCurrent]._u32[0] = current;
	ctx->gpr[RegOffset]._u32[0] = (ctx->gpr[RegFirst]._u32[0] + current) * TriangleBytes;
	return 0;
}

// mnc: collision task 0x50619AB3, SPU LS 0x1A198: a triangle has passed the quick tests.
extern "C" int
mnc_collision_mesh_kept(const spu_context *)
{
	if (mode == Mode::Check)
	{
		counts.kept++;
		checked.isKept = true;
		if (checked.verdict == Verdict::CannotTouch && ++counts.wrong <= 20)
		{
			fprintf(stderr, "[collision mesh] WRONG: we would have left out a triangle that the game keeps\n");
		}
	}
	return 0;
}
