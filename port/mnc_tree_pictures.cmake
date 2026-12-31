# mnc: draws the pictures of distant trees as often as on the console, not in every frame (mnc_tree_pictures.cpp).
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.

set(MNC_TREE_PICTURES_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_tree_pictures.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_TREE_PICTURES_SOURCE})

# Every call to this lifted function (in its C++ mangled name) goes to ours instead, which calls the lifted one itself.
# tools/ppu_registers reads the name here too, so it is written out.
target_link_options(${PORT_TARGET} PRIVATE
	"LINKER:--wrap=_Z13func_00100E40P11ppu_context")

# ppu_recomp.h is the lifted code's header, in the build's RECOMP_DIR; our own warnings stay
# on for our code.
set_source_files_properties(${MNC_TREE_PICTURES_SOURCE} PROPERTIES
	INCLUDE_DIRECTORIES "${RECOMP_DIR};${PS3RECOMP_DIR}/runtime/ppu;${PS3RECOMP_DIR}/runtime;${PS3RECOMP_DIR}/include"
	COMPILE_OPTIONS "-Wall;-Wextra")
