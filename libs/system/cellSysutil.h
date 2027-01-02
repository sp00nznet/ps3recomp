/*
 * ps3recomp - cellSysutil HLE
 *
 * Core system utility functions: callbacks, system parameters,
 * BGM playback control, disc check, system cache, and overlay.
 */

#ifndef PS3RECOMP_CELL_SYSUTIL_H
#define PS3RECOMP_CELL_SYSUTIL_H

#include "ps3emu/ps3types.h"
#include "ps3emu/error_codes.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------------
 * Constants
 * -----------------------------------------------------------------------*/

/* System parameter IDs (cellSysutilGetSystemParamInt) */
#define CELL_SYSUTIL_SYSTEMPARAM_ID_LANG                 0x0111
#define CELL_SYSUTIL_SYSTEMPARAM_ID_ENTER_BUTTON_ASSIGN  0x0112
#define CELL_SYSUTIL_SYSTEMPARAM_ID_DATE_FORMAT          0x0114
#define CELL_SYSUTIL_SYSTEMPARAM_ID_TIME_FORMAT          0x0115
#define CELL_SYSUTIL_SYSTEMPARAM_ID_TIMEZONE             0x0116
#define CELL_SYSUTIL_SYSTEMPARAM_ID_SUMMERTIME           0x0117
#define CELL_SYSUTIL_SYSTEMPARAM_ID_GAME_PARENTAL_LEVEL  0x0121
#define CELL_SYSUTIL_SYSTEMPARAM_ID_LICENSE_AREA         0x0122
#define CELL_SYSUTIL_SYSTEMPARAM_ID_GAME_PARENTAL_LEVEL0_RESTRICT  0x0123

/* CELL_SYSUTIL_SYSTEMPARAM_ID_LICENSE_AREA values */
#define CELL_SYSUTIL_LICENSE_AREA_J      0   /* SCEJ */
#define CELL_SYSUTIL_LICENSE_AREA_A      1   /* SCEA (North America) */
#define CELL_SYSUTIL_LICENSE_AREA_E      2   /* SCEE (Europe, Oceania, Russia) */
#define CELL_SYSUTIL_LICENSE_AREA_H      3   /* SCEH */
#define CELL_SYSUTIL_LICENSE_AREA_K      4   /* SCEK */
#define CELL_SYSUTIL_LICENSE_AREA_C      5   /* SCH */
#define CELL_SYSUTIL_LICENSE_AREA_OTHER  100
#define CELL_SYSUTIL_SYSTEMPARAM_ID_CURRENT_USER_HAS_NP_ACCOUNT    0x0141
#define CELL_SYSUTIL_SYSTEMPARAM_ID_CAMERA_PLFREQ        0x0151
#define CELL_SYSUTIL_SYSTEMPARAM_ID_PAD_RUMBLE           0x0152
#define CELL_SYSUTIL_SYSTEMPARAM_ID_KEYBOARD_TYPE        0x0153
#define CELL_SYSUTIL_SYSTEMPARAM_ID_JAPANESE_KEYBOARD_ENTRY_METHOD  0x0154
#define CELL_SYSUTIL_SYSTEMPARAM_ID_CHINESE_KEYBOARD_ENTRY_METHOD  0x0155
#define CELL_SYSUTIL_SYSTEMPARAM_ID_PAD_AUTOOFF          0x0156

/* System parameter string IDs (cellSysutilGetSystemParamString) */
#define CELL_SYSUTIL_SYSTEMPARAM_ID_NICKNAME             0x0113
#define CELL_SYSUTIL_SYSTEMPARAM_ID_CURRENT_USERNAME     0x0131

/* Language constants */
#define CELL_SYSUTIL_LANG_JAPANESE           0
#define CELL_SYSUTIL_LANG_ENGLISH_US         1
#define CELL_SYSUTIL_LANG_FRENCH             2
#define CELL_SYSUTIL_LANG_SPANISH            3
#define CELL_SYSUTIL_LANG_GERMAN             4
#define CELL_SYSUTIL_LANG_ITALIAN            5
#define CELL_SYSUTIL_LANG_DUTCH              6
#define CELL_SYSUTIL_LANG_PORTUGUESE_PT      7
#define CELL_SYSUTIL_LANG_RUSSIAN            8
#define CELL_SYSUTIL_LANG_KOREAN             9
#define CELL_SYSUTIL_LANG_CHINESE_T          10
#define CELL_SYSUTIL_LANG_CHINESE_S          11
#define CELL_SYSUTIL_LANG_FINNISH            12
#define CELL_SYSUTIL_LANG_SWEDISH            13
#define CELL_SYSUTIL_LANG_DANISH             14
#define CELL_SYSUTIL_LANG_NORWEGIAN          15
#define CELL_SYSUTIL_LANG_POLISH             16
#define CELL_SYSUTIL_LANG_PORTUGUESE_BR      17
#define CELL_SYSUTIL_LANG_ENGLISH_GB         18
#define CELL_SYSUTIL_LANG_TURKISH            19

/* Enter button assign */
#define CELL_SYSUTIL_ENTER_BUTTON_ASSIGN_CIRCLE  0
#define CELL_SYSUTIL_ENTER_BUTTON_ASSIGN_CROSS   1

/* Callback status codes */
#define CELL_SYSUTIL_REQUEST_EXITGAME         0x0101
#define CELL_SYSUTIL_DRAWING_BEGIN            0x0121
#define CELL_SYSUTIL_DRAWING_END              0x0122
#define CELL_SYSUTIL_SYSTEM_MENU_OPEN         0x0131
#define CELL_SYSUTIL_SYSTEM_MENU_CLOSE        0x0132
#define CELL_SYSUTIL_BGMPLAYBACK_PLAY         0x0141
#define CELL_SYSUTIL_BGMPLAYBACK_STOP         0x0142
#define CELL_SYSUTIL_NP_INVITATION_SELECTED   0x0151

