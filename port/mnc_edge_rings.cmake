# mnc: adds the Edge geometry ring divider (mnc_edge_rings.cpp) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_EDGE_RINGS_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_edge_rings.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_EDGE_RINGS_SOURCE})

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_EDGE_RINGS_SOURCE} PROPERTIES
	INCLUDE_DIRECTORIES "${RECOMP_DIR};${PS3RECOMP_DIR}/runtime/ppu;${PS3RECOMP_DIR}/runtime;${PS3RECOMP_DIR}/include"
	COMPILE_OPTIONS "-Wall;-Wextra")
