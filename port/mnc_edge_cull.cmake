# mnc: adds the native triangle cull of the Edge geometry job (mnc_edge_cull.cpp, the hooks,
# and mnc_edge_cull_native.cpp, the cull) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.
# The lifted job calls the hooks only when it was lifted with
#   spu_lifter.py ... --native-entry 0x83E0=mnc_edge_cull_entry --native-exit 0x83E0-0x92F4=mnc_edge_cull_exit

set(MNC_EDGE_CULL_SOURCES
	"${CMAKE_CURRENT_LIST_DIR}/mnc_edge_cull.cpp"
	"${CMAKE_CURRENT_LIST_DIR}/mnc_edge_cull_native.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_EDGE_CULL_SOURCES})

# spu_context.h and spu_helpers.h are the SPU runtime's headers, written as C. They are taken
# as system headers: what GCC and Clang have to say about them as C++ (memset on a union,
# static helpers a file does not use) is not about our code, and our own warnings stay on.
# The cull uses AVX2 and FMA, like the lifted SPU code it replaces, and must not have a
# multiply and an add fused where the SPU code keeps them apart (-ffp-contract=off).
set_source_files_properties(${MNC_EDGE_CULL_SOURCES} PROPERTIES
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/runtime/spu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-Wall;-Wextra;-mavx2;-mfma;-ffp-contract=off")
