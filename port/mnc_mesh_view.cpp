// mnc: finds out which meshes lie wholly outside the view, so that the renderer never hears of them.
//
// What the game does. It leaves out whole objects that cannot be seen, but every piece of an object that is left
// goes to a geometry job on an SPU, and the job drops the triangles outside the view. Of many pieces
// nothing is left, and the job then writes no draw.
//
// Why this is here. The port has the graphics card draw most pieces without such a job (mnc_geometry_submit.cpp).
// Then nobody notices that a piece cannot be seen, and it takes the way through the whole renderer for nothing. So the
// submit asks here first: it looks at the box around the piece's vertices instead of at every vertex.
//
// The test is on the safe side. A box is outside when all of it lies beyond one side of the view. The sides
// are those the job uses: the four edges of the scissor box and the two ends of the depth range. Each is a plane
// through clip space, so it holds for points behind the eye too. All are taken a little further out, far more than
// what the arithmetic here and in the job can differ by.
//
// Reflections. The pass for what cars and windows reflect shows half of the world in a circle, and the other half in a
// circle beside it. Every mesh is sent for both. The job's depth is then the distance along the axis, and what lies
// behind the half is in front of the depth range. So here only the two ends of the depth range are looked at.
//
// The boxes. A box is made from all vertices once and kept. Streaming can put another mesh in the same place: the
// record that names a mesh has nearly always changed then, and to be sure one vertex is compared every few uses
// and the whole box is made again now and then. What is added to packed positions is not in the kept box.
//
// Bones. A vertex goes to a mean of the places its bones move it to. So the mesh lies in the box around all the
// boxes that one bone each makes of the stored one.

#include "mnc_mesh_view.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>

