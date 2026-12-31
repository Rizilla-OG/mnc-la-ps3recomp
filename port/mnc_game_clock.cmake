# mnc: adds the real-time game clock (mnc_game_clock.cpp) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_GAME_CLOCK_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_game_clock.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_GAME_CLOCK_SOURCE})

# Every call to the lifted clock Update (EBOOT 0x004C5DD0, in its C++ mangled name) goes to our
# function instead, which calls the lifted one itself.
target_link_options(${PORT_TARGET} PRIVATE "LINKER:--wrap=_Z13func_004C5DD0P11ppu_context")

# The same for the rounding of zoom lengths (EBOOT 0x00285BE0), which our function replaces.
target_link_options(${PORT_TARGET} PRIVATE "LINKER:--wrap=_Z13func_00285BE0P11ppu_context")

# And for the camera flights into cutscenes (EBOOT 0x0029AF18); ours calls the lifted one.
target_link_options(${PORT_TARGET} PRIVATE "LINKER:--wrap=_Z13func_0029AF18P11ppu_context")

# And for the end of every zoom and zoom part (EBOOT 0x00287B28); ours calls the lifted one, unless the
# zoom had only just begun.
target_link_options(${PORT_TARGET} PRIVATE "LINKER:--wrap=_Z13func_00287B28P11ppu_context")

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_GAME_CLOCK_SOURCE} PROPERTIES
	INCLUDE_DIRECTORIES "${RECOMP_DIR};${PS3RECOMP_DIR}/runtime/ppu;${PS3RECOMP_DIR}/runtime;${PS3RECOMP_DIR}/include"
	COMPILE_OPTIONS "-Wall;-Wextra")
