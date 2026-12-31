# mnc: adds the native triangle filter of the collision task (mnc_collision_mesh.cpp) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.
# The lifted task (mnc_spu_tasks.cmake, which has the rest of the command) calls it only when it was lifted with
#   spu_lifter.py ... --native-entry 0x19D0C=mnc_collision_mesh_entry,0x1A198=mnc_collision_mesh_kept

set(MNC_COLLISION_MESH_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_collision_mesh.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_COLLISION_MESH_SOURCE})

# The SPU runtime's headers are written as C. They are taken as system headers, so that our own
# warnings stay on for our code only. The code needs AVX2 and FMA3 (Haswell, Zen and later).
# No fused multiply-add where the source has none: it would round differently from the SPU.
set_source_files_properties(${MNC_COLLISION_MESH_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/runtime/spu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-mavx2;-mfma;-ffp-contract=off;-Wall;-Wextra")
