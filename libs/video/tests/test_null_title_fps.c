/* Check the public null-backend callbacks without a window or game data. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static ULONGLONG clock_ms = 100;
static char caption[256];
static unsigned caption_updates;
static double live_fps;
static ULONGLONG WINAPI test_clock(void) { return clock_ms; }
static BOOL WINAPI test_caption(HWND hwnd, LPCSTR text)
{
    (void)hwnd;
    snprintf(caption, sizeof(caption), "%s", text);
    caption_updates++;
    return TRUE;
}
static HWND WINAPI test_window(DWORD ex, LPCSTR cls, LPCSTR title, DWORD style,
                              int x, int y, int w, int h, HWND parent,
                              HMENU menu, HINSTANCE inst, LPVOID param)
{
    (void)ex; (void)cls; (void)title; (void)style; (void)x; (void)y;
    (void)w; (void)h; (void)parent; (void)menu; (void)inst; (void)param;
    return (HWND)(uintptr_t)1;
}
static HDC WINAPI test_dc(HWND hwnd) { (void)hwnd; return NULL; }
static ATOM WINAPI test_class(const WNDCLASSEXA* cls) { (void)cls; return 1; }
static EXECUTION_STATE WINAPI test_power(EXECUTION_STATE flags) { return flags; }
static BOOL WINAPI test_invalidate(HWND hwnd, const RECT* rect, BOOL erase)
{ (void)hwnd; (void)rect; (void)erase; return TRUE; }
static BOOL WINAPI test_messages(LPMSG msg, HWND hwnd, UINT first, UINT last, UINT mode)
{ (void)msg; (void)hwnd; (void)first; (void)last; (void)mode; return FALSE; }
static BOOL WINAPI test_destroy(HWND hwnd) { (void)hwnd; return TRUE; }
static int WINAPI test_release(HWND hwnd, HDC dc) { (void)hwnd; (void)dc; return 1; }

#define GetTickCount64 test_clock
#define SetWindowTextA test_caption
#define CreateWindowExA test_window
#define GetDC test_dc
#define RegisterClassExA test_class
#define SetThreadExecutionState test_power
#define InvalidateRect test_invalidate
#define PeekMessageA test_messages
#define DestroyWindow test_destroy
#define ReleaseDC test_release
#include "../rsx_null_backend.c"

static rsx_backend* backend;
void rsx_set_backend(rsx_backend* value) { backend = value; }
u32 rsx_live_draw_get_last_draws(void) { return 7; }
double rsx_live_draw_get_present_fps(void) { return live_fps; }

static void expect_fps(const char* expected)
{
    assert(rsx_null_backend_pump_messages() == 0);
    assert(strstr(caption, expected));
}

int main(void)
{
    assert(rsx_null_backend_init(640, 480, "fixture") == 0);
    assert(backend);
    for (unsigned i = 0; i < 12; ++i) backend->end_frame(backend->userdata);
    for (unsigned i = 0; i < 3; ++i) backend->present(backend->userdata, 0);
    clock_ms = 1099;
    assert(rsx_null_backend_pump_messages() == 0);
    assert(caption_updates == 0);
    clock_ms = 1100;
    expect_fps("FPS: 3.00");
    assert(strstr(caption, "draws: 7 | 640x480"));

    /* An offscreen-only interval has no presents. */
    for (unsigned i = 0; i < 20; ++i) backend->end_frame(backend->userdata);
    clock_ms = 2100;
    expect_fps("FPS: 0.00");

    /* The denominator uses elapsed time, not an assumed one-second interval. */
    for (unsigned i = 0; i < 5; ++i) backend->present(backend->userdata, 0);
    clock_ms = 4600;
    expect_fps("FPS: 2.00");

    rsx_null_backend_suppress_present(1);
    for (unsigned i = 0; i < 9; ++i) backend->present(backend->userdata, 0);
    live_fps = 17.5;
    clock_ms = 5600;
    expect_fps("FPS: 17.50");
    live_fps = 0;
    clock_ms = 6600;
    expect_fps("FPS: 0.00");
    rsx_null_backend_suppress_present(0);
    backend->present(backend->userdata, 0);
    clock_ms = 7600;
    expect_fps("FPS: 1.00");
    assert(caption_updates == 6);
    rsx_null_backend_shutdown();
    puts("PASS: title counts presents, not batches");
    return 0;
}
