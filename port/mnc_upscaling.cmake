# mnc: describes the game's scene to the runtime's upscaler (mnc_upscaling.cpp).
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_UPSCALING_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_upscaling.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_UPSCALING_SOURCE})

# Our own warnings stay on for our code.
set_source_files_properties(${MNC_UPSCALING_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-Wall;-Wextra")
