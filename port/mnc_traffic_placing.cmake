# mnc: traffic and people that would be thrown out again at once are not made (mnc_traffic_placing.cpp).
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_TRAFFIC_PLACING_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_traffic_placing.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_TRAFFIC_PLACING_SOURCE})

# Every call to these lifted functions (in their C++ mangled names) goes to ours instead, which call the
# lifted ones themselves: a request for a new car or pedestrian, a request to take one away, the choice of
# places for pedestrians, and the manager of it all.
target_link_options(${PORT_TARGET} PRIVATE
	"LINKER:--wrap=_Z13func_00339700P11ppu_context"
	"LINKER:--wrap=_Z13func_0033C9E8P11ppu_context"
	"LINKER:--wrap=_Z13func_0035DBC8P11ppu_context"
	"LINKER:--wrap=_Z13func_0035EC90P11ppu_context")

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_TRAFFIC_PLACING_SOURCE} PROPERTIES
	INCLUDE_DIRECTORIES "${RECOMP_DIR};${PS3RECOMP_DIR}/runtime/ppu;${PS3RECOMP_DIR}/runtime;${PS3RECOMP_DIR}/include"
	COMPILE_OPTIONS "-Wall;-Wextra")
