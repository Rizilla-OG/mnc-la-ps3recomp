// mnc: the native triangle cull of the Edge geometry job (SPU job 0x91DB): what the hooks in
// mnc_edge_cull.cpp and the offline check call. The cull itself is in mnc_edge_cull_native.cpp.

#ifndef MNC_EDGE_CULL_NATIVE_H
#define MNC_EDGE_CULL_NATIVE_H

#include <cstdint>

// What the job's main function hands the cull function (job LS 0x83E0) in registers, as the
// SPU ABI passes scalar arguments: the preferred word of r3, r4 and so on, in host byte order.
struct EdgeCullCall
{
	uint32_t argument[8]; // r3..r10: context address, mode, vertex stage function, its argument
	uint32_t stackPointer; // r1 at entry: the cull's own frame lies below it
};

// Counters for the offline check: how often the exact but slow path had to stand in.
struct EdgeCullStats
{
	uint64_t vertexGroups; // groups of four vertexes transformed
	uint64_t referenceVertexGroups; // of those, by the SPU reference arithmetic
	uint64_t triangles; // triangles tested
	uint64_t referenceTriangles; // of those, by the SPU reference arithmetic
};

// Runs the cull on a job's local store (256 KB, big endian, as the SPU sees it).
// localStore: read for the inputs, written with the outputs; owned by the caller.
// visibleIndexCount: receives what the lifted function returns in r3.
// Result: false when this call is one the native code does not handle; nothing has been
// written then, and the lifted function has to run.
bool EdgeCull_Run(uint8_t *localStore, const EdgeCullCall &call, uint32_t *visibleIndexCount);

// For the offline check. referenceOnly: every vertex and triangle goes through the SPU
// reference arithmetic (slow, exact by construction). The counters are those of the calling
// thread.
void EdgeCull_SetReferenceOnly(bool referenceOnly);
EdgeCullStats EdgeCull_GetStats();

#endif
