# mnc: adds the native inner loop of the game's unzip task (mnc_inflate.cpp) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.
# The task's translation (mnc_spu_tasks.cmake, which has the whole command) calls it only when it was lifted with
#   spu_lifter.py ... --native-entry 0x5A40=mnc_inflate_entry

set(MNC_INFLATE_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_inflate.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_INFLATE_SOURCE})

# The SPU runtime's headers are written as C. They are taken as system headers, so that our own
# warnings stay on for our code only.
set_source_files_properties(${MNC_INFLATE_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/runtime/spu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-Wall;-Wextra")
