/*
 * ps3recomp - cellVideoOut HLE implementation
 *
 * Video output configuration: resolution, display mode, device info.
 * Defaults to 1280x720 (720p).
 */

#include "cellVideoOut.h"
#include "ps3emu/endian.h"
#include "rsx_draw_engine.h"
#include "../../runtime/ppu/ppu_memory.h"   /* vm_base (guest mem) */
#include <stdio.h>
#include <string.h>
#include <stdint.h>

/* The generic HLE adapter passes GUEST addresses for pointer args; translate to
 * a host pointer. (Values written through it stay big-endian via ps3_bswap*.) */
#define GUEST_PTR(p, T) ((T)((p) ? (void*)(vm_base + (uint32_t)(uintptr_t)(p)) : (void*)0))

/* ---------------------------------------------------------------------------
 * Internal state
 * -----------------------------------------------------------------------*/

static u8  s_resolution_id  = CELL_VIDEO_OUT_RESOLUTION_720;
static u8  s_color_format   = CELL_VIDEO_OUT_BUFFER_COLOR_FORMAT_X8R8G8B8;
static u8  s_aspect         = CELL_VIDEO_OUT_ASPECT_16_9;
static u32 s_pitch          = 1280 * 4;

static void get_resolution_wh(u32 resId, u16* w, u16* h);

/* ---------------------------------------------------------------------------
 * Configuration
 * -----------------------------------------------------------------------*/

void cellVideoOut_set_resolution(u8 resolutionId)
{
    s_resolution_id = resolutionId;

    /* Update pitch based on resolution (host-endian helper; the public
     * cellVideoOutGetResolution writes guest big-endian now) */
    u16 w, h;
    get_resolution_wh(resolutionId, &w, &h);
    s_pitch = (u32)w * 4;
    rsx_draw_engine_set_video_mode(w, h);
}

/* ---------------------------------------------------------------------------
 * Helpers
 * -----------------------------------------------------------------------*/

static void get_resolution_wh(u32 resId, u16* w, u16* h)
{
    switch (resId) {
    case CELL_VIDEO_OUT_RESOLUTION_1080:
        *w = 1920; *h = 1080; break;
    case CELL_VIDEO_OUT_RESOLUTION_720:
        *w = 1280; *h = 720;  break;
    case CELL_VIDEO_OUT_RESOLUTION_480:
        *w = 720;  *h = 480;  break;
    case CELL_VIDEO_OUT_RESOLUTION_576:
        *w = 720;  *h = 576;  break;
    case CELL_VIDEO_OUT_RESOLUTION_1600x1080:
        *w = 1600; *h = 1080; break;
    case CELL_VIDEO_OUT_RESOLUTION_1440x1080:
        *w = 1440; *h = 1080; break;
    case CELL_VIDEO_OUT_RESOLUTION_1280x1080:
        *w = 1280; *h = 1080; break;
    case CELL_VIDEO_OUT_RESOLUTION_960x1080:
        *w = 960;  *h = 1080; break;
    default:
        *w = 1280; *h = 720;  break;
    }
}

/* ---------------------------------------------------------------------------
 * API implementations
 * -----------------------------------------------------------------------*/

s32 cellVideoOutGetState(u32 videoOut, u32 deviceIndex, CellVideoOutState* state)
{
    printf("[cellVideoOut] GetState(videoOut=%u, deviceIndex=%u)\n",
           videoOut, deviceIndex);

    if (!state)
        return CELL_VIDEO_OUT_ERROR_ILLEGAL_PARAMETER;

    if (videoOut != CELL_VIDEO_OUT_PRIMARY && videoOut != CELL_VIDEO_OUT_SECONDARY)
        return CELL_VIDEO_OUT_ERROR_UNSUPPORTED_VIDEO_OUT;

    state = GUEST_PTR(state, CellVideoOutState*);
    memset(state, 0, sizeof(CellVideoOutState));

    if (videoOut == CELL_VIDEO_OUT_PRIMARY) {
        state->state      = 0; /* CELL_VIDEO_OUT_OUTPUT_STATE_ENABLED (was 2=PREPARING; PhyreEngine gates render-target config on ENABLED) */
        state->colorSpace = CELL_VIDEO_OUT_COLOR_SPACE_RGB;

        /* Fill the 8-byte displayMode struct byte-wise (endian-safe): the
         * guest reads resolutionId/scanMode/aspect as individual bytes. */
        (void)0;
        state->displayMode.resolutionId = (u8)s_resolution_id;
        state->displayMode.scanMode     = CELL_VIDEO_OUT_SCAN_MODE_PROGRESSIVE;
        state->displayMode.conversion   = 0;
        state->displayMode.aspect       = CELL_VIDEO_OUT_ASPECT_16_9;
        state->displayMode.refreshRates = ps3_bswap16(0x0001); /* 59.94Hz flag */
    } else {
        state->state = 1; /* CELL_VIDEO_OUT_OUTPUT_STATE_DISABLED */
    }

    return CELL_OK;
}

