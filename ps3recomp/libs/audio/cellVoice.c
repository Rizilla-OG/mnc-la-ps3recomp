/*
 * ps3recomp - cellVoice HLE implementation
 *
 * mnc: a microphone port, voice ports and a headset port work when the
 * voice engine is there (voice_engine.h). A title connects the microphone to
 * an OUT_VOICE port and reads voice frames there; it writes the frames of
 * another player to an IN_VOICE port, which it connects to the headset, and
 * that player is heard. The frames are the engine's own, not the console's.
 * PCM ports take no part in it. Without the engine no voice is captured or
 * played, as before, and titles handle that gracefully.
 */

#include "cellVoice.h"
#include "voice_engine.h"
#include <stdio.h>
#include <string.h>
#include "../../runtime/ppu/ppu_memory.h"   /* GUEST_PTR, vm_write*: guest EA -> host */

/* Internal state */

static int s_initialized = 0;
static int s_started = 0;

typedef struct {
    int in_use;
    CellVoicePortParam param;
    int talker;       /* mnc: an IN_VOICE port's number in the voice engine, -1 = none */
    int to_headset;   /* mnc: that port is connected to an OUT_SECONDARY port */
} VoicePort;

static VoicePort s_ports[CELL_VOICE_PORT_MAX];

/* mnc: big-endian fields of the port settings, which are kept as the title sent them. */
static u32 port_param_u32(CellVoicePortId portId, u32 offset)
{
    const uint8_t* field = (const uint8_t*)&s_ports[portId].param + offset;
    return ((u32)field[0] << 24) | ((u32)field[1] << 16) | ((u32)field[2] << 8) | field[3];
}

static int port_is_muted(CellVoicePortId portId)
{
    const uint8_t* mute = (const uint8_t*)&s_ports[portId].param + 6;
    return mute[0] != 0 || mute[1] != 0;
}

/* mnc: the microphone is open only while the title has a microphone port and somebody else is there to hear it. */
static void update_mic(void)
{
    int has_mic_port = 0, has_others = 0;
    for (u32 i = 0; i < CELL_VOICE_PORT_MAX; i++) {
        if (!s_ports[i].in_use) continue;
        if (port_param_u32(i, 0) == CELL_VOICE_PORT_IN_MIC) has_mic_port = 1;
        if (s_ports[i].talker >= 0) has_others = 1;
    }
    voice_engine_want_mic(s_initialized && s_started && has_mic_port && has_others);
}

static void release_talker(CellVoicePortId portId)
{
    if (s_ports[portId].in_use && s_ports[portId].talker >= 0) voice_engine_remove_talker(s_ports[portId].talker);
    s_ports[portId].talker = -1;
}

/* API */

s32 cellVoiceInit(const CellVoiceInitParam* param)
{
    (void)param;
    printf("[cellVoice] Init()\n");
    if (s_initialized)
        return (s32)CELL_VOICE_ERROR_ALREADY_INITIALIZED;
    memset(s_ports, 0, sizeof(s_ports));
    s_initialized = 1;
    s_started = 0;
    return CELL_OK;
}

s32 cellVoiceEnd(void)
{
    printf("[cellVoice] End()\n");
    for (u32 i = 0; i < CELL_VOICE_PORT_MAX; i++) {   /* mnc */
        release_talker(i);
        s_ports[i].in_use = 0;
    }
    s_initialized = 0;
    s_started = 0;
    update_mic();
    return CELL_OK;
}

/* mnc: the port id comes first. Midnight Club: Los Angeles calls it that way (EBOOT 0x0092B080). With the two swapped
 * its port ids stayed -1, and it then waited forever for a frame size when a match started. */
s32 cellVoiceCreatePort(CellVoicePortId* portId, const CellVoicePortParam* param)
{
    if (!s_initialized) return (s32)CELL_VOICE_ERROR_NOT_INITIALIZED;
    if (!param || !portId) return (s32)CELL_VOICE_ERROR_INVALID_ARGUMENT;

    for (int i = 0; i < CELL_VOICE_PORT_MAX; i++) {
        if (!s_ports[i].in_use) {
            s_ports[i].in_use = 1;
            s_ports[i].param = *GUEST_PTR(param, const CellVoicePortParam*);
            s_ports[i].to_headset = 0;   /* mnc, down to update_mic */
            s_ports[i].talker = port_param_u32((u32)i, 0) == CELL_VOICE_PORT_IN_VOICE ? voice_engine_add_talker() : -1;
            update_mic();
            vm_write32((u32)(uintptr_t)portId, (u32)i);
            return CELL_OK;
        }
    }
    return (s32)CELL_VOICE_ERROR_OUT_OF_MEMORY;
}

