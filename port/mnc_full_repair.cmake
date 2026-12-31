# mnc: lets a repair take the scratches off a car's paint too (mnc_full_repair.cpp).
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_FULL_REPAIR_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_full_repair.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_FULL_REPAIR_SOURCE})

# Every call to the lifted function that asks for the quick reset (in its C++ mangled name) goes to ours instead.
target_link_options(${PORT_TARGET} PRIVATE "LINKER:--wrap=_Z13func_000F4548P11ppu_context")

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_FULL_REPAIR_SOURCE} PROPERTIES
	INCLUDE_DIRECTORIES "${RECOMP_DIR};${PS3RECOMP_DIR}/runtime/ppu;${PS3RECOMP_DIR}/runtime;${PS3RECOMP_DIR}/include"
	COMPILE_OPTIONS "-Wall;-Wextra")
