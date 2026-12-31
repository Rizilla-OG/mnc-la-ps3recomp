# mnc: online play, voice chat: the talk button, the settings and the sign for it (mnc_voice_chat.cpp).
# Needs mnc_game_clock.cmake, which calls it once a frame, and mnc_trophy_popup.cmake for the drawing. The runtime needs
# Opus for the voice itself (PS3RECOMP_VOICE); without it the menu shows nothing of this.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_VOICE_CHAT_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_voice_chat.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_VOICE_CHAT_SOURCE})

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR. The runtime's headers are written as C and are
# taken as system headers; our own warnings stay on for our code.
set_source_files_properties(${MNC_VOICE_CHAT_SOURCE} PROPERTIES
	INCLUDE_DIRECTORIES "${RECOMP_DIR};${PS3RECOMP_DIR}/runtime/ppu;${PS3RECOMP_DIR}/runtime;${PS3RECOMP_DIR}/include"
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/libs/audio;-isystem${PS3RECOMP_DIR}/libs/video;-isystem${PS3RECOMP_DIR}/libs/input;-isystem${PS3RECOMP_DIR}/libs/font;-Wall;-Wextra")
