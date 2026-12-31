# mnc: adds the quick look at a task's end (mnc_task_wait.cpp) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_TASK_WAIT_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_task_wait.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_TASK_WAIT_SOURCE})

# Every call to the two lifted functions that wait for tasks (EBOOT 0x004BDB00 and 0x004BDB78, in their
# C++ mangled names) and to the main function of the animation scheduler's thread (0x009C17D8) goes to our
# functions instead, which call the lifted ones themselves.
target_link_options(${PORT_TARGET} PRIVATE
	"LINKER:--wrap=_Z13func_004BDB00P11ppu_context,--wrap=_Z13func_004BDB78P11ppu_context,--wrap=_Z13func_009C17D8P11ppu_context")

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_TASK_WAIT_SOURCE} PROPERTIES
	INCLUDE_DIRECTORIES "${RECOMP_DIR};${PS3RECOMP_DIR}/runtime/ppu;${PS3RECOMP_DIR}/runtime;${PS3RECOMP_DIR}/include"
	COMPILE_OPTIONS "-Wall;-Wextra")