s32 cellVoiceDeletePort(CellVoicePortId portId)
{
    if (!s_initialized) return (s32)CELL_VOICE_ERROR_NOT_INITIALIZED;
    if (portId >= CELL_VOICE_PORT_MAX || !s_ports[portId].in_use)
        return (s32)CELL_VOICE_ERROR_PORT_NOT_FOUND;
    release_talker(portId);   /* mnc */
    s_ports[portId].in_use = 0;
    update_mic();             /* mnc */
    return CELL_OK;
}

/* mnc: of the connections only the one that lets another player be heard matters here: what the microphone feeds, and
 * that it feeds something, is the engine's own business. */
static void connect_ports(CellVoicePortId inPortId, CellVoicePortId outPortId, int on)
{
    if (inPortId >= CELL_VOICE_PORT_MAX || !s_ports[inPortId].in_use) return;
    if (outPortId >= CELL_VOICE_PORT_MAX || !s_ports[outPortId].in_use) return;
    if (port_param_u32(outPortId, 0) == CELL_VOICE_PORT_OUT_SECONDARY) s_ports[inPortId].to_headset = on;
}

s32 cellVoiceConnectIPortToOPort(CellVoicePortId inPortId, CellVoicePortId outPortId)
{
    if (!s_initialized) return (s32)CELL_VOICE_ERROR_NOT_INITIALIZED;
    connect_ports(inPortId, outPortId, 1);   /* mnc */
    return CELL_OK;
}

s32 cellVoiceDisconnectIPortFromOPort(CellVoicePortId inPortId, CellVoicePortId outPortId)
{
    if (!s_initialized) return (s32)CELL_VOICE_ERROR_NOT_INITIALIZED;
    connect_ports(inPortId, outPortId, 0);   /* mnc */
    return CELL_OK;
}

s32 cellVoiceStart(void)
{
    printf("[cellVoice] Start()\n");
    if (!s_initialized) return (s32)CELL_VOICE_ERROR_NOT_INITIALIZED;
    s_started = 1;
    update_mic();   /* mnc */
    return CELL_OK;
}

s32 cellVoiceStop(void)
{
    printf("[cellVoice] Stop()\n");
    if (!s_initialized) return (s32)CELL_VOICE_ERROR_NOT_INITIALIZED;
    s_started = 0;
    update_mic();   /* mnc */
    return CELL_OK;
}

s32 cellVoiceSetNotifyEventType(u32 eventType, u32 enableFlag)
{
    (void)eventType; (void)enableFlag;
    if (!s_initialized) return (s32)CELL_VOICE_ERROR_NOT_INITIALIZED;
    return CELL_OK;
}

s32 cellVoiceSetMuteFlag(CellVoicePortId portId, u32 muteFlag)
{
    if (!s_initialized) return (s32)CELL_VOICE_ERROR_NOT_INITIALIZED;
    if (portId >= CELL_VOICE_PORT_MAX || !s_ports[portId].in_use)
        return (s32)CELL_VOICE_ERROR_PORT_NOT_FOUND;
    uint8_t* mute = (uint8_t*)&s_ports[portId].param + 6;   /* mnc: kept big-endian, as the title sent it */
    mute[0] = 0;
    mute[1] = muteFlag != 0;
    return CELL_OK;
}

s32 cellVoiceSetVolume(CellVoicePortId portId, float volume)
{
    (void)volume;
    if (!s_initialized) return (s32)CELL_VOICE_ERROR_NOT_INITIALIZED;
    if (portId >= CELL_VOICE_PORT_MAX || !s_ports[portId].in_use)
        return (s32)CELL_VOICE_ERROR_PORT_NOT_FOUND;
    return CELL_OK;
}

/* mnc: the bit rate of a voice port; 0 for the other kinds, which have none. The voice engine has one of its own,
 * whatever the title asked for: titles work out the time from it and the frame size, so they get the true one. */
static u32 port_bit_rate(CellVoicePortId portId)
{
    const u32 type = port_param_u32(portId, 0);
    if (type != CELL_VOICE_PORT_IN_VOICE && type != CELL_VOICE_PORT_OUT_VOICE) return 0;
    return voice_engine_is_there() ? VOICE_BIT_RATE : port_param_u32(portId, 12);
}

