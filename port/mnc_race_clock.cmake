# mnc: keeps the clock of a race right at high frame rates (mnc_race_clock.cpp).
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_RACE_CLOCK_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_race_clock.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_RACE_CLOCK_SOURCE})

# Every call to the lifted function (in its C++ mangled name) goes to ours instead, which calls the lifted one.
target_link_options(${PORT_TARGET} PRIVATE
	"LINKER:--wrap=_Z13func_002268F0P11ppu_context")

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_RACE_CLOCK_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-isystem${RECOMP_DIR};-isystem${PS3RECOMP_DIR}/runtime/ppu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-Wall;-Wextra")
