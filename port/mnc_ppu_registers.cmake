# mnc_ppu_registers.cmake: a port extension for translated PPU code that tools/ppu_registers has
# converted (RECOMP_DIR is then its output folder). That code includes ppu_vector_ops.h and
# ppu_memory_ops.h from here.
# Without it, the same code builds as the translator wrote it.
target_include_directories(${PORT_TARGET} PRIVATE "${CMAKE_CURRENT_LIST_DIR}")

# The table of lines where a store of converted code has to do more (ppu_memory_ops.h).
set(MNC_GUEST_MEMORY_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_guest_memory.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_GUEST_MEMORY_SOURCE})
set_source_files_properties(${MNC_GUEST_MEMORY_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/runtime/ppu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-Wall;-Wextra")
