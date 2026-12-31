# mnc: draws the far shadow maps less often than every frame (mnc_shadow_pace.cpp).
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_SHADOW_PACE_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_shadow_pace.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_SHADOW_PACE_SOURCE})

# Every call to these lifted functions (in their C++ mangled names) goes to ours instead, which call the lifted
# ones themselves: the begin and the end of a pass, the fit of a map, the corners of a slice, the clear of the atlas, and
# the begin and the end of a tile.
# tools/ppu_registers reads the names here too, so they are written out.
target_link_options(${PORT_TARGET} PRIVATE
	"LINKER:--wrap=_Z13func_00135270P11ppu_context"
	"LINKER:--wrap=_Z13func_000F2368P11ppu_context"
	"LINKER:--wrap=_Z13func_000F3868P11ppu_context"
	"LINKER:--wrap=_Z13func_005B40E0P11ppu_context"
	"LINKER:--wrap=_Z13func_005B23F0P11ppu_context"
	"LINKER:--wrap=_Z13func_005B33E0P11ppu_context"
	"LINKER:--wrap=_Z13func_005B4170P11ppu_context"
	"LINKER:--wrap=_Z13func_005B3C00P11ppu_context")

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_SHADOW_PACE_SOURCE} PROPERTIES
	INCLUDE_DIRECTORIES "${RECOMP_DIR};${PS3RECOMP_DIR}/runtime/ppu;${PS3RECOMP_DIR}/runtime;${PS3RECOMP_DIR}/include"
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/libs/video;-Wall;-Wextra")
