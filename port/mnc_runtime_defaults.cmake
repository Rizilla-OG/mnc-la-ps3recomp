# mnc: adds the port's runtime defaults (mnc_runtime_defaults.cpp) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_RUNTIME_DEFAULTS_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_runtime_defaults.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_RUNTIME_DEFAULTS_SOURCE})

# Our own warnings stay on for our code.
set_source_files_properties(${MNC_RUNTIME_DEFAULTS_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-Wall;-Wextra")
