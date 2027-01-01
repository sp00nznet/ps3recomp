/* cellPad's input thread: every controller call is made on one thread, a stall
 * in SDL's controller update does not hold up the title, input and rumble still
 * arrive, a rumble ends when the title stops polling, a report is never seen
 * half-made, and cellPadEnd stops the thread.
 *
 *   clang -std=gnu17 -DPS3RECOMP_PAD_KEYBOARD_SDL -I include $(sdl2-config --cflags) \
 *         -I "$(sdl2-config --prefix)/include" libs/input/tests/test_pad_thread.c \
 *         $(sdl2-config --libs) -o /tmp/test_pad_thread && /tmp/test_pad_thread
 *
 * No controller is opened: the test defines the SDL calls the backend makes
 * (they take precedence over libSDL2's).
 */
#include "../cellPad.c"
#include <assert.h>
#include <unistd.h>
#include <sys/mman.h>
uint8_t* vm_base;
uint32_t ppu_vm_size;
int g_resv_store_active;
uint32_t g_ww_lo, g_ww_hi;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w) { (void)a; (void)v; (void)w; }
int spu_coh_is_reserved(uint32_t a) { (void)a; return 0; }
u32 cellGcm_flip_request_count(void) { return 0; }   /* PAD_CLOCK=flips */
void spu_coh_notify_write(uint32_t a) { (void)a; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}

/* ---- the fake SDL ----------------------------------------------------------- */
static int s_present;                 /* the one controller is plugged in */
static int s_handle;
static int s_held;                    /* its cross button; both keyboard keys */
static int s_stall_ms;                /* what an update takes */
static int s_updates, s_rumbles, s_rumble_lo, s_open;
static SDL_threadID s_title, s_only;  /* the title's thread; the one that updates */
#define GET(v)    __atomic_load_n(&(v), __ATOMIC_SEQ_CST)
#define SET(v, x) __atomic_store_n(&(v), (x), __ATOMIC_SEQ_CST)

void SDL_GameControllerUpdate(void)
{
    if (!s_only && SDL_ThreadID() != s_title) s_only = SDL_ThreadID();
    if (s_only) assert(SDL_ThreadID() == s_only);
    if (GET(s_stall_ms)) usleep((useconds_t)GET(s_stall_ms) * 1000);
    __atomic_fetch_add(&s_updates, 1, __ATOMIC_SEQ_CST);
}
int SDL_NumJoysticks(void) { return GET(s_present); }
SDL_bool SDL_IsGameController(int i) { return i < GET(s_present) ? SDL_TRUE : SDL_FALSE; }
SDL_JoystickID SDL_JoystickGetDeviceInstanceID(int i) { (void)i; return 5; }
SDL_JoystickGUID SDL_JoystickGetDeviceGUID(int i) { SDL_JoystickGUID g; (void)i; memset(&g, 7, sizeof g); return g; }
SDL_GameController* SDL_GameControllerOpen(int i) { (void)i; SET(s_open, 1); return (SDL_GameController*)&s_handle; }
void SDL_GameControllerClose(SDL_GameController* gc) { (void)gc; SET(s_open, 0); }
SDL_bool SDL_GameControllerGetAttached(SDL_GameController* gc) { (void)gc; return GET(s_present) ? SDL_TRUE : SDL_FALSE; }
const char* SDL_GameControllerName(SDL_GameController* gc) { (void)gc; return "Fake"; }
SDL_bool SDL_GameControllerHasRumble(SDL_GameController* gc) { (void)gc; return SDL_TRUE; }
int SDL_GameControllerRumble(SDL_GameController* gc, Uint16 lo, Uint16 hi, Uint32 ms)
{
    (void)gc; (void)hi; (void)ms;
    SET(s_rumble_lo, lo);
    __atomic_fetch_add(&s_rumbles, 1, __ATOMIC_SEQ_CST);
    return 0;
}
Uint8 SDL_GameControllerGetButton(SDL_GameController* gc, SDL_GameControllerButton b)
{ (void)gc; return b == SDL_CONTROLLER_BUTTON_A && GET(s_held); }
Sint16 SDL_GameControllerGetAxis(SDL_GameController* gc, SDL_GameControllerAxis a) { (void)gc; (void)a; return 0; }
int SDL_PeepEvents(SDL_Event* ev, int n, SDL_eventaction act, Uint32 lo, Uint32 hi)
{ (void)ev; (void)n; (void)act; (void)lo; (void)hi; return 0; }
Uint32 SDL_WasInit(Uint32 flags) { (void)flags; return flags; }
int SDL_InitSubSystem(Uint32 flags) { (void)flags; return 0; }
const char* SDL_GetError(void) { return "fake"; }
const Uint8* SDL_GetKeyboardState(int* n)
{
    static Uint8 keys[SDL_NUM_SCANCODES];
    if (n) *n = SDL_NUM_SCANCODES;
    keys[SDL_SCANCODE_Z] = keys[SDL_SCANCODE_X] = 1;      /* cross and circle, always */
    return keys;
}
SDL_Window* SDL_GetKeyboardFocus(void) { return (SDL_Window*)&s_handle; }

