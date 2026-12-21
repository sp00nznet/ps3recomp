#pragma once
#include <stdint.h>
#include <windows.h>
/* Windows clang. Zero initialize lanes. Join every submitted prefix before reuse. */
/* Single producer. Submit a contiguous prefix, then release it with finish.
 * A callback must check permit==1 before visible effects. A failed callback
 * must leave no effects. The caller replays the uncommitted suffix. */
typedef struct __declspec(align(64)) spurs_ordered_lane {
    HANDLE event, thread;
    int (*run)(void *);
    void *arg;
    volatile long *permit;
    long ready;
    int busy;
    unsigned hot, cold;
    __declspec(align(64)) struct spurs_ordered_lane *next;
    long done;
    int success;
} spurs_ordered_lane;
static inline void spurs_ordered_pause(unsigned *spins) {
    if (++*spins % 8192 == 0)
        SwitchToThread();
    else
        YieldProcessor();
}
static DWORD WINAPI spurs_ordered_main(void *arg) {
    spurs_ordered_lane *l = (spurs_ordered_lane *)arg;
    for (;;) {
        unsigned limit = 512;
        for (unsigned i = 0; i < limit && !__atomic_load_n(&l->ready, __ATOMIC_ACQUIRE); i++)
            YieldProcessor();
        /* Single producer cannot reuse a lane until it observes done.
           After acquiring ready=1 there is no competing writer until then. */
        if (__atomic_load_n(&l->ready, __ATOMIC_ACQUIRE) != 1 &&
            _InterlockedCompareExchange(&l->ready, -1, 0) == 0) {
            if (WaitForSingleObject(l->event, INFINITE) != WAIT_OBJECT_0)
                return 1;
        }
        __atomic_store_n(&l->ready, 0, __ATOMIC_RELAXED);
        if (!l->run)
            return 0;
        int ok = l->run(l->arg);
        unsigned spin = 0;
        long permit;
        while (!(permit = __atomic_load_n(l->permit, __ATOMIC_ACQUIRE)))
            spurs_ordered_pause(&spin);
        l->success = ok && permit == 1;
        /* next is published by the producer before granting the first permit.
           The last done synchronizes all earlier results through this chain. */
        if (l->next)
            __atomic_store_n(l->next->permit, l->success ? 1 : 2, __ATOMIC_RELEASE);
        else
            __atomic_store_n(&l->done, 1, __ATOMIC_RELEASE);
    }
}
static inline int spurs_ordered_wake(spurs_ordered_lane *l) {
    if (__atomic_exchange_n(&l->ready, 1, __ATOMIC_ACQ_REL) == -1) {
        l->cold++;
        if (!SetEvent(l->event)) {
            _InterlockedExchange(&l->ready, -1);
            return 0;
        }
    } else
        l->hot++;
    return 1;
}
static inline int spurs_ordered_submit(spurs_ordered_lane *l, int (*run)(void *), void *arg,
                                       volatile long *permit) {
    if (!l || !run || !permit || l->busy)
        return 0;
    if (!l->thread) {
        l->event = CreateEventW(NULL, FALSE, FALSE, NULL);
        if (!l->event)
            return 0;
        l->thread = CreateThread(NULL, 1u << 20, spurs_ordered_main, l, 0, NULL);
        if (!l->thread) {
            CloseHandle(l->event);
            l->event = NULL;
            return 0;
        }
    }
    l->run = run;
    l->arg = arg;
    l->permit = permit;
    __atomic_store_n(permit, 0, __ATOMIC_RELAXED);
    l->done = 0;
    l->busy = 1;
    if (!spurs_ordered_wake(l)) {
        l->busy = 0;
        return 0;
    }
    return 1;
}
static inline unsigned spurs_ordered_finish(spurs_ordered_lane *lanes, unsigned n) {
    if (!n)
        return 0;
    for (unsigned i = 0; i < n; i++)
        lanes[i].next = i + 1 < n ? lanes + i + 1 : NULL;
    __atomic_store_n(lanes->permit, 1, __ATOMIC_RELEASE);
    unsigned spins = 0;
    while (!__atomic_load_n(&lanes[n - 1].done, __ATOMIC_ACQUIRE))
        spurs_ordered_pause(&spins);
    unsigned count = 0;
    for (unsigned i = 0; i < n; i++) {
        count += lanes[i].success;
        lanes[i].busy = 0;
    }
    return count;
}
static inline int spurs_ordered_close(spurs_ordered_lane *l) {
    if (l->busy)
        return 0;
    if (!l->thread)
        return 1;
    l->run = NULL;
    if (!spurs_ordered_wake(l) || WaitForSingleObject(l->thread, INFINITE) != WAIT_OBJECT_0)
        return 0;
    CloseHandle(l->thread);
    CloseHandle(l->event);
    *l = (spurs_ordered_lane){0};
    return 1;
}
