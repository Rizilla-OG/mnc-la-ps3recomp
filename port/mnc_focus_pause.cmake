# mnc: stops the game while the player is at another window (mnc_focus_pause.cpp).
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target. Needs
# mnc_game_clock.cmake, which calls it once a frame.

set(MNC_FOCUS_PAUSE_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_focus_pause.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_FOCUS_PAUSE_SOURCE})

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR. The runtime's window and sound are taken as system
# headers; our own warnings stay on for our code.
set_source_files_properties(${MNC_FOCUS_PAUSE_SOURCE} PROPERTIES
	INCLUDE_DIRECTORIES "${RECOMP_DIR};${PS3RECOMP_DIR}/runtime/ppu;${PS3RECOMP_DIR}/runtime;${PS3RECOMP_DIR}/include"
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/libs/video;-isystem${PS3RECOMP_DIR}/libs/audio;-isystem${PS3RECOMP_DIR}/include;-Wall;-Wextra")