s32 cellVideoOutGetResolution(u32 resolutionId, CellVideoOutResolution* resolution)
{
    if (!resolution)
        return CELL_VIDEO_OUT_ERROR_ILLEGAL_PARAMETER;

    /* The out-struct lives in guest memory: fields are big-endian.
     * (Host-endian writes here fed the game byte-swapped width/height —
     * 0xD002x0xE001 instead of 720x480 — which wrecked its display-buffer
     * setup.) */
    u16 w, h;
    get_resolution_wh(resolutionId, &w, &h);
    resolution = GUEST_PTR(resolution, CellVideoOutResolution*);
    resolution->width  = ps3_bswap16(w);
    resolution->height = ps3_bswap16(h);

    printf("[cellVideoOut] GetResolution(id=%u) -> %ux%u\n", resolutionId, w, h);

    return CELL_OK;
}

s32 cellVideoOutConfigure(u32 videoOut, CellVideoOutConfiguration* config,
                            void* option, u32 waitForEvent)
{
    printf("[cellVideoOut] Configure(videoOut=%u)\n", videoOut);

    if (!config)
        return CELL_VIDEO_OUT_ERROR_ILLEGAL_PARAMETER;

    if (videoOut != CELL_VIDEO_OUT_PRIMARY)
        return CELL_VIDEO_OUT_ERROR_UNSUPPORTED_VIDEO_OUT;

    config = GUEST_PTR(config, CellVideoOutConfiguration*);
    s_resolution_id = config->resolutionId;
    s_color_format  = config->format;
    s_aspect        = config->aspect;

    u16 w, h;
    get_resolution_wh(s_resolution_id, &w, &h);
    rsx_draw_engine_set_video_mode(w, h);

    /* config is a guest BE struct: byte-swap multi-byte reads */
    s_pitch = ps3_bswap32(config->pitch);
    if (!s_pitch) s_pitch = (u32)w * 4;

    printf("[cellVideoOut] Configure: resId=%u, format=%u, aspect=%u, pitch=%u\n",
           s_resolution_id, s_color_format, s_aspect, s_pitch);

    return CELL_OK;
}

s32 cellVideoOutGetConfiguration(u32 videoOut, CellVideoOutConfiguration* config,
                                   void* option)
{
    printf("[cellVideoOut] GetConfiguration(videoOut=%u)\n", videoOut);

    if (!config)
        return CELL_VIDEO_OUT_ERROR_ILLEGAL_PARAMETER;

    if (videoOut != CELL_VIDEO_OUT_PRIMARY)
        return CELL_VIDEO_OUT_ERROR_UNSUPPORTED_VIDEO_OUT;

    config = GUEST_PTR(config, CellVideoOutConfiguration*);
    memset(config, 0, sizeof(CellVideoOutConfiguration));
    config->resolutionId = s_resolution_id;
    config->format       = s_color_format;
    config->aspect       = s_aspect;
    config->pitch        = ps3_bswap32(s_pitch);  /* guest BE struct */

    return CELL_OK;
}

