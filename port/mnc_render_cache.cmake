# mnc: render-cache sizes for Midnight Club LA, set on the ps3recomp runtime library.
# Loaded through the template's PORT_EXTENSIONS hook.
#
# RSX_DRAW_ENGINE_TEXTURE_CACHE is how many distinct guest textures the RSX draw
# engine keeps before it evicts the least recently used one (default 1024).
# MCLA's streets bind about that many textures a frame. When a frame's set went
# just past the cap, LRU missed on almost every bind, and each miss re-decoded
# the texture and waited on the GPU twice (create and destroy): the game sat at
# 1-2 fps until the scene changed. 4096 leaves room for the whole city set.
if(TARGET ps3recomp_runtime)
	target_compile_definitions(ps3recomp_runtime PRIVATE RSX_DRAW_ENGINE_TEXTURE_CACHE=4096)
endif()
