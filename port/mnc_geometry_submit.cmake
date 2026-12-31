# mnc: adds the native geometry submit of the render job (mnc_geometry_submit.cpp), with its test for meshes
# outside the view (mnc_mesh_view.cpp), to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.
# The lifted job calls the hooks only when it was lifted with
#   spu_lifter.py ... --native-entry 0x8280=mnc_geometry_submit_entry --native-exit 0x8280-0x92DC=mnc_geometry_submit_exit

set(MNC_GEOMETRY_SUBMIT_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_geometry_submit.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_GEOMETRY_SUBMIT_SOURCE} "${CMAKE_CURRENT_LIST_DIR}/mnc_mesh_view.cpp")

# The SPU runtime's headers are written as C. They are taken as system headers, so that our own
# warnings stay on for our code only.
set_source_files_properties(${MNC_GEOMETRY_SUBMIT_SOURCE} "${CMAKE_CURRENT_LIST_DIR}/mnc_mesh_view.cpp" PROPERTIES
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/runtime/spu;-isystem${PS3RECOMP_DIR}/libs/video;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-Wall;-Wextra")
