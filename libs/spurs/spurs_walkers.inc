static SRWLOCK jc_pool_lock = SRWLOCK_INIT;
static HANDLE jc_ready[MAX_JOBCHAINS];
static DWORD WINAPI jc_loop(LPVOID p) {
    int i = (int)(intptr_t)p;
    AcquireSRWLockShared(&jc_pool_lock);
    HANDLE wake = jc_ready[i];
    ReleaseSRWLockShared(&jc_pool_lock);
    for (;;) {
        jc_place_thread(2);
        jc_thread(p);
        if (WaitForSingleObject(wake, 2000) == WAIT_OBJECT_0)
            continue;
        AcquireSRWLockExclusive(&jc_pool_lock);
        if (WaitForSingleObject(wake, 0) == WAIT_OBJECT_0) {
            ReleaseSRWLockExclusive(&jc_pool_lock);
            continue;
        }
        jc_ready[i] = NULL;
        CloseHandle(wake);
        ReleaseSRWLockExclusive(&jc_pool_lock);
        return 0;
    }
}
/* Only the winner of the running CAS schedules a walk. A re-kick while
   executing is still handled by the original worker handoff. */

static int jc_schedule(int i) {
    AcquireSRWLockExclusive(&jc_pool_lock);
    int ok = 0;
    if (jc_ready[i])
        ok = SetEvent(jc_ready[i]);
    else {
        HANDLE wake = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (wake) {
            jc_ready[i] = wake;
            HANDLE th = CreateThread(NULL, 1u << 20, jc_loop, (LPVOID)(intptr_t)i, 0, NULL);
            if (th) {
                CloseHandle(th);
                ok = 1;
            } else {
                jc_ready[i] = NULL;
                CloseHandle(wake);
            }
        }
    }
    ReleaseSRWLockExclusive(&jc_pool_lock);
    return ok;
}
