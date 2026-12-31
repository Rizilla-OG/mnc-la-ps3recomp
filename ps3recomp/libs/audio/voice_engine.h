/*
 * ps3recomp - voice chat: the microphone, the voice codec and what is heard of the others
 *
 * mnc: new. The host side of cellVoice (cellVoice.c), which passes the title's calls on. A title gets voice as small
 * frames of a fixed size, sends them to the other consoles by itself, and gives back the frames that come from there.
 *
 * The frames are not the console's: that codec is not public. Ours hold Opus, 20 ms each. So a port can talk to other
 * ports, and not to a console.
 *
 * Needs Opus and SDL2 (PS3RECOMP_VOICE, set by CMake when both are there). Without them voice_engine_is_there() says 0,
 * and nothing else here does anything. All functions can be called from any thread.
 */
#ifndef PS3RECOMP_VOICE_ENGINE_H
#define PS3RECOMP_VOICE_ENGINE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One frame: a byte of ours (voice_engine.c, "The frame") and 50 bytes of Opus. The bit rate is what a title works out
 * the length of a frame from, so it counts our byte too. */
#define VOICE_FRAME_MS    20
#define VOICE_FRAME_BYTES 51
#define VOICE_BIT_RATE    (VOICE_FRAME_BYTES * 8 * 1000 / VOICE_FRAME_MS)

/* The most others that can be heard at the same time. */
#define VOICE_TALKERS_MAX 32

int voice_engine_is_there(void);

/* ---- for the title, through cellVoice ---- */

/* Whether the title wants a microphone. It is opened and closed on a thread of its own, which takes a moment. */
void voice_engine_want_mic(int on);

/* 1 while the microphone is open and the player has not switched voice off. */
int voice_engine_mic_is_ready(void);

/* Takes the oldest frame of what the player said, VOICE_FRAME_BYTES. 0 = there is none. */
int voice_engine_take_frame(uint8_t* frame);

/* Someone else who can be heard. The result is a number for them, -1 = no room. */
int  voice_engine_add_talker(void);
void voice_engine_remove_talker(int talker);

/* Frames from that one, as they came over the network. What is no whole frame at the end is left out. */
void voice_engine_give_frames(int talker, const uint8_t* frames, uint32_t bytes);

/* ---- for the sound output (cellAudio.c) ---- */

/* Adds everybody's voice to a block of sound: float, stereo, 48 kHz. */
void voice_engine_mix(float* stereo, uint32_t samples);

/* ---- for the port ---- */

typedef enum {
    VOICE_TALK_OFF = 0,          /* the microphone stays closed. The others can be heard. */
    VOICE_TALK_BUTTON = 1,       /* the player is heard while a button is held */
    VOICE_TALK_OPEN_MIC = 2      /* the player is heard when they speak */
} voice_talk_mode;

void voice_engine_set_talk_mode(voice_talk_mode mode);   /* VOICE_TALK_BUTTON at first */

/* The talk button: for how long it has been down, 0 = it is not. A port that waits a moment to see whether the button is
 * held or only tapped says how long it has waited, and nothing said since the button went down is lost (160 ms at most). */
void voice_engine_hold_button(uint32_t held_ms);

void voice_engine_set_volume(uint32_t percent);          /* of the others; 100 at first, 0 = nobody is heard */

/* 1 while what the player says goes out. */
int voice_engine_is_sending(void);

/* 1 while the title wants a microphone: somebody is there who could hear the player. */
int voice_engine_wants_mic(void);

/* Whether the system has a microphone at all. */
int voice_engine_has_mic(void);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_VOICE_ENGINE_H */
