// mnc: the switch that the native parts of the game's sound mixer share (mnc_sound_mixer.cpp, mnc_sound_effects.cpp,
// mnc_mp3_decoder.cpp, mnc_mp3_huffman.cpp).

#ifndef MNC_SOUND_NATIVE_H
#define MNC_SOUND_NATIVE_H

#include <cstdlib>

// ps3recomp's in-run comparison (libs/spurs/cellSpurs.c, SPURS_AB=sound) flips this while a run is measured: nonzero =
// the translated code.
extern "C" volatile int g_spu_sound_native_off;

namespace SoundNative
{

// Reads one of the settings MNC_SOUND_MIXER, MNC_SOUND_EFFECTS and MNC_MP3_DECODER: on unless set to 0.
inline bool
ReadSetting(const char *name)
{
	const char *const setting = getenv(name);
	return setting == nullptr || atoi(setting) != 0;
}

// Whether to do the work natively now. setting: what ReadSetting said.
inline bool
IsOn(const bool setting)
{
	return setting && g_spu_sound_native_off == 0;
}

} // namespace SoundNative

#endif
