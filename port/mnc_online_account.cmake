# mnc: online play, accounts at our own server: the connection to it (mnc_online_server.cpp), the sign-in
# (mnc_online_account.cpp), its window (mnc_sign_in_form.cpp), the friends (mnc_online_friends.cpp), the game's own
# connections (mnc_online_streams.cpp), what the players send to each other (mnc_online_network.cpp) and a Wi-Fi radio
# that must not sleep meanwhile (mnc_online_radio.cpp).
# Needs mnc_trophy_popup.cmake for the drawing and the notices, and mnc_graphics_menu.cmake, whose menu opens the window.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

find_package(OpenSSL 3.0 REQUIRED COMPONENTS SSL Crypto)

set(MNC_ONLINE_ACCOUNT_SOURCES
	"${CMAKE_CURRENT_LIST_DIR}/mnc_online_server.cpp"
	"${CMAKE_CURRENT_LIST_DIR}/mnc_online_account.cpp"
	"${CMAKE_CURRENT_LIST_DIR}/mnc_online_friends.cpp"
	"${CMAKE_CURRENT_LIST_DIR}/mnc_online_network.cpp"
	"${CMAKE_CURRENT_LIST_DIR}/mnc_online_radio.cpp"
	"${CMAKE_CURRENT_LIST_DIR}/mnc_online_streams.cpp"
	"${CMAKE_CURRENT_LIST_DIR}/mnc_sign_in_form.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_ONLINE_ACCOUNT_SOURCES})
target_link_libraries(${PORT_TARGET} PRIVATE OpenSSL::SSL OpenSSL::Crypto)

# Every call to the lifted function that makes the address of the game's login service (EBOOT 0x007BDAB8, in its C++
# mangled name) goes to our function instead, which calls the lifted one itself.
target_link_options(${PORT_TARGET} PRIVATE "LINKER:--wrap=_Z13func_007BDAB8P11ppu_context")

# The same for the start of a request to the storage service (EBOOT 0x007C14E0).
target_link_options(${PORT_TARGET} PRIVATE "LINKER:--wrap=_Z13func_007C14E0P11ppu_context")

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR. The runtime's headers are written as C and are
# taken as system headers; our own warnings stay on for our code.
set_source_files_properties(${MNC_ONLINE_ACCOUNT_SOURCES} PROPERTIES
	INCLUDE_DIRECTORIES "${RECOMP_DIR};${PS3RECOMP_DIR}/runtime/ppu;${PS3RECOMP_DIR}/runtime;${PS3RECOMP_DIR}/include"
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/libs/network;-isystem${PS3RECOMP_DIR}/libs/video;-isystem${PS3RECOMP_DIR}/libs/input;-isystem${PS3RECOMP_DIR}/libs/font;-Wall;-Wextra")
