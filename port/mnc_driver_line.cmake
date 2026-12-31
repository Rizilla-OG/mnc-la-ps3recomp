# mnc: adds the native parts of the rivals' planner to the game target: the obstacles that do not matter
# (mnc_driver_obstacles.cpp), the road along a line (mnc_driver_road.cpp) and the speeds on it (mnc_driver_speeds.cpp).
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.
# The lifted planner (mcjob_f8ed) calls them only when it was lifted with these options of spu_lifter.py:
#   --native-entry "0x1280=mnc_driver_speeds_backward,0x1680=mnc_driver_speeds_forward,0x2BF8-0x31B0=mnc_driver_pass_obstacles,0x3D20=mnc_driver_road_curves,0x46D0=mnc_driver_road_measure"

set(MNC_DRIVER_LINE_SOURCES
	"${CMAKE_CURRENT_LIST_DIR}/mnc_driver_obstacles.cpp"
	"${CMAKE_CURRENT_LIST_DIR}/mnc_driver_road.cpp"
	"${CMAKE_CURRENT_LIST_DIR}/mnc_driver_speeds.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_DRIVER_LINE_SOURCES})

# The SPU runtime's headers are written as C. They are taken as system headers, so that our own
# warnings stay on for our code only. The code needs AVX2 and FMA3 (Haswell, Zen and later).
set_source_files_properties(${MNC_DRIVER_LINE_SOURCES} PROPERTIES
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/runtime/spu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-mavx2;-mfma;-ffp-contract=off;-Wall;-Wextra")
