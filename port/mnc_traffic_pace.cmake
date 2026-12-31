# mnc: far traffic and pedestrians think in every second or fourth frame and glide in between
# (mnc_traffic_pace.cpp). Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_TRAFFIC_PACE_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_traffic_pace.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_TRAFFIC_PACE_SOURCE})

# Every call to these lifted functions (in their C++ mangled names) goes to ours instead, which call the
# lifted ones themselves: the update of all ambients, the carrying over of one to the next copy, and the
# three steps of a car and of a pedestrian.
target_link_options(${PORT_TARGET} PRIVATE
	"LINKER:--wrap=_Z13func_0033E9F8P11ppu_context"
	"LINKER:--wrap=_Z13func_0032D1B0P11ppu_context"
	"LINKER:--wrap=_Z13func_0034EC68P11ppu_context"
	"LINKER:--wrap=_Z13func_0034EC98P11ppu_context"
	"LINKER:--wrap=_Z13func_00365E08P11ppu_context"
	"LINKER:--wrap=_Z13func_00345A78P11ppu_context"
	"LINKER:--wrap=_Z13func_00345A48P11ppu_context"
	"LINKER:--wrap=_Z13func_00348458P11ppu_context")

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_TRAFFIC_PACE_SOURCE} PROPERTIES
	INCLUDE_DIRECTORIES "${RECOMP_DIR};${PS3RECOMP_DIR}/runtime/ppu;${PS3RECOMP_DIR}/runtime;${PS3RECOMP_DIR}/include"
	COMPILE_OPTIONS "-Wall;-Wextra")