namespace
{

// The view block of a geometry job, 128 bytes.
constexpr uint32_t ViewScissor = 0x00u; // four u16: x, y, width, height in pixels
constexpr uint32_t ViewDepthRange = 0x08u; // two floats, either way round
constexpr uint32_t ViewMatrix = 0x10u; // from the world to clip space: rows x, y, z, w of four floats
constexpr uint32_t ViewScale = 0x50u; // from clip space over w to pixels and depth: x, y, z
constexpr uint32_t ViewOffset = 0x60u; // is added after that: x, y, z
constexpr uint32_t ViewBytes = 0x80u;

constexpr uint32_t RecordBytes = 0x80u;
constexpr uint32_t Sides = 6u;
constexpr double EdgeSlack = 1.0; // pixels
constexpr double DepthSlack = 0.0001; // of a depth range from 0 to 1
constexpr double ParaboloidDepth = 0.0005; // depth of a metre along the paraboloid's axis, before the view's scale

// A point p is on the seen side of a plane when x * p.x + y * p.y + z * p.z + w is not negative.
using Plane = std::array<double, 4>;

// Numbers in the game's byte order.
uint16_t
Load16(const uint8_t *bytes)
{
	uint16_t value;
	memcpy(&value, bytes, sizeof(value));
	return __builtin_bswap16(value);
}

uint32_t
Load32(const uint8_t *bytes)
{
	uint32_t value;
	memcpy(&value, bytes, sizeof(value));
	return __builtin_bswap32(value);
}

float
LoadFloat(const uint8_t *bytes)
{
	const uint32_t bits = Load32(bytes);
	float value;
	memcpy(&value, &bits, sizeof(value));
	return value;
}

// The six sides of the view as planes in the world. The paraboloid has only the last two; the others are then
// planes that everything is on the seen side of.
std::array<Plane, Sides>
SidesOfView(const uint8_t *viewBlock, MeshProjection projection)
{
	std::array<Plane, 4> rows; // of the matrix
	for (uint32_t row = 0; row < 4u; row++)
	{
		for (uint32_t column = 0; column < 4u; column++)
		{
			rows[row][column] = LoadFloat(viewBlock + ViewMatrix + (row * 4u + column) * 4u);
		}
	}
	// What a pixel coordinate or a depth may be at least and at most.
	const double left = Load16(viewBlock + ViewScissor);
	const double top = Load16(viewBlock + ViewScissor + 2u);
	const double depth0 = LoadFloat(viewBlock + ViewDepthRange);
	const double depth1 = LoadFloat(viewBlock + ViewDepthRange + 4u);
	const std::array<double, 3> least = {left - EdgeSlack, top - EdgeSlack, std::fmin(depth0, depth1) - DepthSlack};
	const std::array<double, 3> most = {left + Load16(viewBlock + ViewScissor + 4u) + EdgeSlack, top + Load16(viewBlock + ViewScissor + 6u) + EdgeSlack, std::fmax(depth0, depth1) + DepthSlack};

	std::array<Plane, Sides> sides = {};
	if (projection == MeshProjection::Paraboloid)
	{
		// least <= z * scale + offset <= most, without a division by w.
		const double scale = LoadFloat(viewBlock + ViewScale + 8u) * ParaboloidDepth;
		const double offset = LoadFloat(viewBlock + ViewOffset + 8u);
		for (uint32_t part = 0; part < 4u; part++)
		{
			const double one = part == 3u ? 1.0 : 0.0;
			sides[4][part] = rows[2][part] * scale + one * (offset - least[2]);
			sides[5][part] = one * (most[2] - offset) - rows[2][part] * scale;
		}
		return sides;
	}

	// least <= clip / w * scale + offset <= most, times w.
	for (uint32_t axis = 0; axis < 3u; axis++)
	{
		const double scale = LoadFloat(viewBlock + ViewScale + axis * 4u);
		const double offset = LoadFloat(viewBlock + ViewOffset + axis * 4u);
		for (uint32_t part = 0; part < 4u; part++)
		{
			sides[axis * 2u][part] = rows[axis][part] * scale + rows[3][part] * (offset - least[axis]);
			sides[axis * 2u + 1u][part] = rows[3][part] * (most[axis] - offset) - rows[axis][part] * scale;
		}
	}
	return sides;
}

// Makes the box around all vertices of a mesh as they are stored: packed ones as the integers they are.
// count is not 0.
MeshBox
MakeBox(const MeshPositions &positions)
{
	MeshBox box;
	if (positions.packedBase == nullptr)
	{
		constexpr uint32_t VertexBytes = 12u;
		for (uint32_t axis = 0; axis < 3u; axis++)
		{
			box.low[axis] = box.high[axis] = LoadFloat(positions.vertices + axis * 4u);
		}
		for (uint32_t vertex = 1; vertex < positions.count; vertex++)
		{
			const uint8_t *position = positions.vertices + static_cast<size_t>(vertex) * VertexBytes;
			for (uint32_t axis = 0; axis < 3u; axis++)
			{
				const float value = LoadFloat(position + axis * 4u);
				box.low[axis] = std::fmin(box.low[axis], value);
				box.high[axis] = std::fmax(box.high[axis], value);
			}
		}
		return box;
	}

	constexpr uint32_t PackedBytes = 6u;
	std::array<uint16_t, 3> low = {0xFFFFu, 0xFFFFu, 0xFFFFu};
	std::array<uint16_t, 3> high = {0, 0, 0};
	for (uint32_t vertex = 0; vertex < positions.count; vertex++)
	{
		const uint8_t *position = positions.vertices + static_cast<size_t>(vertex) * PackedBytes;
		for (uint32_t axis = 0; axis < 3u; axis++)
		{
			const uint16_t value = Load16(position + axis * 2u);
			low[axis] = value < low[axis] ? value : low[axis];
			high[axis] = value > high[axis] ? value : high[axis];
		}
	}
	for (uint32_t axis = 0; axis < 3u; axis++)
	{
		box.low[axis] = low[axis];
		box.high[axis] = high[axis];
	}
	return box;
}

// A number for the 128 bytes of a mesh piece's record.
uint64_t
HashRecord(const uint8_t *record)
{
	constexpr uint64_t Multiplier = 0x9E3779B97F4A7C15ull;
	uint64_t hash = 0;
	for (uint32_t at = 0; at < RecordBytes; at += 8u)
	{
		uint64_t part;
		memcpy(&part, record + at, sizeof(part));
		hash = (hash ^ part) * Multiplier;
		hash ^= hash >> 32;
	}
	return hash;
}

// The first six bytes of the vertex in the middle: tells most meshes that share a place apart.
uint64_t
SampleOf(const MeshPositions &positions)
{
	const size_t vertexBytes = positions.packedBase != nullptr ? 6u : 12u;
	uint64_t sample = 0;
	memcpy(&sample, positions.vertices + positions.count / 2u * vertexBytes, 6u);
	return sample;
}

// A box that is kept.
struct KeptBox
{
	uint64_t name = 0; // HashRecord, 0 = free
	uint64_t sample = 0;
	uint32_t uses = 0;
	MeshBox box = {};
};

} // namespace

MeshBox
FindMeshBox(const uint8_t *record, const MeshPositions &positions)
{
	constexpr uint32_t Places = 16384u; // about 2,000 pieces are asked for in a frame
	constexpr uint32_t SampleEvery = 8u; // uses
	constexpr uint32_t MakeAgainEvery = 256u; // uses, a multiple of the one above
	static std::array<KeptBox, Places> s_boxes;

	const uint64_t name = HashRecord(record) | 1u;
	KeptBox &kept = s_boxes[name >> 32 & (Places - 1u)];
	bool isGood = kept.name == name;
	if (isGood)
	{
		kept.uses++;
		if (kept.uses % SampleEvery == 0)
		{
			isGood = kept.uses % MakeAgainEvery != 0 && kept.sample == SampleOf(positions);
		}
	}
	if (!isGood)
	{
		// The uses start at another number for each mesh, so that not all are made again in one frame.
		const uint32_t firstUse = static_cast<uint32_t>(name >> 8) & (MakeAgainEvery - 1u);
		kept = {name, SampleOf(positions), firstUse, MakeBox(positions)};
	}
	if (positions.packedBase == nullptr)
	{
		return kept.box;
	}
	constexpr double PackedUnit = 1.0 / 4096.0; // metres
	MeshBox box;
	for (uint32_t axis = 0; axis < 3u; axis++)
	{
		const double base = static_cast<int32_t>(Load32(positions.packedBase + axis * 4u));
		box.low[axis] = static_cast<float>((base + kept.box.low[axis]) * PackedUnit);
		box.high[axis] = static_cast<float>((base + kept.box.high[axis]) * PackedUnit);
	}
	return box;
}

