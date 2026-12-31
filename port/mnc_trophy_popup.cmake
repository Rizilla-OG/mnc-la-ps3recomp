# mnc: the notice when a trophy is unlocked (mnc_trophy_popup.cpp), and the drawing that it shares with the sign-in window
# (mnc_picture.cpp).
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_TROPHY_POPUP_SOURCES "${CMAKE_CURRENT_LIST_DIR}/mnc_trophy_popup.cpp" "${CMAKE_CURRENT_LIST_DIR}/mnc_picture.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_TROPHY_POPUP_SOURCES})

# The image and font readers (stb) are the runtime's, which also compiles them. Its headers are written as C and are
# taken as system headers, so that our own warnings stay on for our code only.
set_source_files_properties(${MNC_TROPHY_POPUP_SOURCES} PROPERTIES
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/include;-isystem${PS3RECOMP_DIR}/libs/network;-isystem${PS3RECOMP_DIR}/libs/video;-isystem${PS3RECOMP_DIR}/libs/codec;-isystem${PS3RECOMP_DIR}/libs/font;-Wall;-Wextra")
