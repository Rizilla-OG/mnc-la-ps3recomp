# mnc: adds the native steps of the game's MP3 decoder (mnc_mp3_decoder.cpp) to the game target.
# Loaded through the template's PORT_EXTENSIONS hook; PORT_TARGET names the game target.
# The lifted decoder (the mixer's code body, mscode_43831202) calls them only when it was lifted with
#   spu_lifter.py ... --native-entry 0x221A0=mnc_mp3_transform,0x21C00=mnc_mp3_dct,0x1C140=mnc_mp3_window,0x1AE30=mnc_mp3_smooth
#                     --native-loop "0x1BF50-0x1BFD0=mnc_mp3_empty_bands:9+80+81+82,
#   0x20D14-0x20D28=mnc_mp3_clear_work:3+4+5+85,0x1D0BC-0x1D0D8=mnc_mp3_clear_lines:4+15+17,
#   0x1D2B8=mnc_mp3_pairs:15+19+20+22+23+24+25+26+27+32+33+34+36+62+63+66+68+71+72+77>15+20+22+23+24+25+26+27+32+33+36+62+63,
#   0x1C9F0=mnc_mp3_long_pairs:16+19+20+21+23+24+25+26+27+32+33+34+36+55+62+63+66+68+70+73+75>16+20+21+23+24+25+26+27+32+33+36+62+63"
# (in one line without spaces)

set(MNC_MP3_DECODER_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_mp3_decoder.cpp")
set(MNC_MP3_HUFFMAN_SOURCE "${CMAKE_CURRENT_LIST_DIR}/mnc_mp3_huffman.cpp")
target_sources(${PORT_TARGET} PRIVATE ${MNC_MP3_DECODER_SOURCE} ${MNC_MP3_HUFFMAN_SOURCE})

# The SPU runtime's headers are written as C. They are taken as system headers, so that our own
# warnings stay on for our code only. The code needs AVX2 and FMA3 (Haswell, Zen and later).
set_source_files_properties(${MNC_MP3_DECODER_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/runtime/spu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-mavx2;-mfma;-Wall;-Wextra")

# This one gives the SPU's results to the last bit, so its sums must not be drawn together with its products.
set_source_files_properties(${MNC_MP3_HUFFMAN_SOURCE} PROPERTIES
	COMPILE_OPTIONS "-isystem${PS3RECOMP_DIR}/runtime/spu;-isystem${PS3RECOMP_DIR}/runtime;-isystem${PS3RECOMP_DIR}/include;-ffp-contract=off;-Wall;-Wextra")
