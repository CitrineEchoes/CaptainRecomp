// Kernel object types shared by kernel.c and the IPC/service layer.
#pragma once
#include <setjmp.h>

#include "rt.h"

#define STACK_BASE 0x7200000000ull
#define STACK_SIZE 0x0040000000ull

typedef enum { KOBJ_THREAD = 1, KOBJ_EVENT, KOBJ_SESSION, KOBJ_SHMEM, KOBJ_TMEM } KType;
typedef enum { WAIT_NONE = 0, WAIT_MUTEX, WAIT_CONDVAR, WAIT_ARBITER } WaitKind;

typedef struct KObject {
    KType type;
    int refs;
    bool signaled;
} KObject;

typedef KObject KEvent;

struct KThread {
    KObject obj;  // signaled when the thread exits
    Cpu cpu;
    pthread_t host;
    void *win_handle;      // (Windows: the host thread's handle when started with a reserved stack - kernel.c thread_start)
    uint64_t entry, tlr, id;
    uint32_t handle;
    int prio, core;
    bool cancel, in_sync_wait;
    // wait state (protected by g_klock)
    WaitKind wait_kind;
    uint64_t wait_addr, wait_mutex;
    uint32_t wait_tag, wait_result;
    KThread *wnext;
    KThread *snext;        // in WaitSynchronization (g_syncwaiters)
    pthread_cond_t cond;   // each thread sleeps on its own condition; wakers signal it directly
    // in-place reboot (kernel_stop_threads): thread_main's setjmp point, where the thread unwinds to and ends
    jmp_buf unwind;
    bool started, finished, joined;  // (joined: its host thread collected - kernel.c reap_finished)
    KThread *anext;        // every thread of this boot (g_klock)
    // core gate (kernel.c): the core this thread is pinned to (-1: any core; gate_want: set by SetThreadCoreMask,
    // taken over at the thread's next gate change), whether it holds that core now
    int gate, gate_want;
    bool gate_held, gate_queued;
    int ungated;           // (kernel_ungated_begin / _end) running guest code off the gate: no SVC exit takes it back
    uint64_t gate_ticket;
    KThread *gnext;        // the gate's waiters
};

typedef struct KSharedMem {
    KObject obj;
    uint64_t size, guest_addr;  // guest_addr: where the guest mapped it (0 if not mapped)
    void (*on_map)(struct KSharedMem *s);  // HLE owner fills initial contents
    void *owner;
} KSharedMem;

KSharedMem *kernel_create_shared_memory(uint64_t size, void (*on_map)(KSharedMem *), uint32_t *handle);

typedef struct {
    KObject obj;
    uint64_t addr, size;
} KTransferMem;

extern pthread_mutex_t g_klock;
extern KThread *g_waitlist;

// Reboot, step 1 (runtime/main.c teardown calls it with a function that keeps the window responsive; then kernel_reset,
// then guest memory is wiped): every guest thread unwinds and is joined. No hooks: nothing in the runtime needs one.
void kernel_stop_threads(void (*idle)(void));

KObject *handle_get(uint32_t h);
uint32_t kernel_new_handle(KObject *o);
void kernel_signal(KObject *o);  // caller holds g_klock
// The memory map's answer for an address: its region's type (0 free, 3 code, 4 a module's data, 0x10 the runtime's own:
// runtime/kernel.c's regions).
uint32_t kernel_query_type(uint64_t addr);
KEvent *kernel_create_event_pair(uint32_t *writable, uint32_t *readable);
KThread *kernel_current_thread(void);
void kernel_dump_threads(void);  // every thread's wait state and guest call chain into the log
uint64_t kernel_heap_size(void);  // bytes from HEAP_BASE set by SetHeapSize
