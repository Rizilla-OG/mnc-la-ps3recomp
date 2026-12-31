# mnc: adds the record of who works and who waits (mnc_frame_trace.cpp) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_FRAME_TRACE_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_frame_trace.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_FRAME_TRACE_SOURCE})
set_source_files_properties(${MNC_FRAME_TRACE_SOURCE} PROPERTIES COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/include;-Wall;-Wextra")

# The waits of our own code pass through that file.
target_link_options(${PORT_TARGET} PRIVATE "LINKER:--wrap=pthread_cond_wait,--wrap=pthread_cond_timedwait,--wrap=nanosleep,--wrap=usleep")
