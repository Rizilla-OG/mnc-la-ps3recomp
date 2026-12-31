/*
 * ps3recomp - voice chat: the microphone, the voice codec and what is heard of the others
 *
 * mnc: new, see voice_engine.h.
 *
 * The frame. 51 bytes: one of ours and 50 of Opus, always as many (constant bit rate), since a title reckons with one
 * size. Ours: bits 0 to 6 count the frames, so that the receiver sees when some are missing; bit 7 says that the player
 * has just begun to speak.
 *
 * Out: a thread reads the microphone, 20 ms at a time. It leaves out what is not to be heard (no button held, or nobody
 * speaking), packs the rest and puts it into a short queue, which the title empties. The last 160 ms of what it left out
 * stay in memory until then, so that the first word is whole when it turns out that the player is to be heard.
 *
 * How loud: microphones differ a lot, and a quiet one is lost under the sound of a game. So what goes out is brought to
 * one loudness. How loud the player speaks is learned from the frames that go out and have a voice in them, and stays
 * known until the program ends. The noise of the room between the words does not count, or it would be turned up.
 *
 * In: a title collects frames for a while (Midnight Club: Los Angeles 100 ms) before it sends them, so they come in
 * bunches, and the network makes some of those late. Each talker has a queue. The first bunch of a sentence may hold one
 * frame or five, so playing starts when the time since it came and the time that it lasts make up the margin together.
 * The margin grows when a queue ran dry in the middle of a sentence and shrinks slowly when all is well. If more waits in
 * the queue than the margin needs, a frame is left out now and then, or a talker would be heard later and later.
 *
 * Variables:
 *   PS3_VOICE_MIC_FILE=<file>  that instead of a microphone, for tests: 16 bit, mono, 48 kHz, no header, over and over.
 *   PS3_MUTE                   no microphone is opened, only such a file.
 */
#include "voice_engine.h"

#if defined(PS3RECOMP_VOICE)

#include <SDL2/SDL.h>
#include <math.h>
#include <opus.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "ps3emu/thread_name.h"

#define RATE          48000
#define FRAME_SAMPLES (RATE / 1000 * VOICE_FRAME_MS)
#define OPUS_BYTES    (VOICE_FRAME_BYTES - 1)

#define FLAG_BEGINS   0x80u   /* our byte: the first frame of a sentence */
#define COUNT_MASK    0x7Fu   /* ... and the number of the frame */

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;   /* the queue out and the talkers */

/* ---------------------------------------------------------------------------
 * What the player says
 * -----------------------------------------------------------------------*/

#define OUT_FRAMES_MAX  15    /* 300 ms. A title that does not read for longer gets the newest. */
#define BUTTON_TAIL     10    /* frames that still go out after the button, or the last word would be cut off */
#define VOICE_TAIL      20    /* the same with an open microphone: a pause between two words may last that long */
#define BEFORE_FRAMES   8     /* frames kept in memory from before it was clear that the player is to be heard */
#define VOICE_BEFORE    3     /* ... of them with an open microphone: the start of the word that was noticed */

static int s_talk_mode = VOICE_TALK_BUTTON;
static uint32_t s_button_ms;   /* for how long it has been down, 0 = it is not */
static int s_is_sending;
static int s_mic_wanted;
static int s_mic_open;

static uint8_t  s_out[OUT_FRAMES_MAX][VOICE_FRAME_BYTES];
static uint32_t s_out_first, s_out_count;

/* Only the microphone's thread touches this one. */
static struct {
    OpusEncoder* encoder;
    int          talking;
    int          tail;         /* frames that are still to be sent */
    uint8_t      number;       /* of the next frame */
    float        before[BEFORE_FRAMES][FRAME_SAMPLES];
    uint32_t     before_count;
    float        noise;        /* how loud it is when nobody speaks, in dB */
    float        gain;         /* what the last frame that went out was multiplied with */
} s_mic;