/* mnc: bytes in one frame of a port: the voice engine's, or without it 20 ms, rounded up to whole bytes (guess: the
 * console's frame length is not known). A PCM frame is 20 ms of 16 bit mono at 16 kHz (guess as well). */
static u32 port_frame_size(CellVoicePortId portId)
{
    const u32 bitRate = port_bit_rate(portId);
    if (bitRate && voice_engine_is_there()) return VOICE_FRAME_BYTES;
    return bitRate ? (u32)(((uint64_t)bitRate * 20 + 7999) / 8000) : 640;
}

s32 cellVoiceGetPortInfo(CellVoicePortId portId, void* info)
{
    if (!s_initialized) return (s32)CELL_VOICE_ERROR_NOT_INITIALIZED;
    if (portId >= CELL_VOICE_PORT_MAX || !s_ports[portId].in_use)
        return (s32)CELL_VOICE_ERROR_PORT_NOT_FOUND;
    if (!info) return (s32)CELL_VOICE_ERROR_INVALID_ARGUMENT;
    /* Without a microphone its port is idle, and titles read no voice from what it feeds. */
    const u32 type = port_param_u32(portId, 0);
    const int runs = s_started && (type != CELL_VOICE_PORT_IN_MIC || voice_engine_mic_is_ready());
    const u32 state = runs ? CELL_VOICE_PORTSTATE_RUNNING : CELL_VOICE_PORTSTATE_IDLE;
    const u32 out = (u32)(uintptr_t)info;
    vm_write32(out + 0, type);
    vm_write32(out + 4, state);
    vm_write32(out + 8, 0);    /* connected ports: not tracked */
    vm_write32(out + 12, 0);
    vm_write32(out + 16, 0);   /* no bytes are ever waiting */
    vm_write32(out + 20, port_frame_size(portId));
    return CELL_OK;
}

/* mnc: voice detection, energy level and the like. Accepted, and nothing behind it: the voice engine decides by itself
 * when the player is heard. */
s32 cellVoiceSetPortAttr(CellVoicePortId portId, u32 attr, const void* attrValue)
{
    static int logged = 0;
    if (!logged) { logged = 1; printf("[cellVoice] SetPortAttr(%u, attr=%u): accepted, no effect\n", portId, attr); }
    if (!s_initialized) return (s32)CELL_VOICE_ERROR_NOT_INITIALIZED;
    if (portId >= CELL_VOICE_PORT_MAX || !s_ports[portId].in_use) return (s32)CELL_VOICE_ERROR_TOPOLOGY;
    if (!attrValue) return (s32)CELL_VOICE_ERROR_ARGUMENT_INVALID;
    return CELL_OK;
}

/* mnc: the bit rate of a voice port, see port_bit_rate. */
s32 cellVoiceGetBitRate(CellVoicePortId portId, u32* bitrate)
{
    if (!s_initialized) return (s32)CELL_VOICE_ERROR_NOT_INITIALIZED;
    if (portId >= CELL_VOICE_PORT_MAX || !s_ports[portId].in_use) return (s32)CELL_VOICE_ERROR_TOPOLOGY;
    if (!bitrate) return (s32)CELL_VOICE_ERROR_ARGUMENT_INVALID;
    const u32 bitRate = port_bit_rate(portId);
    if (!bitRate) return (s32)CELL_VOICE_ERROR_TOPOLOGY;   /* guess: the error for a port that carries no voice */
    vm_write32((u32)(uintptr_t)bitrate, bitRate);
    return CELL_OK;
}

/* mnc: the most that one call takes, 400 ms. The size comes from another player's packet, and titles do not check it. */
#define WRITE_BYTES_MAX (20 * VOICE_FRAME_BYTES)

s32 cellVoiceWriteToIPort(CellVoicePortId portId, const void* data, u32* size)
{
    if (!s_initialized) return (s32)CELL_VOICE_ERROR_NOT_INITIALIZED;
    if (portId >= CELL_VOICE_PORT_MAX || !s_ports[portId].in_use)
        return (s32)CELL_VOICE_ERROR_PORT_NOT_FOUND;
    /* mnc: the size stays as the title gave it, which says that all of it was taken. */
    const VoicePort* port = &s_ports[portId];
    if (data && size && port->talker >= 0 && port->to_headset && !port_is_muted(portId)) {
        const u32 bytes = vm_read32((u32)(uintptr_t)size);
        voice_engine_give_frames(port->talker, GUEST_PTR(data, const uint8_t*), bytes < WRITE_BYTES_MAX ? bytes : WRITE_BYTES_MAX);
    }
    return CELL_OK;
}

