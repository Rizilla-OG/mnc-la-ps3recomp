# mnc: adds the native test for which views see an object (mnc_object_views.cpp) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.
# The lifted job (mcjob_5452) calls the hooks only when it was lifted with these options of spu_lifter.py:
#   --native-entry 0x16B0=mnc_object_views_entry --native-exit 0x16B0-0x2050=mnc_object_views_exit

set(MNC_OBJECT_VIEWS_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_object_views.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_OBJECT_VIEWS_SOURCE})

# The SPU runtime's headers are written as C. They are taken as system headers, so that our own
# warnings stay on for our code only. The code needs AVX2 and FMA3 (Haswell, Zen and later).
set_source_files_properties(${MNC_OBJECT_VIEWS_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/runtime/spu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-mavx2;-mfma;-ffp-contract=off;-Wall;-Wextra")
