# mnc: adds the native loops of the game's sound effects (mnc_sound_effects.cpp) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.
# The lifted effects (msdsp_*) call them only when they were lifted with these options of spu_lifter.py:
#   42fc7c02:  --native-loop "0x372B8-0x370E0=mnc_sound_filter_ramp:3+4+81+82+83+84,
#                             0x37628-0x370E0=mnc_sound_volume:6+81+82+83+84,
#                             0x37698-0x370E0=mnc_sound_volume:6+81+82+83+84"
#   4298f802:  --native-loop "0x37870-0x378E0=mnc_sound_filter_steep:11+13+14+15+16+17+18+19+20+21+80+81+82>14+15+18+21,
#                             0x37980-0x378E0=mnc_sound_filter_soft:9+13+14+15+16+17+19+20+80+81+82>14+15,
#                             0x37768-0x375E8=mnc_sound_copy:6+80+81"
#   42c61c02:  --native-loop "0x38308-0x382C8=mnc_sound_shaper:12+13+14+15+29+83+84+85+86+87+89"
#   43a8fe02:  --native-loop "0x365B8=mnc_sound_reverb_combs:1+30+32+38+80+81+85+86+87+88+89>30,
#                             0x368D0=mnc_sound_reverb_spread:15+16+20+80+81+88+91+92>15"

set(MNC_SOUND_EFFECTS_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_sound_effects.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_SOUND_EFFECTS_SOURCE})

# The SPU runtime's headers are written as C. They are taken as system headers, so that our own
# warnings stay on for our code only. The code needs AVX2 and FMA3 (Haswell, Zen and later).
set_source_files_properties(${MNC_SOUND_EFFECTS_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/runtime/spu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-mavx2;-mfma;-ffp-contract=off;-Wall;-Wextra")
