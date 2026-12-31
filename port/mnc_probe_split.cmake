# mnc: shares the traffic's probes out evenly over their SPU jobs (mnc_probe_split.cpp).
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_PROBE_SPLIT_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_probe_split.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_PROBE_SPLIT_SOURCE})

# Every call to the lifted function that starts the jobs (in its C++ mangled name) goes to ours instead, which
# calls the lifted one itself.
target_link_options(${PORT_TARGET} PRIVATE "LINKER:--wrap=_Z13func_005FB568P11ppu_context")

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_PROBE_SPLIT_SOURCE} PROPERTIES
	INCLUDE_DIRECTORIES "${RECOMP_DIR};${PS3RECOMP_DIR}/runtime/ppu;${PS3RECOMP_DIR}/runtime;${PS3RECOMP_DIR}/include"
	COMPILE_OPTIONS "-Wall;-Wextra")