/* ---- helpers ---------------------------------------------------------------- */
/* DIGITAL2 of port 0, or -1 for "nothing new". */
static int read_digital2(void)
{
    const uint32_t ea = 0x2000;
    assert(cellPadGetData(0, (CellPadData*)(uintptr_t)ea) == CELL_OK);
    const uint8_t* b = vm_base + ea + 4 + CELL_PAD_BTN_OFFSET_DIGITAL2 * 2;
    return vm_base[ea + 3] ? (b[0] << 8 | b[1]) : -1;
}
static void wait_updates(int n) { const int from = GET(s_updates); while (GET(s_updates) - from < n) usleep(500); }

int main(void)
{
    alarm(60);                                             /* a deadlock must fail, not hang */
    setenv("PS3RECOMP_PAD_THREAD", "1", 1);
    vm_base = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    assert(vm_base != MAP_FAILED);
    s_title = SDL_ThreadID();

    /* The controller works, and only the thread talks to it. */
    s_present = 1;
    assert(cellPadInit(4) == CELL_OK);
    wait_updates(2);
    assert(s_only && s_only != s_title);
    SET(s_held, 1);
    wait_updates(2);
    int d; while ((d = read_digital2()) < 0) usleep(500);
    assert(d == 0x40);

    /* A slow update does not hold the title up, nor does its rumble request. */
    SET(s_stall_ms, 200);
    wait_updates(1);
    CellPadActParam* act = (CellPadActParam*)(vm_base + 0x3000);
    act->motor[CELL_PAD_ACTUATOR_PARAM_LARGE] = 255;
    const int rumbles = GET(s_rumbles);
    const unsigned long long t0 = pad_now_ms();
    for (int i = 0; i < 20; i++) {
        read_digital2();
        assert(cellPadSetActDirect(0, (CellPadActParam*)(uintptr_t)0x3000) == CELL_OK);
    }
    assert(pad_now_ms() - t0 < 100);                       /* 20 rounds, within one 200 ms update */
    SET(s_stall_ms, 0);
    wait_updates(3);
    assert(GET(s_rumble_lo) == 65535 && GET(s_rumbles) > rumbles);

    /* A title that stops polling lets its rumble run out; polling again
     * renews it. */
    usleep((PAD_RUMBLE_RENEW_MS + 200) * 1000);
    const int sent = GET(s_rumbles);
    usleep((PAD_RUMBLE_RENEW_MS + 200) * 1000);
    assert(GET(s_rumbles) == sent);
    read_digital2();
    wait_updates(3);
    assert(GET(s_rumbles) == sent + 1);

    /* No controller: the keyboard fills port 0. Each poll clears the port and
     * then fills it; the title sees only the filled one. */
    SET(s_present, 0);
    wait_updates(3);
    assert(!GET(s_open));
    for (int seen = 0; seen < 100; ) {
        d = read_digital2();
        if (d < 0) continue;
        assert(d == 0x60);                                 /* cross + circle */
        seen++;
    }

    /* End stops the thread; Init starts another. */
    assert(cellPadEnd() == CELL_OK);
    const int after = GET(s_updates);
    usleep(30 * 1000);
    assert(GET(s_updates) == after);
    s_only = 0;
    assert(cellPadInit(4) == CELL_OK);
    wait_updates(2);
    assert(cellPadEnd() == CELL_OK);
    printf("test_pad_thread: ok\n");
    return 0;
}
