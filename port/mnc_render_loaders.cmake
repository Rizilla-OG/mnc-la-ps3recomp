# mnc: adds the native loaders of the render job (mnc_render_loaders.cpp) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.
# The lifted job calls the hooks only when it was lifted with
#   spu_lifter.py ... --native-entry 0x4BF8=mnc_load_material_entry,0x5EB8=mnc_load_effect_entry
#                     --native-exit 0x4BF8-0x4C64=mnc_load_material_exit,0x5EB8-0x5EFC=mnc_load_effect_exit

set(MNC_RENDER_LOADERS_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_render_loaders.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_RENDER_LOADERS_SOURCE})

# The SPU runtime's headers are written as C. They are taken as system headers, so that our own
# warnings stay on for our code only.
set_source_files_properties(${MNC_RENDER_LOADERS_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/runtime/spu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-Wall;-Wextra")