#define LOUDNESS       (-23.0f)   /* dB: what a voice is brought to, on average. Its loud parts make it about -20 to the ear */
#define GAIN_LEAST     (-12.0f)
#define GAIN_MOST      20.0f
#define PEAK_MOST      0.7f       /* no sample louder than that because of us. The codec may add a little to it */
#define LEARN          0.05f      /* how much one frame counts: it takes about half a second of speech */
#define CLEAR_VOICE    12.0f      /* dB above the noise of the room. What is less may be a chair or a keyboard */

static float s_voice_level = LOUDNESS - 6.0f;   /* how loud the player speaks, in dB. A guess until they have. */

static void out_push(const uint8_t* frame)
{
    pthread_mutex_lock(&s_lock);
    if (s_out_count == OUT_FRAMES_MAX) {
        s_out_first = (s_out_first + 1) % OUT_FRAMES_MAX;
        s_out_count--;
    }
    memcpy(s_out[(s_out_first + s_out_count) % OUT_FRAMES_MAX], frame, VOICE_FRAME_BYTES);
    s_out_count++;
    pthread_mutex_unlock(&s_lock);
}

int voice_engine_take_frame(uint8_t* frame)
{
    int got = 0;
    pthread_mutex_lock(&s_lock);
    if (s_out_count) {
        memcpy(frame, s_out[s_out_first], VOICE_FRAME_BYTES);
        s_out_first = (s_out_first + 1) % OUT_FRAMES_MAX;
        s_out_count--;
        got = 1;
    }
    pthread_mutex_unlock(&s_lock);
    return got;
}

