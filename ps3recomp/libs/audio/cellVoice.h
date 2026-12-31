/*
 * ps3recomp - cellVoice HLE
 *
 * Voice chat system: voice capture, encoding, and playback.
 * mnc: with voice_engine.c behind it, see cellVoice.c.
 */

#ifndef PS3RECOMP_CELL_VOICE_H
#define PS3RECOMP_CELL_VOICE_H

#include "ps3emu/ps3types.h"
#include "ps3emu/error_codes.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Error codes */
#define CELL_VOICE_ERROR_NOT_INITIALIZED     0x80310801
#define CELL_VOICE_ERROR_ALREADY_INITIALIZED 0x80310802
#define CELL_VOICE_ERROR_INVALID_ARGUMENT    0x80310803
#define CELL_VOICE_ERROR_PORT_NOT_FOUND      0x80310804
#define CELL_VOICE_ERROR_OUT_OF_MEMORY       0x80310805
#define CELL_VOICE_ERROR_SERVICE_DETACHED    0x80310806
/* Sony PS3 SDK 4.00: cell/voiceTypes.h; libvoice Reference 4.0.0,
 * p. 60 (Define Summary). These are the SDK's port-control error codes. */
#define CELL_VOICE_ERROR_ARGUMENT_INVALID    0x80310805
#define CELL_VOICE_ERROR_TOPOLOGY            0x80310807
#define CELL_VOICE_ERROR_DEVICE_NOT_PRESENT  0x80310812

/* Constants */
#define CELL_VOICE_PORT_MAX          128   /* mnc: was 16; Midnight Club: Los Angeles alone may have 33 */
#define CELL_VOICE_BITRATE_3850      3850
#define CELL_VOICE_BITRATE_4650      4650
#define CELL_VOICE_BITRATE_5700      5700
#define CELL_VOICE_BITRATE_7300      7300
#define CELL_VOICE_BITRATE_14400     14400

/* Port types */
#define CELL_VOICE_PORT_IN_MIC       0
#define CELL_VOICE_PORT_IN_PCMAUDIO  1
#define CELL_VOICE_PORT_IN_VOICE     2
#define CELL_VOICE_PORT_OUT_PCMAUDIO 3
#define CELL_VOICE_PORT_OUT_VOICE    4
#define CELL_VOICE_PORT_OUT_SECONDARY 5

/* Port states */
#define CELL_VOICE_PORTSTATE_IDLE      0
#define CELL_VOICE_PORTSTATE_READY     1
#define CELL_VOICE_PORTSTATE_BUFFERING 2
#define CELL_VOICE_PORTSTATE_RUNNING   3

/* Types */
typedef u32 CellVoicePortId;

typedef struct CellVoiceInitParam {
    s32 appType;
    s32 reserved;
    u32 version;
    u32 reserved2[4];
} CellVoiceInitParam;

typedef struct CellVoicePortParam {
    u32 portType;
    u32 threshold;
    u32 bitsRate;
    u32 sampleRate;
    u32 volume;
    u32 reserved[4];
} CellVoicePortParam;

/* mnc: what cellVoiceGetPortInfo fills in: portType u32 @0, state u32 @4, number of connected ports u32 @8, their
 * list (guest address) @12, bytes waiting u32 @16, bytes in one frame u32 @20. */
#define CELL_VOICE_BASE_PORT_INFO_SIZE 24

typedef void (*CellVoiceEventCallback)(s32 event, void* arg);

/* Functions */
s32 cellVoiceInit(const CellVoiceInitParam* param);
s32 cellVoiceEnd(void);

s32 cellVoiceCreatePort(CellVoicePortId* portId, const CellVoicePortParam* param);
s32 cellVoiceDeletePort(CellVoicePortId portId);

s32 cellVoiceConnectIPortToOPort(CellVoicePortId inPortId, CellVoicePortId outPortId);
s32 cellVoiceDisconnectIPortFromOPort(CellVoicePortId inPortId, CellVoicePortId outPortId);

s32 cellVoiceStart(void);
s32 cellVoiceStop(void);

s32 cellVoiceSetNotifyEventType(u32 eventType, u32 enableFlag);
s32 cellVoiceSetMuteFlag(CellVoicePortId portId, u32 muteFlag);
s32 cellVoiceSetVolume(CellVoicePortId portId, float volume);

s32 cellVoiceGetPortInfo(CellVoicePortId portId, void* info);
s32 cellVoiceSetPortAttr(CellVoicePortId portId, u32 attr, const void* attrValue);
s32 cellVoiceGetBitRate(CellVoicePortId portId, u32* bitrate);
s32 cellVoiceWriteToIPort(CellVoicePortId portId, const void* data, u32* size);
s32 cellVoiceReadFromOPort(CellVoicePortId portId, void* data, u32* size);

/* Port control. SDK libvoice Reference 4.0.0, pp. 8, 33, 41, 53.
 * These take the guest (big-endian) CellVoicePortParam:
 * portType u32 @0, threshold u16 @4, bMute u16 @6, volume f32 @8,
 * union @12 (voice.bitrate u32 for IN_VOICE/OUT_VOICE ports). */
s32 cellVoiceResetPort(CellVoicePortId portId);
s32 cellVoiceUpdatePort(CellVoicePortId portId, const CellVoicePortParam* param);
s32 cellVoiceGetSignalState(CellVoicePortId portId, u32 attr, void* attrValue);

s32 cellVoiceSetCallback(CellVoiceEventCallback callback, void* arg);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_CELL_VOICE_H */
