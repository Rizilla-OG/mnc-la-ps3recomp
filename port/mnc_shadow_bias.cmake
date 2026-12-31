# mnc: adds the depth bias of the shadow maps (mnc_shadow_bias.cpp) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_SHADOW_BIAS_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_shadow_bias.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_SHADOW_BIAS_SOURCE})

# Only the two headers of the draw engine and the renderer are needed.
set_source_files_properties(${MNC_SHADOW_BIAS_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/libs/video;-isystem${PS3RECOMP_DIR}/include;-Wall;-Wextra")
