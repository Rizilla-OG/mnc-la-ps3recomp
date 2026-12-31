# mnc: adds the client's side of online play (mnc_online.cpp) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target. Needs mnc_online_account.cmake.

set(MNC_ONLINE_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_online.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_ONLINE_SOURCE})

# Every call to the lifted attribute reader of the menu files (EBOOT 0x00726E68, in its C++ mangled
# name) goes to our function instead, which calls the lifted one itself.
target_link_options(${PORT_TARGET} PRIVATE "LINKER:--wrap=_Z13func_00726E68P11ppu_context")

# The same for the question for this console's own address (EBOOT 0x00745298).
target_link_options(${PORT_TARGET} PRIVATE "LINKER:--wrap=_Z13func_00745298P11ppu_context")

# And for the check before every page for playing with others (EBOOT 0x001DA0A0).
target_link_options(${PORT_TARGET} PRIVATE "LINKER:--wrap=_Z13func_001DA0A0P11ppu_context")

# And for the opening of a result report at the start of a race (EBOOT 0x007D3C60).
target_link_options(${PORT_TARGET} PRIVATE "LINKER:--wrap=_Z13func_007D3C60P11ppu_context")

# And for the steps before that: the host asks for a report (EBOOT 0x007D4820), then the host (EBOOT 0x007D42E0) and the
# guests (EBOOT 0x007D4BA8) register for it.
target_link_options(${PORT_TARGET} PRIVATE "LINKER:--wrap=_Z13func_007D4820P11ppu_context")
target_link_options(${PORT_TARGET} PRIVATE "LINKER:--wrap=_Z13func_007D42E0P11ppu_context")
target_link_options(${PORT_TARGET} PRIVATE "LINKER:--wrap=_Z13func_007D4BA8P11ppu_context")

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_ONLINE_SOURCE} PROPERTIES
	INCLUDE_DIRECTORIES "${RECOMP_DIR};${PS3RECOMP_DIR}/runtime/ppu;${PS3RECOMP_DIR}/runtime;${PS3RECOMP_DIR}/include"
	COMPILE_OPTIONS "-Wall;-Wextra")
