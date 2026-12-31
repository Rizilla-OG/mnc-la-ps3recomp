# mnc: adds the choice of weather and traffic (mnc_world_options.cpp) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target. Needs
# mnc_game_clock.cmake, which calls it once a frame.

set(MNC_WORLD_OPTIONS_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_world_options.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_WORLD_OPTIONS_SOURCE})

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_WORLD_OPTIONS_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-isystem${RECOMP_DIR};-isystem${PS3RECOMP_DIR}/runtime/ppu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-Wall;-Wextra")