static int mic_make_encoder(void)
{
    int error = 0;
    if (s_mic.encoder) return 1;
    s_mic.encoder = opus_encoder_create(RATE, 1, OPUS_APPLICATION_VOIP, &error);
    if (!s_mic.encoder) {
        fprintf(stderr, "[voice] no encoder: %s\n", opus_strerror(error));
        return 0;
    }
    opus_encoder_ctl(s_mic.encoder, OPUS_SET_VBR(0));
    opus_encoder_ctl(s_mic.encoder, OPUS_SET_BITRATE(OPUS_BYTES * 8 * 1000 / VOICE_FRAME_MS));
    opus_encoder_ctl(s_mic.encoder, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    opus_encoder_ctl(s_mic.encoder, OPUS_SET_COMPLEXITY(6));
    return 1;
}

static float level_of(const float* samples)   /* in dB, 0 = as loud as it gets */
{
    float sum = 0.0f;
    for (int i = 0; i < FRAME_SAMPLES; i++) sum += samples[i] * samples[i];
    return 10.0f * log10f(sum / FRAME_SAMPLES + 1e-10f);
}

/* Brings a frame to the loudness that all voices have. */
static void mic_even_out(const float* samples, float* out, int begins)
{
    float decibels = LOUDNESS - s_voice_level, peak = 0.0f;
    decibels = decibels < GAIN_LEAST ? GAIN_LEAST : decibels > GAIN_MOST ? GAIN_MOST : decibels;
    float gain = powf(10.0f, decibels / 20.0f);
    for (int i = 0; i < FRAME_SAMPLES; i++) if (fabsf(samples[i]) > peak) peak = fabsf(samples[i]);
    if (peak * gain > PEAK_MOST) gain = PEAK_MOST / peak;
    /* From one frame to the next it changes bit by bit: a step would be heard as a click. */
    const float from = begins ? gain : s_mic.gain;
    for (int i = 0; i < FRAME_SAMPLES; i++) {
        const float sample = samples[i] * (from + (gain - from) * (float)i / FRAME_SAMPLES);
        out[i] = sample > 1.0f ? 1.0f : sample < -1.0f ? -1.0f : sample;
    }
    s_mic.gain = gain;
}

static void mic_send(const float* samples, int begins)
{
    uint8_t frame[VOICE_FRAME_BYTES];
    float   even[FRAME_SAMPLES];
    memset(frame, 0, sizeof frame);
    if (begins) opus_encoder_ctl(s_mic.encoder, OPUS_RESET_STATE);
    mic_even_out(samples, even, begins);
    const opus_int32 size = opus_encode_float(s_mic.encoder, even, FRAME_SAMPLES, frame + 1, OPUS_BYTES);
    if (size < 0) return;
    /* Opus fills all of it at a constant rate. A shorter packet would not be one any more with zeros behind it. */
    if (size < OPUS_BYTES && opus_packet_pad(frame + 1, size, OPUS_BYTES) != OPUS_OK) return;
    frame[0] = (uint8_t)((s_mic.number & COUNT_MASK) | (begins ? FLAG_BEGINS : 0));
    s_mic.number++;
    out_push(frame);
}

/* Whether there is a voice in a frame of that loudness. A voice stands out from the noise of the room, which is followed:
 * at once when it gets quieter, slowly when it gets louder. */
static int mic_hears_voice(float level)
{
    const float quietest = -52.0f, above_noise = 9.0f;
    if (level < s_mic.noise) s_mic.noise = level;
    else s_mic.noise += level - s_mic.noise > above_noise ? 0.02f : 0.2f;
    return level > quietest && level > s_mic.noise + above_noise;
}

/* 20 ms from the microphone. */
static void mic_frame(const float* samples)
{
    const int   mode = __atomic_load_n(&s_talk_mode, __ATOMIC_ACQUIRE);
    const float level = level_of(samples);
    const int   is_voice = mic_hears_voice(level);
    uint32_t before = 0;   /* how many of the frames kept belong to it */
    int talking = 0;
    if (mode == VOICE_TALK_BUTTON) {
        const uint32_t held_ms = __atomic_load_n(&s_button_ms, __ATOMIC_ACQUIRE);
        if (held_ms) s_mic.tail = BUTTON_TAIL;
        else if (s_mic.tail) s_mic.tail--;
        talking = s_mic.tail > 0;
        before = held_ms / VOICE_FRAME_MS;
    } else if (mode == VOICE_TALK_OPEN_MIC) {
        if (is_voice) s_mic.tail = VOICE_TAIL;
        else if (s_mic.tail) s_mic.tail--;
        talking = s_mic.tail > 0;
        before = VOICE_BEFORE;
    }
    if (talking && level > s_mic.noise + CLEAR_VOICE) s_voice_level += (level - s_voice_level) * LEARN;
    if (talking) {
        int begins = !s_mic.talking;
        if (begins) {
            if (before > s_mic.before_count) before = s_mic.before_count;
            for (uint32_t i = s_mic.before_count - before; i < s_mic.before_count; i++, begins = 0) mic_send(s_mic.before[i], begins);
        }
        mic_send(samples, begins);
        s_mic.before_count = 0;
    } else {
        if (s_mic.before_count == BEFORE_FRAMES) {
            memmove(s_mic.before[0], s_mic.before[1], sizeof s_mic.before - sizeof s_mic.before[0]);
            s_mic.before_count--;
        }
        memcpy(s_mic.before[s_mic.before_count++], samples, sizeof s_mic.before[0]);
    }
    s_mic.talking = talking;
    __atomic_store_n(&s_is_sending, talking, __ATOMIC_RELEASE);
}

/* ---- where the sound comes from: a microphone, or a file ---- */

static SDL_AudioDeviceID s_mic_device;
static FILE*             s_mic_file;
static uint64_t          s_mic_file_next;   /* when its next frame is due, in ns */

static uint64_t now_ns(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
}

static void sleep_ms(long ms)
{
    const struct timespec moment = { ms / 1000, ms % 1000 * 1000000 };
    nanosleep(&moment, NULL);
}

static int source_open(void)
{
    static int told;
    const char* path = getenv("PS3_VOICE_MIC_FILE");
    if (path && *path) {
        s_mic_file = fopen(path, "rb");
        s_mic_file_next = now_ns();
        if (!told) fprintf(stderr, "[voice] microphone: %s %s\n", s_mic_file ? "the file" : "cannot open", path);
        told = 1;
        return s_mic_file != NULL;
    }
    if (getenv("PS3_MUTE")) {
        if (!told) fprintf(stderr, "[voice] microphone: none, PS3_MUTE is set\n");
        told = 1;
        return 0;
    }
    if (!SDL_WasInit(SDL_INIT_AUDIO) && SDL_InitSubSystem(SDL_INIT_AUDIO) < 0) return 0;
    SDL_AudioSpec want, have;
    memset(&want, 0, sizeof want);
    want.freq     = RATE;
    want.format   = AUDIO_F32SYS;
    want.channels = 1;
    want.samples  = 512;
    s_mic_device = SDL_OpenAudioDevice(NULL, 1, &want, &have, 0);
    if (!s_mic_device) {
        if (!told) fprintf(stderr, "[voice] microphone: none (%s)\n", SDL_GetError());
        told = 1;
        return 0;
    }
    fprintf(stderr, "[voice] microphone: open\n");
    told = 0;
    SDL_PauseAudioDevice(s_mic_device, 0);
    return 1;
}

static void source_close(void)
{
    if (s_mic_file) { fclose(s_mic_file); s_mic_file = NULL; }
    if (s_mic_device) {
        SDL_CloseAudioDevice(s_mic_device);
        s_mic_device = 0;
        fprintf(stderr, "[voice] microphone: closed\n");
    }
}

/* Fills in up to count samples and says how many. -1 = the source is gone. */
static int source_read(float* samples, int count)
{
    if (s_mic_file) {
        const uint64_t now = now_ns();
        if (now < s_mic_file_next) return 0;
        s_mic_file_next = now - s_mic_file_next > 200000000ull ? now : s_mic_file_next;
        int16_t raw[FRAME_SAMPLES];
        size_t got = fread(raw, sizeof raw[0], (size_t)count, s_mic_file);
        if (!got) {
            rewind(s_mic_file);
            got = fread(raw, sizeof raw[0], (size_t)count, s_mic_file);
            if (!got) return -1;
        }
        for (size_t i = 0; i < got; i++) samples[i] = (float)raw[i] / 32768.0f;
        s_mic_file_next += (uint64_t)got * 1000000000ull / RATE;
        return (int)got;
    }
    const Uint32 got = SDL_DequeueAudio(s_mic_device, samples, (Uint32)count * (Uint32)sizeof(float));
    if (!got && SDL_GetAudioDeviceStatus(s_mic_device) == SDL_AUDIO_STOPPED) return -1;
    return (int)(got / sizeof(float));
}

static void* mic_thread(void* unused)
{
    (void)unused;
    ps3_thread_name("voice mic");
    static float samples[FRAME_SAMPLES];
    int count = 0;
    for (;;) {
        const int wanted = __atomic_load_n(&s_mic_wanted, __ATOMIC_ACQUIRE) &&
                           __atomic_load_n(&s_talk_mode, __ATOMIC_ACQUIRE) != VOICE_TALK_OFF;
        const int open = __atomic_load_n(&s_mic_open, __ATOMIC_RELAXED);
        if (wanted && !open) {
            if (!mic_make_encoder() || !source_open()) {
                source_close();
                sleep_ms(2000);   /* one may be plugged in later */
                continue;
            }
            count = 0;
            s_mic.talking = s_mic.tail = 0;
            s_mic.before_count = 0;
            s_mic.noise = -60.0f;
            pthread_mutex_lock(&s_lock);
            s_out_count = 0;   /* nothing from before */
            pthread_mutex_unlock(&s_lock);
            __atomic_store_n(&s_mic_open, 1, __ATOMIC_RELEASE);
        } else if (!wanted && open) {
            source_close();
            __atomic_store_n(&s_mic_open, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_is_sending, 0, __ATOMIC_RELEASE);
        } else if (!wanted) {
            sleep_ms(50);
            continue;
        }
        if (!wanted) continue;
        const int got = source_read(samples + count, FRAME_SAMPLES - count);
        if (got < 0) {   /* pulled out: look for another one */
            source_close();
            __atomic_store_n(&s_mic_open, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&s_is_sending, 0, __ATOMIC_RELEASE);
            sleep_ms(500);
            continue;
        }
        if (!got) { sleep_ms(4); continue; }
        count += got;
        if (count == FRAME_SAMPLES) {
            mic_frame(samples);
            count = 0;
        }
    }
    return NULL;
}

/* The thread lives as long as the program: it sleeps while no microphone is wanted. */
static void mic_start_thread(void)
{
    pthread_t thread;
    if (pthread_create(&thread, NULL, mic_thread, NULL) == 0) pthread_detach(thread);
    else fprintf(stderr, "[voice] no thread for the microphone\n");
}

void voice_engine_want_mic(int on)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    if (on) pthread_once(&once, mic_start_thread);
    __atomic_store_n(&s_mic_wanted, on != 0, __ATOMIC_RELEASE);
}