MeshBox
MoveBoxByBones(const MeshBox &box, const MeshBones &bones)
{
	constexpr uint32_t BoneBytes = 48u;
	std::array<float, 3> middle;
	std::array<float, 3> half;
	for (uint32_t axis = 0; axis < 3u; axis++)
	{
		middle[axis] = (box.high[axis] + box.low[axis]) * 0.5f;
		half[axis] = (box.high[axis] - box.low[axis]) * 0.5f;
	}
	MeshBox moved;
	moved.low.fill(INFINITY);
	moved.high.fill(-INFINITY);
	for (uint32_t bone = 0; bone < bones.firstCount + bones.secondCount; bone++)
	{
		const uint8_t *matrix = bone < bones.firstCount ? bones.first + static_cast<size_t>(bone) * BoneBytes : bones.second + static_cast<size_t>(bone - bones.firstCount) * BoneBytes;
		for (uint32_t row = 0; row < 3u; row++)
		{
			float at = LoadFloat(matrix + row * 16u + 12u);
			float reach = 0.0f;
			for (uint32_t axis = 0; axis < 3u; axis++)
			{
				const float slope = LoadFloat(matrix + row * 16u + axis * 4u);
				at += slope * middle[axis];
				reach += std::fabs(slope) * half[axis];
			}
			moved.low[row] = std::fmin(moved.low[row], at - reach);
			moved.high[row] = std::fmax(moved.high[row], at + reach);
		}
	}
	return moved;
}

bool
IsOutsideView(const uint8_t *viewBlock, const uint8_t *meshToWorld, MeshProjection projection, const MeshBox &box)
{
	// The view is the same for hundreds of meshes in a row.
	static std::array<uint8_t, ViewBytes> s_viewBlock;
	static MeshProjection s_projection;
	static std::array<Plane, Sides> s_sides;
	if (projection != s_projection || memcmp(s_viewBlock.data(), viewBlock, ViewBytes) != 0)
	{
		memcpy(s_viewBlock.data(), viewBlock, ViewBytes);
		s_projection = projection;
		s_sides = SidesOfView(viewBlock, projection);
	}

	std::array<std::array<double, 4>, 3> rows; // of meshToWorld
	for (uint32_t row = 0; row < 3u; row++)
	{
		for (uint32_t column = 0; column < 4u; column++)
		{
			rows[row][column] = LoadFloat(meshToWorld + (row * 4u + column) * 4u);
		}
	}
	const auto isBeyond = [&rows, &box](const Plane &side)
	{
		// The same plane in the mesh's space, and how far the corner of the box that is the furthest on the
		// seen side gets. Not a number (a broken matrix) counts as seen.
		double furthest = side[0] * rows[0][3] + side[1] * rows[1][3] + side[2] * rows[2][3] + side[3];
		for (uint32_t axis = 0; axis < 3u; axis++)
		{
			const double slope = side[0] * rows[0][axis] + side[1] * rows[1][axis] + side[2] * rows[2][axis];
			furthest += slope * (slope > 0.0 ? box.high[axis] : box.low[axis]);
		}
		return furthest < 0.0;
	};
	return std::any_of(s_sides.begin(), s_sides.end(), isBeyond);
}

void
CheckOutsideMark(const uint8_t *descriptor, uint32_t indexesLeft)
{
	constexpr uint32_t DescriptorKind = 0xA0u; // the first byte of the mesh piece's record
	constexpr uint32_t DescriptorMode = 0xF8u; // tells reflections and mirrored meshes from plain ones
	constexpr uint32_t PrintEvery = 1u << 20; // jobs
	constexpr uint32_t MostDetails = 20u;
	static std::atomic<uint32_t> s_jobs;
	static std::atomic<uint32_t> s_wrong;
	if (Load32(descriptor + OutsideMarkOffset) != OutsideMark)
	{
		return;
	}
	if (indexesLeft != 0 && s_wrong.fetch_add(1u) < MostDetails)
	{
		fprintf(stderr, "[mnc-view] WRONG: a mesh of kind %02X, mode word %08X counts as outside the view, but %u of its indexes are left\n", descriptor[DescriptorKind], Load32(descriptor + DescriptorMode), indexesLeft);
	}
	const uint32_t jobs = s_jobs.fetch_add(1u) + 1u;
	if (jobs % PrintEvery == 0)
	{
		fprintf(stderr, "[mnc-view] %u jobs for meshes outside the view, %u of them WRONG (something was left)\n", jobs, s_wrong.load());
	}
}
