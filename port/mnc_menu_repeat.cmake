# mnc: adds the menus' button repeat in real time (mnc_menu_repeat.cpp) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_MENU_REPEAT_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_menu_repeat.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_MENU_REPEAT_SOURCE})

# Every call to the lifted update of the menus' input handler (EBOOT 0x00280910, in its C++ mangled
# name) goes to our function instead, which calls the lifted one itself.
target_link_options(${PORT_TARGET} PRIVATE "LINKER:--wrap=_Z13func_00280910P11ppu_context")

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_MENU_REPEAT_SOURCE} PROPERTIES
	INCLUDE_DIRECTORIES "${RECOMP_DIR};${PS3RECOMP_DIR}/runtime/ppu;${PS3RECOMP_DIR}/runtime;${PS3RECOMP_DIR}/include"
	COMPILE_OPTIONS "-Wall;-Wextra")
