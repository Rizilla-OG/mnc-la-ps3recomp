# mnc: keeps the timers of the game's scripts right at high frame rates (mnc_script_timers.cpp).
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_SCRIPT_TIMERS_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_script_timers.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_SCRIPT_TIMERS_SOURCE})

# Every call to the lifted function (in its C++ mangled name) goes to ours instead, which calls the lifted one.
target_link_options(${PORT_TARGET} PRIVATE
	"LINKER:--wrap=_Z13func_006A1318P11ppu_context")

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_SCRIPT_TIMERS_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-isystem${RECOMP_DIR};-isystem${PS3RECOMP_DIR}/runtime/ppu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-Wall;-Wextra")
