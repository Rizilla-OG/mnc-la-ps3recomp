# mnc: adds the SPU task programs this port lifts its own way (mnc_spu_tasks.cpp) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.
# MNC_SPU_TASKS_DIR points at the lifted output (generated, never committed). It is made from the
# programs the template extracts into the build tree, generated_spu/spu_bedbd327.../ and spu_67b50fec.../
# (code.bin and functions.json), with ps3recomp's tools/spu_lifter.py:
#   spu_lifter.py code.bin --base 0x3000 --functions functions.json --symbol-prefix mctask_5061_
#     --gpr-locals --replace 0x7A88=0x14FF1CD3:0x04001D53 -o <MNC_SPU_TASKS_DIR>/mctask_5061
#     --native-entry 0x19D0C=mnc_collision_mesh_entry,0x1A198=mnc_collision_mesh_kept
# (the last line for mnc_collision_mesh.cmake)
#   spu_lifter.py code.bin --base 0x3000 --functions functions.json --symbol-prefix mctask_0ef3_
#     --gpr-locals --native-entry 0x5A40=mnc_inflate_entry -o <MNC_SPU_TASKS_DIR>/mctask_0ef3
# (the hook is for mnc_inflate.cmake)

if(NOT DEFINED MNC_SPU_TASKS_DIR)
	message(FATAL_ERROR "mnc: set MNC_SPU_TASKS_DIR to the folder with the port's own SPU task lifts")
endif()

set(MNC_SPU_TASKS_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_spu_tasks.cpp")
set(MNC_SPU_TASKS_LIFTED
	"${MNC_SPU_TASKS_DIR}/mctask_5061/spu_recomp.c"
	"${MNC_SPU_TASKS_DIR}/mctask_0ef3/spu_recomp.c")
target_sources(${PORT_TARGET} PRIVATE ${MNC_SPU_TASKS_SOURCE} ${MNC_SPU_TASKS_LIFTED})

# The same settings as the lifted SPURS jobs (mnc_spu_jobs.cmake).
set_source_files_properties(${MNC_SPU_TASKS_LIFTED} PROPERTIES
	INCLUDE_DIRECTORIES "${PS3RECOMP_DIR}/runtime/spu"
	COMPILE_DEFINITIONS SPU_USE_DISPATCH_MT
	COMPILE_OPTIONS "-O2")

# The SPU's float rules done by the CPU itself, see MNC_SPU_GEOMETRY_RZ_FLOAT in mnc_spu_jobs.cmake.
# Needs AVX2 and FMA3 (Haswell, Zen and later).
option(MNC_SPU_TASKS_RZ_FLOAT "Build the port's own SPU task lifts with the native round-toward-zero SPU float helpers" ON)
if(MNC_SPU_TASKS_RZ_FLOAT AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
	set_property(SOURCE ${MNC_SPU_TASKS_LIFTED} APPEND PROPERTY
		COMPILE_OPTIONS "-mavx2;-mfma;-ffp-contract=off")
	set_property(SOURCE ${MNC_SPU_TASKS_LIFTED} APPEND PROPERTY
		COMPILE_DEFINITIONS SPU_RZ_FLOAT)
endif()

# The runtime's headers; our own warnings stay on for our code.
set_source_files_properties(${MNC_SPU_TASKS_SOURCE} PROPERTIES
	INCLUDE_DIRECTORIES "${PS3RECOMP_DIR}/runtime/spu;${PS3RECOMP_DIR}/runtime;${PS3RECOMP_DIR}/include"
	COMPILE_OPTIONS "-Wall;-Wextra")
