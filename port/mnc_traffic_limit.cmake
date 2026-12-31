# mnc: more traffic cars at once than on the console (mnc_traffic_limit.cpp).
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_TRAFFIC_LIMIT_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_traffic_limit.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_TRAFFIC_LIMIT_SOURCE})

# Every call to these lifted functions (in their C++ mangled names) goes to ours instead, which call the
# lifted ones: making and taking down the lists of cars, taking a car from one, preparing a new car.
target_link_options(${PORT_TARGET} PRIVATE
	"LINKER:--wrap=_Z13func_0033A610P11ppu_context"
	"LINKER:--wrap=_Z13func_0033BF00P11ppu_context"
	"LINKER:--wrap=_Z13func_003384B0P11ppu_context"
	"LINKER:--wrap=_Z13func_00363BF8P11ppu_context")

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_TRAFFIC_LIMIT_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-isystem${RECOMP_DIR};-isystem${PS3RECOMP_DIR}/runtime/ppu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-Wall;-Wextra")