int voice_engine_mic_is_ready(void)
{
    return __atomic_load_n(&s_mic_open, __ATOMIC_ACQUIRE) && __atomic_load_n(&s_talk_mode, __ATOMIC_ACQUIRE) != VOICE_TALK_OFF;
}

/* ---------------------------------------------------------------------------
 * What the others say
 * -----------------------------------------------------------------------*/

#define MS(ms)          ((uint32_t)(ms) * (RATE / 1000))   /* samples */
#define QUEUE_MAX       32       /* frames, 640 ms */
#define BUNCH           MS(100)  /* how long a title collects frames */
#define MARGIN_FIRST    (BUNCH + MS(40))
#define MARGIN_LEAST    (BUNCH + MS(20))
#define MARGIN_MOST     (BUNCH + MS(200))
#define MARGIN_STEP     MS(20)
#define DRY_FRAMES      2        /* frames made up by the decoder before a talker with an empty queue falls silent */
#define LATE_FOR        MS(500)  /* so long after that, a frame counts as late and not as a new sentence */
#define MISSING_MAX     10       /* more missing frames than that are not made up for */
#define WATCH_FRAMES    100      /* how long the queue is watched for more than the margin needs */

typedef struct {
    OpusDecoder* decoder;               /* NULL = nobody */
    uint8_t      queue[QUEUE_MAX][VOICE_FRAME_BYTES];
    uint8_t      is_missing[QUEUE_MAX]; /* that place is one of a frame that never came */
    uint32_t     first, count;
    int          has_number;
    uint8_t      next_number;           /* the frame that should come next */
    int          is_playing;
    uint32_t     margin;
    uint32_t     waited;                /* since the first frame came, while not playing */
    uint32_t     silent_for;            /* since the queue ran dry */
    int          ran_dry;
    uint32_t     made_up;               /* frames made up in a row at the end of the queue */
    uint32_t     played, fewest;        /* the watch: frames played, and the fewest left in the queue meanwhile */
    float        sound[FRAME_SAMPLES];  /* the frame being played */
    uint32_t     sound_at;              /* its samples played so far */
} voice_talker;

