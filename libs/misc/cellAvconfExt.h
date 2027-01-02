/*
 * ps3recomp - cellAvconfExt HLE
 *
 * Extended audio/video configuration. Queries display capabilities,
 * HDMI info, and audio output parameters.
 */

#ifndef PS3RECOMP_CELL_AVCONF_EXT_H
#define PS3RECOMP_CELL_AVCONF_EXT_H

#include "ps3emu/ps3types.h"
#include "ps3emu/error_codes.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------------
 * Audio output
 * -----------------------------------------------------------------------*/
#define CELL_AUDIO_OUT_PRIMARY             0
#define CELL_AUDIO_OUT_SECONDARY           1

/* Output modes */
#define CELL_AUDIO_OUT_CODING_TYPE_LPCM    0
#define CELL_AUDIO_OUT_CODING_TYPE_AC3     1
#define CELL_AUDIO_OUT_CODING_TYPE_DTS     6

/* Channel counts */
#define CELL_AUDIO_OUT_CHNUM_2             2
#define CELL_AUDIO_OUT_CHNUM_6             6
#define CELL_AUDIO_OUT_CHNUM_8             8

/* Sampling rates */
#define CELL_AUDIO_OUT_FS_32KHZ            0x01
#define CELL_AUDIO_OUT_FS_44KHZ            0x02
#define CELL_AUDIO_OUT_FS_48KHZ            0x04
#define CELL_AUDIO_OUT_FS_88KHZ            0x08
#define CELL_AUDIO_OUT_FS_96KHZ            0x10
#define CELL_AUDIO_OUT_FS_176KHZ           0x20
#define CELL_AUDIO_OUT_FS_192KHZ           0x40

/* Downmixer modes */
#define CELL_AUDIO_OUT_DOWNMIXER_NONE      0
#define CELL_AUDIO_OUT_DOWNMIXER_TYPE_A    1
#define CELL_AUDIO_OUT_DOWNMIXER_TYPE_B    2

/* Speaker layouts */
#define CELL_AUDIO_OUT_SPEAKER_LAYOUT_2CH          0x0001
#define CELL_AUDIO_OUT_SPEAKER_LAYOUT_6CH_LREClr   0x10000
#define CELL_AUDIO_OUT_SPEAKER_LAYOUT_8CH_LREClrxy 0x40000000

/* ---------------------------------------------------------------------------
 * Types
 * -----------------------------------------------------------------------*/

typedef struct CellAudioOutSoundMode {
    u8  type;
    u8  channel;
    u8  fs;
    u8  reserved;
    u32 layout;                 /* big-endian in guest memory */
} CellAudioOutSoundMode;        /* 8 bytes */

typedef struct CellAudioOutDeviceInfo {
    u8  portType;
    u8  availableModeCount;
    u8  state;
    u8  reserved[3];
    u16 latency;                /* +0x06, big-endian in guest memory */
    CellAudioOutSoundMode availableModes[16]; /* +0x08..+0x87 (128 bytes) */
} CellAudioOutDeviceInfo;       /* 136 bytes (0x88) */

typedef struct CellAudioOutConfiguration {
    u8  channel;
    u8  encoder;
    u8  reserved[10];
    u32 downMixer;
} CellAudioOutConfiguration;

/* ---------------------------------------------------------------------------
 * Functions
 * -----------------------------------------------------------------------*/

s32 cellAudioOutGetSoundAvailability(u32 audioOut, u32 type, u32 fs, u32 option);
s32 cellAudioOutGetSoundAvailability2(u32 audioOut, u32 type, u32 fs, u32 ch, u32 option);

s32 cellAudioOutGetDeviceInfo(u32 audioOut, u32 deviceIndex,
                               CellAudioOutDeviceInfo* info);
s32 cellAudioOutGetConfiguration(u32 audioOut,
                                  CellAudioOutConfiguration* config,
                                  void* option, u32 optionSize);
s32 cellAudioOutConfigure(u32 audioOut, void* config, void* option, u32 waitForEvent);
s32 cellAudioOutGetState(u32 audioOut, u32 deviceIndex, void* state);
s32 cellAudioOutSetCopyControl(u32 audioOut, u32 control);

/* HDMI/display audio */
s32 cellAudioOutGetNumberOfDevice(u32 audioOut);

/* Video output extended queries */
s32 cellVideoOutGetGamma(u32 videoOut, float* gamma);
s32 cellVideoOutSetGamma(u32 videoOut, float gamma);
void avconf_register_ctx(void);
float cellAvconfExt_display_gamma(void);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_CELL_AVCONF_EXT_H */
