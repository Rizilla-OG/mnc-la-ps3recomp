# mnc: lets the frame rate go past the audio engine's pace (mnc_audio_pacing.cpp).
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_AUDIO_PACING_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_audio_pacing.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_AUDIO_PACING_SOURCE})

# Every call to these lifted functions (in their C++ mangled names) goes to ours instead, which call the
# lifted ones themselves: a pass of the audio engine, the main thread's two hand-overs to it, and the first
# thing main does after the physics steps.
target_link_options(${PORT_TARGET} PRIVATE
	"LINKER:--wrap=_Z13func_006FDD88P11ppu_context"
	"LINKER:--wrap=_Z13func_00703280P11ppu_context"
	"LINKER:--wrap=_Z13func_00703C60P11ppu_context"
	"LINKER:--wrap=_Z13func_00131870P11ppu_context")

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_AUDIO_PACING_SOURCE} PROPERTIES
	INCLUDE_DIRECTORIES "${RECOMP_DIR};${PS3RECOMP_DIR}/runtime/ppu;${PS3RECOMP_DIR}/runtime;${PS3RECOMP_DIR}/include"
	COMPILE_OPTIONS "-Wall;-Wextra")
