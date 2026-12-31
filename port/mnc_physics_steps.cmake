# mnc: adds the choice of physics steps in a frame (mnc_physics_steps.cpp) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_PHYSICS_STEPS_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_physics_steps.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_PHYSICS_STEPS_SOURCE})

# Every call to the lifted function that tells the main loop how many steps a frame gets (EBOOT
# 0x00152FB8, in its C++ mangled name) goes to our function instead, which calls the lifted one itself.
target_link_options(${PORT_TARGET} PRIVATE "LINKER:--wrap=_Z13func_00152FB8P11ppu_context")

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_PHYSICS_STEPS_SOURCE} PROPERTIES
	INCLUDE_DIRECTORIES "${RECOMP_DIR};${PS3RECOMP_DIR}/runtime/ppu;${PS3RECOMP_DIR}/runtime;${PS3RECOMP_DIR}/include"
	COMPILE_OPTIONS "-Wall;-Wextra")
