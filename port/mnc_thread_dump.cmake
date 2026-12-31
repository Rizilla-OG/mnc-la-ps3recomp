# mnc: adds the Linux thread-stack dumper (mnc_thread_dump.cpp) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_THREAD_DUMP_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_thread_dump.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_THREAD_DUMP_SOURCE})

# port_extension.h lives in the template folder; our own warnings stay on for our code.
set_source_files_properties(${MNC_THREAD_DUMP_SOURCE} PROPERTIES
	INCLUDE_DIRECTORIES "${PS3RECOMP_DIR}/templates/project"
	COMPILE_OPTIONS "-Wall;-Wextra")
