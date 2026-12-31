# mnc: adds the native loops of the game's sound mixer (mnc_sound_mixer.cpp) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.
# The mixer is lifted by the template (image spu_0e193327...). It calls these loops only when CMake was given
#   -DPS3RECOMP_SPU_NATIVE_ENTRY=<the image's name>=0xCDCC=mnc_mixer_resample_entry,0xE890=mnc_mixer_add_entry,
#     0xECF8=mnc_mixer_add_entry,0xE4A8=mnc_mixer_fade_entry
# (in one line without spaces; the name is that of its folder in generated_spu, 64 digits long)

set(MNC_SOUND_MIXER_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_sound_mixer.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_SOUND_MIXER_SOURCE})

# The SPU runtime's headers are written as C. They are taken as system headers, so that our own
# warnings stay on for our code only. The code needs AVX2 and FMA3 (Haswell, Zen and later).
set_source_files_properties(${MNC_SOUND_MIXER_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/runtime/spu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-mavx2;-mfma;-ffp-contract=off;-Wall;-Wextra")
