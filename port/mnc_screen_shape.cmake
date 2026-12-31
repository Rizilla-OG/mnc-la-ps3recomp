# mnc: pictures of another shape than 16:9 (mnc_screen_shape.cpp).
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_SCREEN_SHAPE_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_screen_shape.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_SCREEN_SHAPE_SOURCE})

# Every call to the lifted functions that work out a camera and make a view flat (in their C++ mangled names) goes to
# ours instead, which call the lifted ones.
target_link_options(${PORT_TARGET} PRIVATE
	"LINKER:--wrap=_Z13func_00536358P11ppu_context"
	"LINKER:--wrap=_Z13func_005361C8P11ppu_context")

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_SCREEN_SHAPE_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-isystem${RECOMP_DIR};-isystem${PS3RECOMP_DIR}/runtime/ppu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-isystem${PS3RECOMP_DIR}/libs/video;-Wall;-Wextra")
