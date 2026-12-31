# mnc: where the parts of the HUD sit (mnc_hud_place.cpp).
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_HUD_PLACE_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_hud_place.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_HUD_PLACE_SOURCE})

# Every call to the lifted functions that draw a movie and a clip (in their C++ mangled names) goes to ours instead,
# which call the lifted ones.
target_link_options(${PORT_TARGET} PRIVATE
	"LINKER:--wrap=_Z13func_005C1000P11ppu_context"
	"LINKER:--wrap=_Z13func_005BAE10P11ppu_context")

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_HUD_PLACE_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-isystem${RECOMP_DIR};-isystem${PS3RECOMP_DIR}/runtime/ppu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-isystem${PS3RECOMP_DIR}/libs/video;-Wall;-Wextra")