s32 cellVoiceReadFromOPort(CellVoicePortId portId, void* data, u32* size)
{
    if (!s_initialized) return (s32)CELL_VOICE_ERROR_NOT_INITIALIZED;
    if (portId >= CELL_VOICE_PORT_MAX || !s_ports[portId].in_use)
        return (s32)CELL_VOICE_ERROR_PORT_NOT_FOUND;
    /* mnc: one frame a call, size 0 = there is none. */
    u32 got = 0;
    if (data && size && port_param_u32(portId, 0) == CELL_VOICE_PORT_OUT_VOICE &&
        voice_engine_take_frame(GUEST_PTR(data, uint8_t*)))
        got = VOICE_FRAME_BYTES;
    if (size) vm_write32((u32)(uintptr_t)size, got);
    return CELL_OK;
}

s32 cellVoiceSetCallback(CellVoiceEventCallback callback, void* arg)
{
    (void)callback; (void)arg;
    if (!s_initialized) return (s32)CELL_VOICE_ERROR_NOT_INITIALIZED;
    return CELL_OK;
}

/* Port control: Sony PS3 SDK libvoice Reference 4.0.0, pp. 33, 41, 53.
 *
 * These stubs report TOPOLOGY for an unknown port; the older calls above
 * retain PORT_NOT_FOUND. The voice engine empties its queues by itself, so
 * there is nothing to flush on reset, and it tells no signal level. Each call
 * logs once so the missing part stays visible. */

static int voice_port_valid(CellVoicePortId portId)
{
    return portId < CELL_VOICE_PORT_MAX && s_ports[portId].in_use;
}

s32 cellVoiceResetPort(CellVoicePortId portId)
{
    static int logged = 0;
    if (!logged) { logged = 1; printf("[cellVoice] ResetPort(%u): no voice buffers to flush (stub)\n", portId); }
    if (!s_initialized) return (s32)CELL_VOICE_ERROR_NOT_INITIALIZED;
    if (!voice_port_valid(portId)) return (s32)CELL_VOICE_ERROR_TOPOLOGY;
    return CELL_OK;
}

s32 cellVoiceUpdatePort(CellVoicePortId portId, const CellVoicePortParam* param)
{
    static int logged = 0;
    if (!logged) { logged = 1; printf("[cellVoice] UpdatePort(%u): parameters stored, no voice processing\n", portId); }
    if (!s_initialized) return (s32)CELL_VOICE_ERROR_NOT_INITIALIZED;
    if (!param) return (s32)CELL_VOICE_ERROR_ARGUMENT_INVALID;
    if (!voice_port_valid(portId)) return (s32)CELL_VOICE_ERROR_TOPOLOGY;
    /* s_ports[].param holds the guest's bytes as CreatePort copied them.
     * SDK libvoice Reference pp. 8 and 53: update threshold, bMute and
     * volume (bytes 4..11) and, for voice ports (IN_VOICE 2 / OUT_VOICE 4),
     * bitrate (bytes 12..15). Preserve portType, device and PCM fields. */
    uint8_t* dst = (uint8_t*)&s_ports[portId].param;
    const uint8_t* src = GUEST_PTR(param, const uint8_t*);
    u32 type = ((u32)dst[0] << 24) | ((u32)dst[1] << 16) | ((u32)dst[2] << 8) | dst[3];
    memcpy(dst + 4, src + 4, 8);
    if (type == 2 || type == 4)
        memcpy(dst + 12, src + 12, 4);
    return CELL_OK;
}

s32 cellVoiceGetSignalState(CellVoicePortId portId, u32 attr, void* attrValue)
{
    static int logged = 0;
    if (!logged) { logged = 1; printf("[cellVoice] GetSignalState(%u, attr=%u): no microphone -> DEVICE_NOT_PRESENT\n", portId, attr); }
    (void)attrValue;
    if (!s_initialized) return (s32)CELL_VOICE_ERROR_NOT_INITIALIZED;
    if (!voice_port_valid(portId)) return (s32)CELL_VOICE_ERROR_TOPOLOGY;
    /* SDK libvoice Reference p. 33 defines the missing-microphone error.
     * This stub leaves attrValue untouched because no sample is available. */
    return (s32)CELL_VOICE_ERROR_DEVICE_NOT_PRESENT;
}
