# mnc: adds the rival drivers' planning by time (mnc_driver_planner.cpp) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.
# The lifted job calls the hooks only when it was lifted with
#   spu_lifter.py ... --native-entry 0x7F20=mnc_driver_planner_begin,0x8078=mnc_driver_planner_step

set(MNC_DRIVER_PLANNER_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_driver_planner.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_DRIVER_PLANNER_SOURCE})

# The runtime's headers are written as C. They are taken as system headers, so that our own
# warnings stay on for our code only.
set_source_files_properties(${MNC_DRIVER_PLANNER_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/runtime/spu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-Wall;-Wextra")
