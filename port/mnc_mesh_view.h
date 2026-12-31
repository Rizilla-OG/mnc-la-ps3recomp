// mnc: which meshes lie wholly outside the view. See mnc_mesh_view.cpp.

#ifndef MNC_MESH_VIEW_H
#define MNC_MESH_VIEW_H

#include <array>
#include <cstdint>

// A box around vertices, in the mesh's own space and units (metres).
struct MeshBox
{
	std::array<float, 3> low;
	std::array<float, 3> high;
};

// Where a mesh's positions are and how they are stored. All numbers are big endian, as in guest memory.
struct MeshPositions
{
	const uint8_t *vertices; // three floats a vertex, or three unsigned 16-bit integers when packed
	const uint8_t *packedBase; // packed: three signed 32-bit integers that are added; nullptr = plain floats
	uint32_t count;
};

// The bones that move a mesh, in two arrays: three rows of four big-endian floats each.
struct MeshBones
{
	const uint8_t *first;
	uint32_t firstCount;
	const uint8_t *second;
	uint32_t secondCount;
};

// How a pass shows the world.
enum class MeshProjection
{
	Plain, // through the view block's matrix
	Paraboloid // half of the world in a circle, for reflections
};

// The box of a mesh as its vertices are stored. record is the mesh piece's 128-byte record: it holds the
// addresses and sizes of everything the mesh is made of and so names it. Only for the render job's thread.
MeshBox FindMeshBox(const uint8_t *record, const MeshPositions &positions);

// The box around a mesh that bones move, from the box of its vertices as they are stored.
MeshBox MoveBoxByBones(const MeshBox &box, const MeshBones &bones);

// True when nothing of the box can be seen. viewBlock: the 128 bytes a geometry job gets as its view.
// meshToWorld: three rows of four floats. Both big endian. Only for the render job's thread.
bool IsOutsideView(const uint8_t *viewBlock, const uint8_t *meshToWorld, MeshProjection projection, const MeshBox &box);

// MNC_MESH_VIEW=check. A geometry job that is started although its mesh counts as outside has this mark in its
// descriptor, in a word that the job does not use.
constexpr uint32_t OutsideMarkOffset = 0xF0u;
constexpr uint32_t OutsideMark = 0x4F555453u;

// Looks for the mark once such a job has dropped its hidden triangles. descriptor: the job's copy of it.
// indexesLeft: what is left of the index list; anything but 0 is an error of the test here. Totals go to
// stderr now and then. For any thread.
void CheckOutsideMark(const uint8_t *descriptor, uint32_t indexesLeft);

#endif // MNC_MESH_VIEW_H