/* Maximum callback slots */
#define CELL_SYSUTIL_MAX_CALLBACKS  4

/* BGM playback: the user's own music, started from the console's menu */
#define CELL_SYSUTIL_BGMPLAYBACK_ERROR_PARAM     0x8002B101
#define CELL_SYSUTIL_BGMPLAYBACK_STATUS_PLAY     0
#define CELL_SYSUTIL_BGMPLAYBACK_STATUS_STOP     1
#define CELL_SYSUTIL_BGMPLAYBACK_STATUS_ENABLE   0
#define CELL_SYSUTIL_BGMPLAYBACK_STATUS_DISABLE  1

/* System cache path size */
#define CELL_SYSCACHE_PATH_MAX  1055

/* Disc game types */
#define CELL_DISCGAME_TYPE_DISC    1
#define CELL_DISCGAME_TYPE_HDD     2
#define CELL_DISCGAME_SYSP_TITLEID_SIZE   10
#define CELL_DISCGAME_ERROR_NOT_DISCBOOT  0x8002BD02

/* Callback function type */
typedef void (*CellSysutilCallback)(u64 status, u64 param, void* userdata);

/* ---------------------------------------------------------------------------
 * Core callbacks & params
 * -----------------------------------------------------------------------*/

s32 cellSysutilRegisterCallback(s32 slot, CellSysutilCallback func, void* userdata);
s32 cellSysutilUnregisterCallback(s32 slot);
s32 cellSysutilCheckCallback(void);
s32 cellSysutilQueueGuestCallbackArgs(u32 opd, const u64 args[8]);
s32 cellSysutilQueueGuestCallback(u32 opd, u64 arg0, u64 arg1);

/* Internal HLE completion queue, delivered by the guest's next callback poll. */
s32 cellSysutilQueueGuestCallback(u32 opd, u64 arg0, u64 arg1);
/* Copy eight guest register arguments into the deferred completion queue. */
s32 cellSysutilQueueGuestCallbackArgs(u32 opd, const u64 args[8]);

/* Host-side helper: queue a sysutil event to be delivered to the game's
 * registered callback at the next cellSysutilCheckCallback poll. status
 * is one of the CELL_SYSUTIL_* event codes (REQUEST_EXITGAME,
 * SYSTEM_MENU_OPEN, DRAWING_BEGIN/END, etc.). param is event-specific.
 *
 * The slot must match the slot the game registered against; flOw and most
 * games use slot 0. */
void cellSysutilQueueEvent(int slot, u32 status, u32 param);

/* Installs a pump that cellSysutilCheckCallback runs before delivering queued
 * events (the native OSK host's lifecycle). NULL removes it. */
void cellSysutil_set_osk_pump(void (*pump)(void));

/* Quit the game from the host (the window closed, Cmd+Q, a host menu):
 * sends REQUEST_EXITGAME to every registered callback, then ends the process
 * with status 0 if the title has not within PS3_QUIT_GRACE_MS (default
 * 3000), never while a save is being written. Returns at once; a second call
 * does nothing. ps3_host_quitting(): 1 once asked. */
void ps3_host_quit(const char* why);
int  ps3_host_quitting(void);

/* value_ea / buf_ea are GUEST addresses, not host pointers: both write into
 * the title's own memory through vm_write*. Spelt u32 so a caller cannot
 * translate the argument first and hand over a host address. */
s32 cellSysutilGetSystemParamInt(s32 id, u32 value_ea);
s32 cellSysutilGetSystemParamString(s32 id, u32 buf_ea, u32 bufsize);

/* ---------------------------------------------------------------------------
 * BGM playback control
 * -----------------------------------------------------------------------*/

s32 cellSysutilEnableBgmPlayback(void);
s32 cellSysutilDisableBgmPlayback(void);
s32 cellSysutilGetBgmPlaybackStatus(void* status);
s32 cellSysutilGetBgmPlaybackStatus2(void* status);
s32 cellSysutilSetBgmPlaybackExtraParam(void* param);
s32 cellSysutilEnableBgmPlaybackEx(s32 param);
s32 cellSysutilDisableBgmPlaybackEx(void);

/* ---------------------------------------------------------------------------
 * System cache
 * -----------------------------------------------------------------------*/

s32 cellSysCacheMount(char* cachePath);
s32 cellSysCacheClear(void);

/* ---------------------------------------------------------------------------
 * Disc game check
 * -----------------------------------------------------------------------*/

s32 cellDiscGameGetBootDiscInfo(void* getParam);
s32 cellDiscGameRegisterDiscChangeCallback(void (*callback)(void*), void* arg);
s32 cellDiscGameUnregisterDiscChangeCallback(void);

/* ---------------------------------------------------------------------------
 * cellSysconf (exported by cellSysutil): the system accessory settings
 * screen (Bluetooth headset and the like)
 * -----------------------------------------------------------------------*/

/* `func` is the guest callback's OPD, void func(s32 result, void* userdata);
 * `userdata` a guest pointer handed back to it. */
s32 cellSysconfOpen(u32 type, u32 func, u32 userdata, u32 extparam, u32 id);
s32 cellSysconfAbort(void);

/* ---------------------------------------------------------------------------
 * Misc utilities
 * -----------------------------------------------------------------------*/

s32 cellSysutilGetLicenseArea(void);
s32 cellSysutilIsMeetingApp(void);

#ifdef __cplusplus
}
#endif

#endif /* PS3RECOMP_CELL_SYSUTIL_H */
