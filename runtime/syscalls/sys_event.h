/*
 * ps3recomp - Event queue and event flag syscalls
 */

#ifndef SYS_EVENT_H
#define SYS_EVENT_H

#include "lv2_syscall_table.h"
#include "../ppu/ppu_context.h"
#include "../../include/ps3emu/ps3types.h"
#include "../../include/ps3emu/error_codes.h"

#include <stdint.h>

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
#else
  #include <pthread.h>
  #include <time.h>
  #include <errno.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------------------
 * Event structure
 * -----------------------------------------------------------------------*/
typedef struct sys_event_t {
    uint64_t source;
    uint64_t data1;
    uint64_t data2;
    uint64_t data3;
} sys_event_t;

/* ---------------------------------------------------------------------------
 * Event Queues
 * -----------------------------------------------------------------------*/
#define SYS_EVENT_QUEUE_MAX       128
#define SYS_EVENT_QUEUE_BUF_MAX   127   /* max events in queue buffer */

/* Queue types */
#define SYS_PPU_QUEUE   1
#define SYS_SPU_QUEUE   2

typedef struct sys_event_queue_info {
    int      active;
    uint32_t protocol;
    int32_t  type;
    char     name[8];
    uint64_t key;

    /* Circular buffer */
    sys_event_t  buffer[SYS_EVENT_QUEUE_BUF_MAX];
    int          capacity;
    int          head;
    int          tail;
    int          count;

    /* Set when the thing that feeds this queue is gone (SPURS finalize), so a
     * receive can no longer possibly be satisfied. Blocked receivers are woken
     * and return CELL_ECANCELED instead of waiting for an event that can never
     * arrive; later receives fail the same way rather than re-blocking. */
    int          cancelled;

    /* Receivers currently inside sys_event_queue_receive's locked section (under
     * `lock`). sys_event_queue_destroy needs it: lv2 answers EBUSY to a plain
     * destroy while receivers wait, and a FORCE destroy wakes them with
     * ECANCELED and has to let them leave before the slot can be reused. */
    int          waiters;

#ifdef _WIN32
    CRITICAL_SECTION lock;
    CONDITION_VARIABLE not_empty;
#else
    pthread_mutex_t lock;
    pthread_cond_t  not_empty;
#endif

} sys_event_queue_info;

/* sys_event_queue_destroy's mode argument. */
#define SYS_EVENT_QUEUE_DESTROY_FORCE  1

extern sys_event_queue_info g_sys_event_queues[SYS_EVENT_QUEUE_MAX];

/* ---------------------------------------------------------------------------
 * Event Ports
 * -----------------------------------------------------------------------*/
#define SYS_EVENT_PORT_MAX  256

#define SYS_EVENT_PORT_LOCAL  1

typedef struct sys_event_port_info {
    int      active;
    int32_t  type;
    uint64_t name;
    int32_t  connected_queue;  /* queue index+1, 0 = not connected */
} sys_event_port_info;

extern sys_event_port_info g_sys_event_ports[SYS_EVENT_PORT_MAX];

/* ---------------------------------------------------------------------------
 * Event Flags
 * -----------------------------------------------------------------------*/
#define SYS_EVENT_FLAG_MAX  256

/* Wait modes */
#define SYS_EVENT_FLAG_WAIT_AND        0x01
#define SYS_EVENT_FLAG_WAIT_OR         0x02
#define SYS_EVENT_FLAG_WAIT_CLEAR      0x10
#define SYS_EVENT_FLAG_WAIT_CLEAR_ALL  0x20

typedef struct sys_event_flag_info {
    int      active;
    uint32_t protocol;
    uint32_t type;       /* single / multi waiter */
    char     name[8];
    uint64_t pattern;    /* 64-bit flag word */

#ifdef _WIN32
    CRITICAL_SECTION lock;
    CONDITION_VARIABLE cv;
#else
    pthread_mutex_t lock;
    pthread_cond_t  cv;
#endif

} sys_event_flag_info;

extern sys_event_flag_info g_sys_event_flags[SYS_EVENT_FLAG_MAX];

