# mnc: adds our own commands of the render job (mnc_render_commands.cpp and the files it calls) to the game target.
# mnc_render_loaders.cmake is needed too.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.
# The lifted job calls the hooks only when it was lifted with
#   spu_lifter.py ... --native-entry 0xA680=mnc_render_command_entry

set(MNC_RENDER_COMMANDS_SOURCES
	"${CMAKE_CURRENT_LIST_DIR}/mnc_render_commands.cpp"
	"${CMAKE_CURRENT_LIST_DIR}/mnc_render_draw.cpp"
	"${CMAKE_CURRENT_LIST_DIR}/mnc_render_effects.cpp"
	"${CMAKE_CURRENT_LIST_DIR}/mnc_render_matrices.cpp"
	"${CMAKE_CURRENT_LIST_DIR}/mnc_render_meshes.cpp"
	"${CMAKE_CURRENT_LIST_DIR}/mnc_render_state.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_RENDER_COMMANDS_SOURCES})

# The SPU runtime's headers are written as C. They are taken as system headers, so that our own
# warnings stay on for our code only.
set_source_files_properties(${MNC_RENDER_COMMANDS_SOURCES} PROPERTIES
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/runtime/spu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-Wall;-Wextra")

# The matrix products use the runtime's exact SPU float helpers, in the form that needs FMA3.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
	set_property(SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_render_matrices.cpp" APPEND PROPERTY
		COMPILE_OPTIONS "-mavx2;-mfma;-ffp-contract=off")
	set_property(SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_render_matrices.cpp" APPEND PROPERTY
		COMPILE_DEFINITIONS SPU_RZ_FLOAT)
endif()

# GCC takes variables in the inlined helpers for uninitialized that are set through a pointer.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
	set_property(SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_render_matrices.cpp" APPEND PROPERTY
		COMPILE_OPTIONS "-Wno-maybe-uninitialized")
endif()
