# mnc: runs the HUD's scripts at their own speed (mnc_hud_rate.cpp).
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target. Needs
# mnc_game_clock.cmake, which calls it once a frame.

set(MNC_HUD_RATE_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_hud_rate.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_HUD_RATE_SOURCE})

# Every call to these lifted functions (in their C++ mangled names) goes to ours instead, which call the
# lifted ones: the update of a movie, and setting a number in one.
target_link_options(${PORT_TARGET} PRIVATE
	"LINKER:--wrap=_Z13func_002D02E8P11ppu_context"
	"LINKER:--wrap=_Z13func_005C2E90P11ppu_context")

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_HUD_RATE_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-isystem${RECOMP_DIR};-isystem${PS3RECOMP_DIR}/runtime/ppu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-Wall;-Wextra")