/* ---------------------------------------------------------------------------
 * Syscall handlers - Event Queues
 * -----------------------------------------------------------------------*/
int64_t sys_event_queue_create(ppu_context* ctx);
int64_t sys_event_queue_destroy(ppu_context* ctx);
int64_t sys_event_queue_receive(ppu_context* ctx);
int64_t sys_event_queue_tryreceive(ppu_context* ctx);
int64_t sys_event_queue_drain(ppu_context* ctx);

/* Event Ports */
int64_t sys_event_port_create(ppu_context* ctx);
int64_t sys_event_port_destroy(ppu_context* ctx);
int64_t sys_event_port_connect_local(ppu_context* ctx);
int64_t sys_event_port_disconnect(ppu_context* ctx);
int64_t sys_event_port_send(ppu_context* ctx);

/* Host adapters for runtime-owned Taskset2 flags. */
int64_t sys_event_flag_create_host(uint32_t id_out, uint64_t initial);
int64_t sys_event_flag_destroy_host(uint32_t id);
int64_t sys_event_flag_set_host(uint32_t id, uint64_t bits);
int64_t sys_event_flag_clear_host(uint32_t id, uint64_t mask);

/* Event Flags */
int64_t sys_event_flag_create(ppu_context* ctx);
int64_t sys_event_flag_destroy(ppu_context* ctx);
int64_t sys_event_flag_wait(ppu_context* ctx);
int64_t sys_event_flag_trywait(ppu_context* ctx);
int64_t sys_event_flag_set(ppu_context* ctx);
int64_t sys_event_flag_clear(ppu_context* ctx);
int64_t sys_event_flag_get(ppu_context* ctx);

/* Registration */
void sys_event_init(lv2_syscall_table* tbl);

/* Public helper for non-syscall callers (e.g. SPU group/thread bridges
 * that need to notify PPU code of completion). Pushes an event into
 * the queue identified by queue_id. Returns 0 on success, -1 if the
 * queue is unknown/inactive or full. */
int sys_event_queue_push_by_id(uint32_t queue_id,
                               uint64_t source, uint64_t data1,
                               uint64_t data2,  uint64_t data3);

/* Resolve an event queue by its ipc_key; returns queue_id (1-based) or 0. */
uint32_t sys_event_find_queue_by_key(uint64_t key);

/* The periodic timer's send: pushes {source, data1, data2, *next_expire} and
 * advances *next_expire by period_usec, unless the queue is gone (returns 0,
 * *next_expire untouched). */
int sys_event_queue_push_periodic_by_id(uint32_t queue_id, uint64_t source,
                                        uint64_t data1, uint64_t data2,
                                        uint64_t* next_expire, uint64_t period_usec);

/* Create a queue without a guest context (for HLE libs that must hand the
 * game a queue id, e.g. cellAudioCreateNotifyEventQueue). 0 = table full. */
uint32_t sys_event_queue_create_direct(uint64_t key, int32_t size);

/* Mark a queue as having no producer left and release anyone blocked on it.
 * Used by cellSpursFinalize: after it, no job completion can ever arrive, and
 * a worker parked on the completion queue with an infinite timeout would never
 * wake to notice the shutdown its owner is waiting on. */
void sys_event_queue_cancel_by_id(uint32_t queue_id);

/* Undo the above when a producer attaches again. */
void sys_event_queue_uncancel_by_id(uint32_t queue_id);

/* Persistent HLE bindings identify one queue incarnation. Zero means absent;
 * the qualified operations never act on a replacement with the same ID.
 * push returns CELL_OK, CELL_EBUSY (full), or CELL_ENOTCONN (gone). */
uint64_t sys_event_queue_generation(uint32_t queue_id);
uint32_t sys_event_queue_push_generation(uint32_t id, uint64_t generation,
    uint64_t source, uint64_t data1, uint64_t data2, uint64_t data3);
void sys_event_queue_cancel_generation(uint32_t id, uint64_t generation);
void sys_event_queue_uncancel_generation(uint32_t id, uint64_t generation);

#ifdef __cplusplus
}
#endif

#endif /* SYS_EVENT_H */
