# mnc: the render job sleeps while a ring is full (mnc_ring_wait.cpp).
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.
# The lifted job calls the hook only when it was lifted with
#   spu_lifter.py ... --native-loop "0x7C78=mnc_ring_wait:3+4>3,0x6C28=mnc_ring_wait:3+4>3"

set(MNC_RING_WAIT_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_ring_wait.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_RING_WAIT_SOURCE})

# The SPU runtime's headers are written as C. They are taken as system headers, so that our own
# warnings stay on for our code only.
set_source_files_properties(${MNC_RING_WAIT_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/runtime/spu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-Wall;-Wextra")
