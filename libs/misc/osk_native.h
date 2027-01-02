/*
 * ps3recomp - native on-screen keyboard (cellOskDialog) host bridge
 *
 * cellOskDialog.c routes LoadAsync/UnloadAsync/GetInputText/Abort here when a
 * native host is built in. osk_native.c owns the guest-visible lifecycle (one
 * dialog at a time, a generation token per request, LOADED/FINISHED/UNLOADED
 * delivered from the guest's own cellSysutilCheckCallback poll). A host owns
 * only the user interface: it receives a copied request and reports back with
 * host-owned data. No guest address crosses into a host.
 *
 * Hosts are opt-in at build time, except the Windows one:
 *   PS3RECOMP_NATIVE_OSK_HEADLESS  POSIX without a toolkit dialog; a dialog is
 *                                  confirmed only through the control mailbox
 *                                  (osk_headless.c).
 *   PS3RECOMP_NATIVE_OSK_MACOS     macOS: an AppKit sheet on the window the
 *                                  Metal backend registers (osk_macos.m).
 *   PS3RECOMP_NATIVE_OSK_WINDOWS   Windows: a small owned Win32 dialog run on
 *                                  the thread that pumps the game window
 *                                  (osk_win32.c).
 * PS3RECOMP_DISABLE_NATIVE_OSK forces the legacy stub. PS3RECOMP_TEST_NATIVE_OSK
 * builds the lifecycle for a test that supplies its own host.
 */
#ifndef PS3RECOMP_OSK_NATIVE_H
#define PS3RECOMP_OSK_NATIVE_H
#include <stdint.h>

#if (((!defined(_WIN32) && !defined(__APPLE__) && defined(PS3RECOMP_NATIVE_OSK_HEADLESS)) || \
      (defined(__APPLE__) && defined(PS3RECOMP_NATIVE_OSK_MACOS)) || \
      (defined(_WIN32) && defined(PS3RECOMP_NATIVE_OSK_WINDOWS))) && \
     !defined(PS3RECOMP_DISABLE_NATIVE_OSK)) || defined(PS3RECOMP_TEST_NATIVE_OSK)
#define PS3RECOMP_NATIVE_OSK 1
#endif
#if defined(_WIN32) && defined(PS3RECOMP_NATIVE_OSK_WINDOWS) && \
    !defined(PS3RECOMP_DISABLE_NATIVE_OSK) && !defined(PS3RECOMP_TEST_NATIVE_OSK)
#define OSK_NATIVE_HAS_WIN32_HOST 1
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* A request copied out of guest memory. Strings are host-endian UTF-16. */
typedef struct {
    uint64_t token;                  /* generation; never reused in a process */
    uint32_t limit, panels, prohibit;
    uint16_t message[513], initial[513];
} OskNativeRequest;

/* ---- implemented by the host ---------------------------------------------- */
int  osk_native_available(void);
void osk_native_open(const OskNativeRequest* request);   /* any thread */
void osk_native_close(uint64_t token);                   /* any thread */
/* Press the host's own OK for an open generation (control mailbox). */
void osk_native_confirm(uint64_t token);

/* macOS host: the window a dialog attaches to as a sheet (an NSWindow*), or
 * NULL. Main thread only; closing the window makes the host unavailable. */
void osk_native_macos_set_window(void* window);
/* Any thread: a sheet is up and owns the keyboard (cellPad's keyboard pad
 * stands down meanwhile). */
int  osk_native_macos_input_active(void);

/* ---- implemented by osk_native.c, called by the host ---------------------- */
int  osk_native_is_pending(uint64_t token);   /* loaded, not yet shown */
int  osk_native_is_open(uint64_t token);
void osk_native_did_open(uint64_t token);
/* result: 0 OK (text applies), 1 cancelled by the user. */
void osk_native_did_finish(uint64_t token, int32_t result, const uint16_t* text, uint32_t length);
/* The host went away (window closed) before the user answered. */
void osk_native_host_closed(uint64_t token);
/* True only for the current generation with a user OK/Cancel result. */
int  osk_native_has_ui_result(uint64_t token);

/* ---- called by cellOskDialog.c with guest addresses ------------------------ */
int32_t osk_native_load(uint32_t param, uint32_t input);
int32_t osk_native_unload(uint32_t result);
int32_t osk_native_get_text(uint32_t result);
int32_t osk_native_abort(void);
/* Delivers pending lifecycle events; run from cellSysutilCheckCallback. */
void cellOskDialog_tick(void);

#ifdef OSK_NATIVE_HAS_WIN32_HOST
/* Windows host. set_window, pump and handle_message run on the thread that
 * owns the game window and pumps its messages; set_window(NULL) retires any
 * dialog before the window goes away. handle_message returns nonzero when the
 * message belonged to the dialog (the caller then skips it). */
void osk_native_win32_set_window(void* hwnd);
void osk_native_win32_pump(void);
int  osk_native_win32_handle_message(void* msg);
/* Any thread: a dialog is queued or open and owns the keyboard. */
int  osk_native_win32_input_active(void);
#endif

#ifdef __cplusplus
}
#endif
#endif