s32 cellVideoOutGetDeviceInfo(u32 videoOut, u32 deviceIndex,
                               CellVideoOutDeviceInfo* info)
{
    printf("[cellVideoOut] GetDeviceInfo(videoOut=%u, deviceIndex=%u)\n",
           videoOut, deviceIndex);

    if (!info)
        return CELL_VIDEO_OUT_ERROR_ILLEGAL_PARAMETER;

    if (videoOut != CELL_VIDEO_OUT_PRIMARY)
        return CELL_VIDEO_OUT_ERROR_UNSUPPORTED_VIDEO_OUT;

    info = GUEST_PTR(info, CellVideoOutDeviceInfo*);
    memset(info, 0, sizeof(CellVideoOutDeviceInfo));

    info->portType       = CELL_VIDEO_OUT_OUTPUT_HDMI;
    info->colorSpace     = CELL_VIDEO_OUT_COLOR_SPACE_RGB;
    info->latency        = ps3_bswap16(100);
    info->state          = CELL_VIDEO_OUT_DEVICE_STATE_AVAILABLE;
    info->rgbOutputRange = 1;

    /* Color info (0x0C..0x1F): chromaticities default to 0xFFFF, gamma = 100 (BE) */
    info->colorInfo.redX   = 0xFFFFu;
    info->colorInfo.redY   = 0xFFFFu;
    info->colorInfo.greenX = 0xFFFFu;
    info->colorInfo.greenY = 0xFFFFu;
    info->colorInfo.blueX  = 0xFFFFu;
    info->colorInfo.blueY  = 0xFFFFu;
    info->colorInfo.whiteX = 0xFFFFu;
    info->colorInfo.whiteY = 0xFFFFu;
    info->colorInfo.gamma  = ps3_bswap32(100u);

    const u16 rates_be = ps3_bswap16(CELL_VIDEO_OUT_REFRESH_RATE_59_94HZ |
                                     CELL_VIDEO_OUT_REFRESH_RATE_50HZ);

    /* Report supported modes */
    int idx = 0;

    /* 480p */
    info->availableModes[idx].resolutionId = CELL_VIDEO_OUT_RESOLUTION_480;
    info->availableModes[idx].scanMode     = CELL_VIDEO_OUT_SCAN_MODE_PROGRESSIVE;
    info->availableModes[idx].aspect       = CELL_VIDEO_OUT_ASPECT_16_9;
    info->availableModes[idx].refreshRates = rates_be;
    idx++;

    /* 576p */
    info->availableModes[idx].resolutionId = CELL_VIDEO_OUT_RESOLUTION_576;
    info->availableModes[idx].scanMode     = CELL_VIDEO_OUT_SCAN_MODE_PROGRESSIVE;
    info->availableModes[idx].aspect       = CELL_VIDEO_OUT_ASPECT_16_9;
    info->availableModes[idx].refreshRates = rates_be;
    idx++;

    /* 720p */
    info->availableModes[idx].resolutionId = CELL_VIDEO_OUT_RESOLUTION_720;
    info->availableModes[idx].scanMode     = CELL_VIDEO_OUT_SCAN_MODE_PROGRESSIVE;
    info->availableModes[idx].aspect       = CELL_VIDEO_OUT_ASPECT_16_9;
    info->availableModes[idx].refreshRates = rates_be;
    idx++;

    /* 1080p */
    info->availableModes[idx].resolutionId = CELL_VIDEO_OUT_RESOLUTION_1080;
    info->availableModes[idx].scanMode     = CELL_VIDEO_OUT_SCAN_MODE_PROGRESSIVE;
    info->availableModes[idx].aspect       = CELL_VIDEO_OUT_ASPECT_16_9;
    info->availableModes[idx].refreshRates = rates_be;
    idx++;

    info->availableModeCount = (u8)idx;

    return CELL_OK;
}

s32 cellVideoOutGetNumberOfDevice(u32 videoOut)
{
    printf("[cellVideoOut] GetNumberOfDevice(videoOut=%u)\n", videoOut);

    if (videoOut == CELL_VIDEO_OUT_PRIMARY)
        return 1;

    return 0;
}

/* Is (resolutionId, aspect) available on this output? Return 1 (available) for
 * the primary output. A 0 here makes the game skip its display-buffer/tile
 * setup, leaving a null render object it later dereferences. */
s32 cellVideoOutGetResolutionAvailability(u32 videoOut, u32 resolutionId,
                                          u32 aspect, u32 option)
{
    (void)aspect; (void)option;
    /* Stereoscopic 3D and dual-view modes have ids from 0x80 up (0x81 is 720p
     * frame packing). Reporting them available tells the title a 3D TV is
     * attached: MLB The Show 16 then asks to switch to 3D and, on yes, renders
     * every frame twice, stacked over-under. No host display here is one. */
    const s32 avail = (videoOut == CELL_VIDEO_OUT_PRIMARY && resolutionId < 0x80) ? 1 : 0;
    printf("[cellVideoOut] GetResolutionAvailability(out=%u, res=%u) -> %d\n",
           videoOut, resolutionId, avail);
    return avail;
}
