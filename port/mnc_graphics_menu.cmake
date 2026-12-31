# mnc: adds the graphics settings and the exit entry of the pause menu (mnc_graphics_menu.cpp) to the game
# target. Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_GRAPHICS_MENU_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_graphics_menu.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_GRAPHICS_MENU_SOURCE})

# Every call to the two lifted functions of the pause menu's panel (EBOOT 0x00458E98 builds its lists,
# EBOOT 0x00460188 handles its events; in their C++ mangled names) goes to our functions instead, which
# call the lifted ones themselves.
target_link_options(${PORT_TARGET} PRIVATE
	"LINKER:--wrap=_Z13func_00458E98P11ppu_context"
	"LINKER:--wrap=_Z13func_00460188P11ppu_context")

# The pages ONLINE ACCOUNT and FRIENDS need mnc_online_account.cmake, and VOICE CHAT mnc_voice_chat.cmake.

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_GRAPHICS_MENU_SOURCE} PROPERTIES
	INCLUDE_DIRECTORIES "${RECOMP_DIR};${PS3RECOMP_DIR}/runtime/ppu;${PS3RECOMP_DIR}/runtime;${PS3RECOMP_DIR}/include;${PS3RECOMP_DIR}/libs/video"
	COMPILE_OPTIONS "-Wall;-Wextra")