static voice_talker s_talkers[VOICE_TALKERS_MAX];
static int          s_talker_count;
static uint32_t     s_volume = 100;

int voice_engine_add_talker(void)
{
    int talker = -1, error = 0;
    pthread_mutex_lock(&s_lock);
    for (int i = 0; i < VOICE_TALKERS_MAX && talker < 0; i++)
        if (!s_talkers[i].decoder) talker = i;
    if (talker >= 0) {
        voice_talker* t = &s_talkers[talker];
        memset(t, 0, sizeof *t);
        t->margin = MARGIN_FIRST;
        t->sound_at = FRAME_SAMPLES;
        t->decoder = opus_decoder_create(RATE, 1, &error);
        if (t->decoder) __atomic_fetch_add(&s_talker_count, 1, __ATOMIC_RELEASE);
        else talker = -1;
    }
    pthread_mutex_unlock(&s_lock);
    return talker;
}

static int talker_is_there(int talker)   /* the lock is held */
{
    return talker >= 0 && talker < VOICE_TALKERS_MAX && s_talkers[talker].decoder;
}

void voice_engine_remove_talker(int talker)
{
    pthread_mutex_lock(&s_lock);
    if (talker_is_there(talker)) {
        opus_decoder_destroy(s_talkers[talker].decoder);
        s_talkers[talker].decoder = NULL;
        __atomic_fetch_sub(&s_talker_count, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&s_lock);
}

static void talker_drop_first(voice_talker* t)
{
    t->first = (t->first + 1) % QUEUE_MAX;
    t->count--;
}

/* frame NULL = one that is missing. */
static void talker_push(voice_talker* t, const uint8_t* frame)
{
    if (t->count == QUEUE_MAX) talker_drop_first(t);
    const uint32_t place = (t->first + t->count) % QUEUE_MAX;
    t->is_missing[place] = frame == NULL;
    if (frame) memcpy(t->queue[place], frame, VOICE_FRAME_BYTES);
    t->count++;
}

static void talker_take(voice_talker* t, const uint8_t* frame)
{
    const uint8_t number = frame[0] & COUNT_MASK;
    const int     begins = (frame[0] & FLAG_BEGINS) != 0;
    if (t->has_number) {
        const uint8_t ahead = (uint8_t)(number - t->next_number) & COUNT_MASK;
        /* It has been here, or comes too late. After a silence it is a new sentence, whatever its number. */
        if (ahead > COUNT_MASK / 2 && (t->is_playing || t->count || t->silent_for < LATE_FOR)) return;
        if (!begins && ahead <= MISSING_MAX && t->is_playing)
            for (uint8_t i = 0; i < ahead; i++) talker_push(t, NULL);
    }
    t->has_number = 1;
    t->next_number = (uint8_t)(number + 1) & COUNT_MASK;
    if (!t->is_playing && !t->count) {
        t->waited = 0;
        if (t->ran_dry && !begins && t->silent_for < LATE_FOR)
            t->margin = t->margin + MARGIN_STEP < MARGIN_MOST ? t->margin + MARGIN_STEP : MARGIN_MOST;
        else if (t->margin > MARGIN_LEAST)
            t->margin -= MS(2);
        t->ran_dry = 0;
    }
    talker_push(t, frame);
}

void voice_engine_give_frames(int talker, const uint8_t* frames, uint32_t bytes)
{
    pthread_mutex_lock(&s_lock);
    if (talker_is_there(talker))
        for (; bytes >= VOICE_FRAME_BYTES; frames += VOICE_FRAME_BYTES, bytes -= VOICE_FRAME_BYTES)
            talker_take(&s_talkers[talker], frames);
    pthread_mutex_unlock(&s_lock);
}

/* Gets the next 20 ms of a talker ready. 0 = there is nothing more to hear. */
static int talker_next_sound(voice_talker* t)
{
    int got = -1;
    if (t->count) {
        const uint8_t* frame = t->queue[t->first];
        const int is_missing = t->is_missing[t->first];
        if (!is_missing && (frame[0] & FLAG_BEGINS)) opus_decoder_ctl(t->decoder, OPUS_RESET_STATE);
        if (!is_missing) got = opus_decode_float(t->decoder, frame + 1, OPUS_BYTES, t->sound, FRAME_SAMPLES, 0);
        talker_drop_first(t);
        t->made_up = 0;
        if (t->count < t->fewest) t->fewest = t->count;
        if (++t->played == WATCH_FRAMES) {
            /* What is left just before the next bunch comes. A few frames too many go one by one, a lot of them at once. */
            const uint32_t needed = (t->margin - BUNCH) / FRAME_SAMPLES + 1;
            uint32_t too_many = t->fewest > needed ? t->fewest - needed : 0;
            if (too_many && too_many < 5) too_many = 1;
            for (; too_many; too_many--) talker_drop_first(t);
            t->played = 0;
            t->fewest = QUEUE_MAX;
        }
    } else if (++t->made_up > DRY_FRAMES) {
        return 0;
    }
    /* Missing, broken, or not here yet: the decoder goes on from what it has heard. */
    if (got != FRAME_SAMPLES) got = opus_decode_float(t->decoder, NULL, 0, t->sound, FRAME_SAMPLES, 0);
    if (got != FRAME_SAMPLES) memset(t->sound, 0, sizeof t->sound);
    if (t->made_up == DRY_FRAMES)   /* perhaps the last one: down to nothing */
        for (int i = 0; i < FRAME_SAMPLES; i++) t->sound[i] *= (float)(FRAME_SAMPLES - i) / FRAME_SAMPLES;
    t->sound_at = 0;
    return 1;
}

static void talker_mix(voice_talker* t, float* stereo, uint32_t samples, float volume)
{
    if (!t->is_playing) {
        if (!t->count) {
            if (t->silent_for < LATE_FOR) t->silent_for += samples;
            return;
        }
        t->waited += samples;
        if (t->waited + t->count * FRAME_SAMPLES < t->margin) return;
        t->is_playing = 1;
        t->made_up = t->played = 0;
        t->fewest = QUEUE_MAX;
        t->sound_at = FRAME_SAMPLES;
    }
    for (uint32_t i = 0; i < samples; i++) {
        if (t->sound_at == FRAME_SAMPLES && !talker_next_sound(t)) {
            t->is_playing = 0;
            t->ran_dry = 1;
            t->silent_for = 0;
            return;
        }
        const float sample = t->sound[t->sound_at++] * volume;
        stereo[i * 2 + 0] += sample;
        stereo[i * 2 + 1] += sample;
    }
}

void voice_engine_mix(float* stereo, uint32_t samples)
{
    if (!__atomic_load_n(&s_talker_count, __ATOMIC_ACQUIRE)) return;
    const float volume = (float)__atomic_load_n(&s_volume, __ATOMIC_RELAXED) / 100.0f;
    pthread_mutex_lock(&s_lock);
    for (int i = 0; i < VOICE_TALKERS_MAX; i++)
        if (s_talkers[i].decoder) talker_mix(&s_talkers[i], stereo, samples, volume);
    pthread_mutex_unlock(&s_lock);
}

/* ---------------------------------------------------------------------------
 * The port's settings
 * -----------------------------------------------------------------------*/

int  voice_engine_is_there(void) { return 1; }
void voice_engine_set_talk_mode(voice_talk_mode mode) { __atomic_store_n(&s_talk_mode, (int)mode, __ATOMIC_RELEASE); }
void voice_engine_hold_button(uint32_t held_ms) { __atomic_store_n(&s_button_ms, held_ms, __ATOMIC_RELEASE); }
void voice_engine_set_volume(uint32_t percent) { __atomic_store_n(&s_volume, percent, __ATOMIC_RELAXED); }
int  voice_engine_is_sending(void) { return __atomic_load_n(&s_is_sending, __ATOMIC_ACQUIRE); }
int  voice_engine_wants_mic(void) { return __atomic_load_n(&s_mic_wanted, __ATOMIC_ACQUIRE); }

int voice_engine_has_mic(void)
{
    const char* path = getenv("PS3_VOICE_MIC_FILE");
    if (path && *path) return 1;
    if (getenv("PS3_MUTE") || !SDL_WasInit(SDL_INIT_AUDIO)) return 0;
    return SDL_GetNumAudioDevices(1) != 0;   /* -1: the system does not tell, so there may be one */
}

#else /* no Opus, or not on this system */

int  voice_engine_is_there(void) { return 0; }
void voice_engine_want_mic(int on) { (void)on; }
int  voice_engine_mic_is_ready(void) { return 0; }
int  voice_engine_take_frame(uint8_t* frame) { (void)frame; return 0; }
int  voice_engine_add_talker(void) { return -1; }
void voice_engine_remove_talker(int talker) { (void)talker; }
void voice_engine_give_frames(int talker, const uint8_t* frames, uint32_t bytes) { (void)talker; (void)frames; (void)bytes; }
void voice_engine_mix(float* stereo, uint32_t samples) { (void)stereo; (void)samples; }
void voice_engine_set_talk_mode(voice_talk_mode mode) { (void)mode; }
void voice_engine_hold_button(uint32_t held_ms) { (void)held_ms; }
void voice_engine_set_volume(uint32_t percent) { (void)percent; }
int  voice_engine_is_sending(void) { return 0; }
int  voice_engine_wants_mic(void) { return 0; }
int  voice_engine_has_mic(void) { return 0; }

#endif
