// A small Horizon kernel: handles, threads, synchronization, memory, and the SVC dispatcher.
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __linux__
#include <sys/prctl.h>  // (thread names)
#endif
#include <unistd.h>

#include "hle.h"
#include "kernel.h"

// ------------------------------------------------------------------ results
#undef R_OK
#define R_OK 0
#define R_TIMEOUT 0xEA01
#define R_CANCELLED 0xEC01
#define R_INVALID_HANDLE 0xE401
#define R_INVALID_STATE 0xFA01
#define R_INVALID_ADDRESS 0xCC01
#define R_NOT_FOUND 0xF201
#define R_INVALID_ENUM 0xF001
#define R_OUT_OF_RESOURCE 0xD001

#define PSEUDO_THREAD 0xFFFF8000u
#define PSEUDO_PROCESS 0xFFFF8001u
#define WAITERS_BIT 0x40000000u

pthread_mutex_t g_klock = PTHREAD_MUTEX_INITIALIZER;
static __thread KThread *t_cur;
static void gate_enter(KThread *t), gate_leave(KThread *t), gate_sync(KThread *t);
static int gate_for_core(int core);

// ------------------------------------------------------------------ handle table
#define MAX_HANDLES 4096
static KObject *handles[MAX_HANDLES];

static uint32_t handle_alloc(KObject *o) {
    for (int i = 1; i < MAX_HANDLES; i++) {
        if (!handles[i]) {
            handles[i] = o;
            o->refs++;
            return 0x100 + i;
        }
    }
    FATAL("out of handles\n");
}

KObject *handle_get(uint32_t h) {
    if (h == PSEUDO_THREAD) return &t_cur->obj;
    if (h < 0x101 || h >= 0x100 + MAX_HANDLES) return NULL;
    return handles[h - 0x100];
}

uint32_t kernel_new_handle(KObject *o) {
    pthread_mutex_lock(&g_klock);
    uint32_t h = handle_alloc(o);
    pthread_mutex_unlock(&g_klock);
    return h;
}

static void handle_close(uint32_t h) {
    KObject *o = handle_get(h);
    if (!o || h == PSEUDO_THREAD) return;
    handles[h - 0x100] = NULL;
    o->refs--;
}

// Threads blocked in WaitSynchronization; object signals wake only these (caller holds g_klock).
static KThread *g_syncwaiters;

static void wake(KThread *t) { pthread_cond_signal(&t->cond); }

void kernel_signal(KObject *o) {
    // caller holds g_klock
    o->signaled = true;
    for (KThread *t = g_syncwaiters; t; t = t->snext) wake(t);
}

// ------------------------------------------------------------------ time

uint64_t rt_ticks(void) {
    // 19.2 MHz system tick
    uint64_t ns = plat_now_ns();
    static double scale = -1;
    if (scale < 0) scale = getenv("CTOAD_TICK_SCALE") ? atof(getenv("CTOAD_TICK_SCALE")) : 1.0;
    if (scale != 1.0) ns = (uint64_t)(ns * scale);
    return (uint64_t)((__uint128_t)ns * 192 / 10000);
}

static void deadline(struct timespec *ts, int64_t timeout_ns) {
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += timeout_ns / 1000000000;
    ts->tv_nsec += timeout_ns % 1000000000;
    if (ts->tv_nsec >= 1000000000) { ts->tv_sec++; ts->tv_nsec -= 1000000000; }
}

// Sleep on the current thread's condition. Returns false on timeout. Caller holds g_klock.
static pthread_cond_t g_nothread_cond = PTHREAD_COND_INITIALIZER;
// Time this thread spent blocked in the kernel (waits, sleeps): idle, not work. Frame pacing (exec.c vk_pace_frame)
// takes the presenting thread's: a frame's busy time is its period minus this.
__thread uint64_t g_blocked_ns;

static bool kwait(int64_t timeout_ns, const struct timespec *ts) {
    pthread_cond_t *cv = t_cur ? &t_cur->cond : &g_nothread_cond;
    gate_leave(t_cur);  // (the core's other threads run meanwhile; it's taken back on the way to guest code)
    uint64_t t0 = plat_now_ns();
    bool r = true;
    if (timeout_ns < 0) pthread_cond_wait(cv, &g_klock);
    else r = pthread_cond_timedwait(cv, &g_klock, ts) == 0;
    g_blocked_ns += plat_now_ns() - t0;
    return r;
}

// ------------------------------------------------------------------ memory map
typedef struct { uint64_t addr, size; uint32_t type, perm; } Region;
static Region regions[1024];
static int nregions;
static uint64_t heap_size;
static uint64_t tls_next = TLS_BASE;
uint64_t kernel_heap_size(void) { return heap_size; }  // bytes from HEAP_BASE set by SetHeapSize
// Writable guest data regions (heap, mapped/physical memory, module .data): for debug/runtime memory scans.
int kernel_data_regions(uint64_t *addr, uint64_t *size, int max) {
    int n = 0;
    for (int i = 0; i < nregions && n < max; i++)
        if ((regions[i].perm & 2) && regions[i].type != 0xB && regions[i].type != 0xC) {
            addr[n] = regions[i].addr; size[n] = regions[i].size; n++;
        }
    return n;
}

static void region_insert(uint64_t addr, uint64_t size, uint32_t type, uint32_t perm, bool commit) {
    if (nregions == 1024) FATAL("too many regions\n");
    if (commit) plat_commit(addr, size);  // back it before the OS writes there (Windows: file reads into the heap)
    int i = nregions++;
    while (i > 0 && regions[i - 1].addr > addr) { regions[i] = regions[i - 1]; i--; }
    regions[i] = (Region){addr, size, type, perm};
}
static void region_add(uint64_t addr, uint64_t size, uint32_t type, uint32_t perm) { region_insert(addr, size, type, perm, true); }

static void region_remove(uint64_t addr) {
    for (int i = 0; i < nregions; i++) {
        if (regions[i].addr == addr) {
            memmove(&regions[i], &regions[i + 1], (nregions - i - 1) * sizeof(Region));
            nregions--;
            return;
        }
    }
}

// Only the reserved guest window [GUEST_LO, GUEST_HI) can hold guest memory: the address space around it is reported
// inaccessible (type 0x10), not free. Reported free, the SDK's random pick for a mapping could land outside the window
// (seen once: the hid shared memory at 0x7af5cdf400) - on host memory, or on nothing (a crash at start-up).
// That is the whole gap below the window too, on macOS most of it: macOS keeps 0xFC0000000-0x7000000000 for itself.
// Nothing of it is ever reported usable.
static void query_memory(uint64_t addr, uint64_t out) {
    uint64_t prev_end = GUEST_LO;
    uint64_t info[5] = {0};  // addr, size, type|attr<<32, perm|ipc<<32, device|pad<<32
    static int old = -1;  // (CTOAD_QUERY_OLD=1: as before - everything outside the window free; for A/B tests)
    if (old < 0) old = ENV("CTOAD_QUERY_OLD") != NULL;
    if (old) prev_end = 0;
    else if (addr < GUEST_LO || addr >= GUEST_HI) {
        info[0] = addr < GUEST_LO ? 0 : GUEST_HI;
        info[1] = addr < GUEST_LO ? GUEST_LO : (1ull << 39) - GUEST_HI;
        info[2] = 0x10;
        memcpy((void *)out, info, 0x28);
        return;
    }
    for (int i = 0; i < nregions; i++) {
        Region *r = &regions[i];
        if (addr >= r->addr && addr < r->addr + r->size) {
            info[0] = r->addr;
            info[1] = r->size;
            info[2] = r->type;
            info[3] = r->perm;
            memcpy((void *)out, info, 0x28);
            return;
        }
        if (addr < r->addr) {
            info[0] = prev_end;
            info[1] = r->addr - prev_end;
            memcpy((void *)out, info, 0x28);
            return;
        }
        prev_end = r->addr + r->size;
    }
    info[0] = prev_end;
    info[1] = (old ? 1ull << 39 : GUEST_HI) - prev_end;
    memcpy((void *)out, info, 0x28);
}

uint32_t kernel_query_type(uint64_t addr) {
    uint64_t info[5];
    query_memory(addr, (uint64_t)(uintptr_t)info);
    return (uint32_t)info[2];
}

// A mapping the guest asks for must be inside the window (see query_memory); logged, so a report shows it if not
static void check_map(const char *what, uint64_t addr, uint64_t size) {
    if ((addr < HLE_HEAP + HLE_HEAP_SIZE && addr + size > HLE_HEAP) || (addr < HLE_BASE + HLE_SIZE && addr + size > HLE_BASE))
        LOG("[kernel] %s at %llx+%llx: on the runtime's own memory (HLE heap %llx-%llx or calls %llx-%llx)\n", what,
            (unsigned long long)addr, (unsigned long long)size, (unsigned long long)HLE_HEAP,
            (unsigned long long)(HLE_HEAP + HLE_HEAP_SIZE), (unsigned long long)HLE_BASE, (unsigned long long)(HLE_BASE + HLE_SIZE));
    if (addr >= GUEST_LO && addr + size <= GUEST_HI) return;
    LOG("[kernel] %s at %llx+%llx: outside the guest window %llx-%llx\n", what, (unsigned long long)addr,
        (unsigned long long)size, (unsigned long long)GUEST_LO, (unsigned long long)GUEST_HI);
}

// ------------------------------------------------------------------ threads
static uint64_t next_thread_id = 0x50;

// ------------------------------------------------------------------ in-place reboot
// Recompiled guest code can't be killed from outside, so a reboot (runtime/main.c) sets g_rt_unwind, wakes every
// waiting thread, and each guest thread longjmps back to thread_main at its next safe point: rt_svc (entry and
// exit), an HLE call (runtime/dispatch.c), or a kernel wait (which returns early while g_rt_unwind is set). The
// frames dropped are recompiled code (its state lives in guest memory, which is wiped next) and HLE functions;
// none of those hold a host lock across a call into the guest, so nothing stays locked. svcExitThread ends a
// thread the same way.
volatile int g_rt_unwind;
static KThread *g_threads;  // every thread of this boot (g_klock)

// Host waits that only end when their service asked (a blocking host call: bsd.c's sockets): registered by the service
// before use, run as unwinding starts (see rt_unwind_hook, rt.h). kernel.c doesn't know the services.
#define MAX_UNWIND_HOOKS 4
static void (*unwind_hooks[MAX_UNWIND_HOOKS])(void);
static int n_unwind_hooks;

void rt_unwind_hook(void (*fn)(void)) {
    if (!fn) return;
    for (int i = 0; i < n_unwind_hooks; i++)
        if (unwind_hooks[i] == fn) return;
    if (n_unwind_hooks < MAX_UNWIND_HOOKS) unwind_hooks[n_unwind_hooks++] = fn;
}

// Reboot's first step: the guest threads are told to stop, and the host waits that would otherwise sit in the host
// kernel until data comes end now. (A thread that reaches such a call after this is not left there: bsd_handler runs
// bsd_reboot_stop as its first act while g_rt_unwind is set, bsd.c.)
static void unwind_start(void) {
    g_rt_unwind = 1;
    for (int i = 0; i < n_unwind_hooks; i++) unwind_hooks[i]();
}

void rt_unwind_point(void) {
    if (__builtin_expect(g_rt_unwind, 0) && t_cur) longjmp(t_cur->unwind, 1);
}

static KThread *g_main_kthread;  // (the game's main thread: the sampler's CTOAD_SAMPLE_THREAD=main)
// The game's time-critical threads - Switch priority 30 or higher (a lower number): its sound threads at 28 - one step
// above normal on the host too. All of the game's threads ran at the host's normal priority, so on a CPU with few
// threads the loading threads of a kingdom trip (7 of them, priority 43-48) and the renderer's took the sound thread's
// turns and the music cut out (#209). Only raised - the loaders stay normal: one starved below normal while holding a
// core's gate would hold up the main thread. CTOAD_GUEST_PRIO_HIGH=<n>: up to that priority (0: none raised).
static bool guest_prio_high(int prio) {
    static int limit = -2;
    if (limit == -2) limit = ENV("CTOAD_GUEST_PRIO_HIGH") ? atoi(ENV("CTOAD_GUEST_PRIO_HIGH")) : 30;
    return limit > 0 && prio <= limit;
}

static void *thread_main(void *arg) {
    KThread *t = arg;
    t_cur = t;
#ifdef __linux__  // (the guest thread: its id, core and priority - /proc/<pid>/task/*/comm)
    { char tn[16]; snprintf(tn, sizeof tn, "g%llu c%d p%d", (unsigned long long)t->id, t->gate, t->prio); prctl(PR_SET_NAME, tn); }
#endif
    crash_handler_install();
    if (guest_prio_high(t->prio)) plat_thread_guest_priority(true);
    if (t == g_main_kthread) { extern void sampler_main_thread(void); sampler_main_thread(); }
    rt_set_fpcr(0);
    if (!setjmp(t->unwind)) {
        gate_enter(t);
        guest_call(&t->cpu, t->entry);
    }
    gate_leave(t);
    pthread_mutex_lock(&g_klock);
    t->finished = true;
    // (not joined or detached here: freeing a finished thread's stack - joining it, or detaching it - made the game's
    // loads overflow its 512 KB scene heap ("sead halt") in a kingdom tour, 2026-11-16: something still reads a finished
    // thread's stack. Its mapping stays until a reboot, as before; the crash handler's own 1 MB stack is freed
    // (platform/linux.c).)
    kernel_signal(&t->obj);
    pthread_mutex_unlock(&g_klock);
    t_cur = NULL;
    return NULL;
}

static KThread *thread_new(uint64_t entry, uint64_t arg, uint64_t stack_top, int prio, int core) {
    KThread *t = calloc(1, sizeof *t);
    pthread_cond_init(&t->cond, NULL);
    t->obj.type = KOBJ_THREAD;
    t->entry = entry;
    t->prio = prio;
    t->core = core < 0 ? 0 : core;
    t->gate = t->gate_want = gate_for_core(core);
    t->id = next_thread_id++;
    t->cpu.x[0] = arg;
    t->cpu.sp = stack_top & ~15ull;
    t->cpu.excl_addr = ~0ull;
    t->tlr = tls_next;
    tls_next += 0x200;
    t->cpu.tpidrro = t->tlr;
    t->cpu.thread = t;
    pthread_mutex_lock(&g_klock);
    t->anext = g_threads;
    g_threads = t;
    pthread_mutex_unlock(&g_klock);
    return t;
}

static void thread_start(KThread *t) {
    const uint64_t stack = 256ull << 20;  // guest recursion runs on the host stack
    t->started = true;
#ifdef _WIN32
    // Windows: the stack reserved, committed as it is used (platform/windows.c plat_thread_start_reserved); pthreads
    // committed all 256 MB of each. CTOAD_THREAD_STACK_COMMIT=1: as before.
    static int commit = -1;
    if (commit < 0) commit = ENV("CTOAD_THREAD_STACK_COMMIT") && atoi(ENV("CTOAD_THREAD_STACK_COMMIT"));
    extern void *plat_thread_start_reserved(void *(*fn)(void *), void *arg, uint64_t stack);
    if (!commit && (t->win_handle = plat_thread_start_reserved(thread_main, t, stack))) return;
#endif
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack);
    pthread_create(&t->host, &attr, thread_main, t);
    pthread_attr_destroy(&attr);
}

KThread *kernel_create_main_thread(uint64_t entry, uint64_t stack_size, int prio) {
    uint64_t stack = STACK_BASE + STACK_SIZE - ((stack_size + 0xFFFF) & ~0xFFFFull);
    region_add(stack, stack_size, 0xB, 3);
    KThread *t = thread_new(entry, 0, stack + stack_size, prio, 0);
    t->handle = kernel_new_handle(&t->obj);
    return t;
}

void kernel_run_main(KThread *t, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3) {
    t->cpu.x[0] = x0; t->cpu.x[1] = x1; t->cpu.x[2] = x2; t->cpu.x[3] = x3;
    g_main_kthread = t;
    thread_start(t);  // the host main thread goes on to run the window event loop
}

// ------------------------------------------------------------------ core gates
// On the Switch a core runs one thread at a time: the highest-priority ready one, the others only while it waits.
// Games rely on that - e.g. a scene deleted on a helper thread of the main thread's core with a lower priority, whose
// audio finalize then never runs during the main thread's audio update; side by side here they raced (a null bus
// send, a crash at a scene change), as sead heaps without a lock did. So a thread pinned to one core (affinity mask, or the
// process's core 0 by default) holds that core's gate while it runs guest code. It hands it on when it waits in
// the kernel (kwait, sleep, IPC) or in host code (kernel_block_begin: vsync, GPU) and takes it back on returning
// to guest code (SVC exit, HLE return). A higher-priority thread waiting for the gate gets it at the holder's next
// function entry (g_fnprof bit 1, fnprof.c) or SVC. Equal priorities take turns at waits and yields only, as there.
// Safety valve: a thread that waited GATE_GIVE_UP_MS runs without the gate this time (logged; a holder stuck in a
// host wait that doesn't hand the core on). CTOAD_CORE_GATES=0: no gates (every thread side by side).
#define GATE_CORES 4
#define GATE_GIVE_UP_MS 250
typedef struct {
    pthread_mutex_t m;
    pthread_cond_t cv;
    KThread *owner, *waiters;
    uint64_t ticket;
    bool preempt;  // a waiter with a higher priority than the owner
} Gate;
static Gate g_gates[GATE_CORES];
static int g_gates_on = -1;
extern volatile int g_fnprof;  // (fnprof.c: bit 0 profiling, bit 1 a pending preemption)

static bool gates_on(void) {
    if (g_gates_on < 0) {
        const char *e = getenv("CTOAD_CORE_GATES");
        g_gates_on = !e || atoi(e) != 0;
        for (int i = 0; i < GATE_CORES; i++) { pthread_mutex_init(&g_gates[i].m, NULL); pthread_cond_init(&g_gates[i].cv, NULL); }
    }
    return g_gates_on;
}

// The core a new thread is pinned to: CreateThread's core, -2 = the process's ideal core (0); -1 = any.
static int gate_for_core(int core) { return core == -1 ? -1 : core < 0 ? 0 : core < GATE_CORES ? core : -1; }

// (gate mutex held) the waiter that gets the gate next: highest priority (lowest number), then the earliest
static KThread *gate_best(Gate *g) {
    KThread *best = NULL;
    for (KThread *w = g->waiters; w; w = w->gnext)
        if (!best || w->prio < best->prio || (w->prio == best->prio && w->gate_ticket < best->gate_ticket)) best = w;
    return best;
}

static void gate_update_preempt(Gate *g) {  // (gate mutex held)
    KThread *b = gate_best(g);
    g->preempt = g->owner && b && b->prio < g->owner->prio;
    bool any = false;
    for (int i = 0; i < GATE_CORES; i++) any |= g_gates[i].preempt;
    if (any) __atomic_or_fetch(&g_fnprof, 2, __ATOMIC_RELAXED);
    else __atomic_and_fetch(&g_fnprof, ~2, __ATOMIC_RELAXED);
}

static void gate_leave(KThread *t) {
    if (!t || !t->gate_held) return;
    Gate *g = &g_gates[t->gate];
    pthread_mutex_lock(&g->m);
    t->gate_held = false;
    if (g->owner == t) g->owner = NULL;
    gate_update_preempt(g);
    pthread_cond_broadcast(&g->cv);
    pthread_mutex_unlock(&g->m);
}

static void gate_enter(KThread *t) {
    if (!t || t->gate_held || t->ungated > 0 || !gates_on()) return;
    if (t->gate_want != t->gate) t->gate = t->gate_want;  // (SetThreadCoreMask since: the new core from now on)
    if (t->gate < 0) return;
    Gate *g = &g_gates[t->gate];
    pthread_mutex_lock(&g->m);
    t->gate_ticket = ++g->ticket;
    t->gnext = g->waiters;
    g->waiters = t;
    t->gate_queued = true;
    uint64_t t0 = plat_now_ns();
    bool give_up = false;
    uint64_t holder = 0;  // (CTOAD_LOG_GATE_MS) who held the gate while this one waited
    int holder_prio = -1;
    // (and every holder seen, with about how long - the time from one look at the gate to the next)
    struct { uint64_t id; int prio; uint64_t ns; } held[4] = {{0}};
    int nheld = 0;
    uint64_t look = t0;
    while (g->owner || gate_best(g) != t) {
        if (g->owner) holder = g->owner->id, holder_prio = g->owner->prio;
        {
            uint64_t now = plat_now_ns();
            if (g->owner) {
                int k = 0;
                while (k < nheld && held[k].id != g->owner->id) k++;
                if (k == nheld && nheld < 4) { held[nheld].id = g->owner->id, held[nheld].prio = g->owner->prio, held[nheld].ns = 0; nheld++; }
                if (k < nheld) held[k].ns += now - look;
            }
            look = now;
        }
        gate_update_preempt(g);
        struct timespec ts;
        deadline(&ts, 2000000);
        pthread_cond_timedwait(&g->cv, &g->m, &ts);
        if (g_rt_unwind) { give_up = true; break; }
        if (plat_now_ns() - t0 > GATE_GIVE_UP_MS * 1000000ull) {
            static _Atomic int nlog;
            if (nlog++ < 20) {
                LOG("[kernel] core gate %d: thread %llu (prio %d) waited %d ms, held by thread %llu (prio %d): runs beside it\n",
                    t->gate, (unsigned long long)t->id, t->prio, GATE_GIVE_UP_MS, g->owner ? (unsigned long long)g->owner->id : 0ull,
                    g->owner ? g->owner->prio : -1);
                if (g->owner && t->prio < g->owner->prio) rt_print_guest_chain(&g->owner->cpu);  // (a host wait keeping the core?)
            }
            give_up = true;
            break;
        }
    }
    for (KThread **p = &g->waiters; *p; p = &(*p)->gnext)
        if (*p == t) { *p = t->gnext; break; }
    t->gate_queued = false;
    if (!give_up) { g->owner = t; t->gate_held = true; }
    gate_update_preempt(g);
    pthread_mutex_unlock(&g->m);
    uint64_t waited = plat_now_ns() - t0;
    g_blocked_ns += waited;
    // CTOAD_LOG_GATE_MS=<ms>: waits for a core longer than that (a game thread kept from running: stutters)
    static double log_ms = -2;
    if (log_ms == -2) log_ms = getenv("CTOAD_LOG_GATE_MS") ? atof(getenv("CTOAD_LOG_GATE_MS")) : -1;
    if (log_ms >= 0 && waited / 1e6 >= log_ms) {
        extern uint64_t renderer_present_count(void);
        char who[160] = "";
        for (int k = 0, n = 0; k < nheld && n < (int)sizeof who; k++)
            n += snprintf(who + n, sizeof who - n, " %llu(p%d) %.1fms", (unsigned long long)held[k].id, held[k].prio, held[k].ns / 1e6);
        LOG("[gate] core %d: thread %llu (prio %d) waited %.1f ms for thread %llu (prio %d), frame %llu; held by:%s\n", t->gate,
            (unsigned long long)t->id, t->prio, waited / 1e6, (unsigned long long)holder, holder_prio,
            (unsigned long long)renderer_present_count(), who);
    }
}

// Back to guest code: hold the gate again (a new core from SetThreadCoreMask: hand the old one on first)
static void gate_sync(KThread *t) {
    if (!t) return;
    if (t->gate_held && t->gate_want != t->gate) gate_leave(t);
    gate_enter(t);
}

void kernel_block_begin(void) { gate_leave(t_cur); }
void kernel_ungated_begin(void) {
    if (!t_cur) return;
    t_cur->ungated++;
    gate_leave(t_cur);
}
void kernel_ungated_end(void) {
    if (!t_cur || t_cur->ungated <= 0) return;
    if (--t_cur->ungated == 0) gate_sync(t_cur);
}
void kernel_gate_reenter(void) { gate_sync(t_cur); }

// A function entry or SVC while some gate has a higher-priority waiter: if that's this thread's gate, step aside
void kernel_preempt_point(void) {
    KThread *t = t_cur;
    if (!t || !t->gate_held) return;
    Gate *g = &g_gates[t->gate];
    if (!__atomic_load_n(&g->preempt, __ATOMIC_RELAXED)) return;
    gate_leave(t);
    gate_enter(t);  // (the higher-priority waiter goes first)
}

uint32_t kernel_current_thread_handle(void) { return t_cur ? t_cur->handle : 0; }
Cpu *kernel_current_cpu(void) { return t_cur ? &t_cur->cpu : NULL; }
KThread *kernel_current_thread(void) { return t_cur; }

// ------------------------------------------------------------------ mutex / condvar (Horizon semantics)
// Mutex word: owner handle | WAITERS_BIT. Waiting threads sleep on the global cond and are handed ownership.

static uint32_t *u32p(uint64_t a) { return (uint32_t *)(uintptr_t)a; }

// Try to take mutex `m` for `tag`, or mark it contended. Returns true if acquired. Uses CAS so a
// concurrent user-space unlock (owner storing 0) is never overwritten.
static bool mutex_acquire_or_mark(uint64_t m, uint32_t tag) {
    for (;;) {
        uint32_t v = __atomic_load_n(u32p(m), __ATOMIC_SEQ_CST);
        if (v == 0) {
            if (__atomic_compare_exchange_n(u32p(m), &v, tag, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return true;
        } else {
            if ((v & WAITERS_BIT) ||
                __atomic_compare_exchange_n(u32p(m), &v, v | WAITERS_BIT, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                return false;
        }
    }
}

// Pick a thread waiting on mutex `addr` and give it ownership. Caller holds g_klock.
static void mutex_release(uint64_t addr) {
    KThread *next = NULL;
    int count = 0;
    for (KThread *t = g_waitlist; t; t = t->wnext) {
        if (t->wait_kind == WAIT_MUTEX && t->wait_addr == addr) {
            if (!next || t->prio < next->prio) next = t;
            count++;
        }
    }
    if (!next) {
        __atomic_store_n(u32p(addr), 0, __ATOMIC_SEQ_CST);
        return;
    }
    __atomic_store_n(u32p(addr), next->handle | (count > 1 ? WAITERS_BIT : 0), __ATOMIC_SEQ_CST);
    next->wait_kind = WAIT_NONE;
    next->wait_result = R_OK;
    wake(next);
}

KThread *g_waitlist;

static void waitlist_add(KThread *t) { t->wnext = g_waitlist; g_waitlist = t; }
static void waitlist_remove(KThread *t) {
    for (KThread **p = &g_waitlist; *p; p = &(*p)->wnext)
        if (*p == t) { *p = t->wnext; return; }
}

// Block until wait_kind is cleared by a waker, timeout, or cancel. Caller holds g_klock.
static uint32_t block_current(int64_t timeout_ns) {
    KThread *t = t_cur;
    struct timespec ts;
    if (timeout_ns >= 0) deadline(&ts, timeout_ns);
    waitlist_add(t);
    while (t->wait_kind != WAIT_NONE) {
        if (g_rt_unwind) {  // reboot: give up the wait (the thread unwinds when its svc returns)
            t->wait_kind = WAIT_NONE;
            t->wait_result = R_CANCELLED;
            break;
        }
        if (t->cancel) {
            t->cancel = false;
            t->wait_kind = WAIT_NONE;
            t->wait_result = R_CANCELLED;
            break;
        }
        if (!kwait(timeout_ns, &ts)) {
            t->wait_kind = WAIT_NONE;
            t->wait_result = R_TIMEOUT;
            break;
        }
    }
    waitlist_remove(t);
    return t->wait_result;
}

static uint32_t svc_arbitrate_lock(uint32_t owner, uint64_t addr, uint32_t tag) {
    pthread_mutex_lock(&g_klock);
    uint32_t v = __atomic_load_n(u32p(addr), __ATOMIC_SEQ_CST);
    if (v != (owner | WAITERS_BIT)) {
        pthread_mutex_unlock(&g_klock);
        return R_OK;
    }
    KThread *t = t_cur;
    t->wait_kind = WAIT_MUTEX;
    t->wait_addr = addr;
    t->wait_tag = tag;
    uint32_t r = block_current(-1);
    pthread_mutex_unlock(&g_klock);
    return r == R_CANCELLED ? R_OK : r;
}

static uint32_t svc_arbitrate_unlock(uint64_t addr) {
    pthread_mutex_lock(&g_klock);
    mutex_release(addr);
    pthread_mutex_unlock(&g_klock);
    return R_OK;
}

static uint32_t svc_wait_process_wide_key(uint64_t mutex, uint64_t key, uint32_t tag, int64_t timeout) {
    pthread_mutex_lock(&g_klock);
    KThread *t = t_cur;
    mutex_release(mutex);
    t->wait_kind = WAIT_CONDVAR;
    t->wait_addr = key;
    t->wait_mutex = mutex;
    t->wait_tag = tag;
    __atomic_store_n(u32p(key), 1, __ATOMIC_SEQ_CST);
    uint32_t r = block_current(timeout);
    if (r != R_OK) {
        // timed out / cancelled: still must reacquire the mutex
        if (!mutex_acquire_or_mark(mutex, tag)) {
            t->wait_kind = WAIT_MUTEX;
            t->wait_addr = mutex;
            block_current(-1);
        }
    }
    pthread_mutex_unlock(&g_klock);
    return r;
}

static void svc_signal_process_wide_key(uint64_t key, int32_t count) {
    pthread_mutex_lock(&g_klock);
    int woken = 0;
    bool any_left = false;
    for (;;) {
        if (count > 0 && woken >= count) break;
        KThread *best = NULL;
        for (KThread *t = g_waitlist; t; t = t->wnext)
            if (t->wait_kind == WAIT_CONDVAR && t->wait_addr == key && (!best || t->prio < best->prio)) best = t;
        if (!best) break;
        woken++;
        // the woken thread must reacquire its mutex
        uint64_t m = best->wait_mutex;
        best->wait_result = R_OK;
        if (mutex_acquire_or_mark(m, best->wait_tag)) {
            best->wait_kind = WAIT_NONE;
            wake(best);
        } else {
            best->wait_kind = WAIT_MUTEX;
            best->wait_addr = m;
        }
    }
    for (KThread *t = g_waitlist; t; t = t->wnext)
        if (t->wait_kind == WAIT_CONDVAR && t->wait_addr == key) any_left = true;
    if (!any_left) __atomic_store_n(u32p(key), 0, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&g_klock);
}

// ------------------------------------------------------------------ address arbiter
enum { ARB_WAIT_LESS = 0, ARB_DEC_WAIT_LESS = 1, ARB_WAIT_EQ = 2 };
enum { ARB_SIGNAL = 0, ARB_SIGNAL_INC_EQ = 1, ARB_SIGNAL_MOD_EQ = 2 };

static uint32_t svc_wait_for_address(uint64_t addr, uint32_t type, int32_t value, int64_t timeout) {
    pthread_mutex_lock(&g_klock);
    int32_t cur = (int32_t)__atomic_load_n(u32p(addr), __ATOMIC_SEQ_CST);
    bool wait;
    if (type == ARB_WAIT_LESS) wait = cur < value;
    else if (type == ARB_DEC_WAIT_LESS) {
        wait = cur < value;
        if (wait) __atomic_store_n(u32p(addr), (uint32_t)(cur - 1), __ATOMIC_SEQ_CST);
    } else if (type == ARB_WAIT_EQ) wait = cur == value;
    else { pthread_mutex_unlock(&g_klock); return R_INVALID_ENUM; }
    if (!wait) { pthread_mutex_unlock(&g_klock); return R_INVALID_STATE; }
    if (timeout == 0) { pthread_mutex_unlock(&g_klock); return R_TIMEOUT; }
    t_cur->wait_kind = WAIT_ARBITER;
    t_cur->wait_addr = addr;
    uint32_t r = block_current(timeout);
    pthread_mutex_unlock(&g_klock);
    return r;
}

static int arbiter_wake(uint64_t addr, int32_t count) {
    int woken = 0;
    for (KThread *t = g_waitlist; t; t = t->wnext) {
        if (count > 0 && woken >= count) break;
        if (t->wait_kind == WAIT_ARBITER && t->wait_addr == addr) {
            t->wait_kind = WAIT_NONE;
            t->wait_result = R_OK;
            wake(t);
            woken++;
        }
    }
    return woken;
}

static uint32_t svc_signal_to_address(uint64_t addr, uint32_t type, int32_t value, int32_t count) {
    pthread_mutex_lock(&g_klock);
    uint32_t r = R_OK;
    int32_t cur = (int32_t)__atomic_load_n(u32p(addr), __ATOMIC_SEQ_CST);
    if (type == ARB_SIGNAL) {
        arbiter_wake(addr, count);
    } else if (type == ARB_SIGNAL_INC_EQ) {
        if (cur != value) r = R_INVALID_STATE;
        else { __atomic_store_n(u32p(addr), (uint32_t)(cur + 1), __ATOMIC_SEQ_CST); arbiter_wake(addr, count); }
    } else if (type == ARB_SIGNAL_MOD_EQ) {
        int waiting = 0;
        for (KThread *t = g_waitlist; t; t = t->wnext)
            if (t->wait_kind == WAIT_ARBITER && t->wait_addr == addr) waiting++;
        int32_t nv;
        if (count <= 0) nv = waiting > 0 ? value - 2 : value + 1;
        else nv = waiting == 0 ? value + 1 : (waiting <= count ? value - 1 : value);
        if (cur != value) r = R_INVALID_STATE;
        else { __atomic_store_n(u32p(addr), (uint32_t)nv, __ATOMIC_SEQ_CST); arbiter_wake(addr, count); }
    } else {
        r = R_INVALID_ENUM;
    }
    pthread_mutex_unlock(&g_klock);
    return r;
}

// ------------------------------------------------------------------ wait synchronization

static uint32_t svc_wait_synchronization(uint64_t handles_ptr, int32_t count, int64_t timeout, int32_t *index) {
    pthread_mutex_lock(&g_klock);
    struct timespec ts;
    if (timeout > 0) deadline(&ts, timeout);
    KThread *t = t_cur;
    uint32_t *hs = (uint32_t *)(uintptr_t)handles_ptr;
    uint32_t r;
    if (ENV("CTOAD_VSYNC_BT")) {  // (debug) who waits for the display's vsync event: the game's frame loop
        extern uint32_t vi_vsync_handle(void);
        static int shown;
        for (int i = 0; i < count && shown < 2; i++)
            if (hs[i] && hs[i] == vi_vsync_handle()) {
                shown++;
                LOG("[vsync-bt] wait on vsync (%d handles, timeout %lld) lr %llx:\n", count, (long long)timeout,
                    (unsigned long long)(t ? t->cpu.x[30] : 0));
                plat_print_backtrace();
            }
    }
    for (;;) {
        for (int i = 0; i < count; i++) {
            KObject *o = handle_get(hs[i]);
            if (!o) { r = R_INVALID_HANDLE; goto out; }
            if (o->signaled) { *index = i; r = R_OK; goto out; }
        }
        if (t->cancel) { t->cancel = false; r = R_CANCELLED; goto out; }
        if (g_rt_unwind) { r = R_CANCELLED; goto out; }
        if (timeout == 0) { r = R_TIMEOUT; goto out; }
        t->in_sync_wait = true;
        t->snext = g_syncwaiters;
        g_syncwaiters = t;
        bool ok = kwait(timeout < 0 ? -1 : timeout, &ts);
        for (KThread **p = &g_syncwaiters; *p; p = &(*p)->snext)
            if (*p == t) { *p = t->snext; break; }
        t->in_sync_wait = false;
        if (!ok) { r = R_TIMEOUT; goto out; }
    }
out:
    pthread_mutex_unlock(&g_klock);
    return r;
}

// ------------------------------------------------------------------ debug output
static void debug_string(uint64_t p, uint64_t len) {
    fprintf(stderr, "[guest] %.*s", (int)len, (const char *)(uintptr_t)p);
    if (len && ((const char *)(uintptr_t)p)[len - 1] != '\n') fputc('\n', stderr);
}

// ------------------------------------------------------------------ SVC dispatch
static int trace_svc = -1;

static void svc_impl(Cpu *c, uint32_t imm, uint64_t pc);

static _Atomic uint64_t svc_wait_ns[32][0x80], svc_calls[32][0x80];
static int prof_svc = -1;

static void svc_entry(Cpu *c, uint32_t imm, uint64_t pc);
void rt_svc(Cpu *c, uint32_t imm, uint64_t pc) {
    rt_unwind_point();
    if (g_fnprof & 2) kernel_preempt_point();
    svc_entry(c, imm, pc);
    rt_unwind_point();
    gate_sync(t_cur);  // (a wait in the SVC handed the core on)
}

static void svc_entry(Cpu *c, uint32_t imm, uint64_t pc) {
    if (prof_svc < 0) prof_svc = ENV("CTOAD_PROF_SVC") != NULL;
    if (prof_svc && imm < 0x80) {
        uint64_t a0 = c->x[0], a1 = c->x[1], a2 = c->x[2], a3 = c->x[3], lr = c->x[30];
        uint32_t h0 = imm == 0x18 && a2 ? *(uint32_t *)(uintptr_t)a1 : 0;
        uint64_t t0 = plat_now_ns();
        svc_impl(c, imm, pc);
        uint64_t dt = plat_now_ns() - t0;
        static _Atomic int nslow;
        if (((t_cur && t_cur->id == 80 && (imm == 0x18 || imm == 0x34)) || (dt > 10000000 && imm != 0x0b && imm != 0x1c)) && nslow < 20000) {
            nslow++;
            LOG("[slow] t%llu svc%02x %llums a=%llx,%llx,%llx,%llx h0=%x lr=%llx\n", (unsigned long long)(t_cur ? t_cur->id : 0), imm,
                (unsigned long long)(dt / 1000000), (unsigned long long)a0, (unsigned long long)a1, (unsigned long long)a2, (unsigned long long)a3, h0, (unsigned long long)lr);
        }
        unsigned tid = t_cur ? (unsigned)(t_cur->id & 31) : 31;
        svc_wait_ns[tid][imm] += dt;
        svc_calls[tid][imm]++;
        static _Atomic uint64_t last;
        uint64_t now = plat_now_ns();
        if (now - last > 2000000000ull) {
            last = now;
            for (int t = 0; t < 32; t++) {
                int any = 0;
                for (int i = 0; i < 0x80; i++)
                    if (svc_calls[t][i]) {
                        if (!any) { LOG("[svcprof] t%d", t); any = 1; }
                        LOG(" %02x:%llu/%llums", i, (unsigned long long)svc_calls[t][i], (unsigned long long)(svc_wait_ns[t][i] / 1000000));
                        svc_calls[t][i] = 0; svc_wait_ns[t][i] = 0;
                    }
                if (any) LOG("\n");
            }
        }
        return;
    }
    if (trace_svc < 0) trace_svc = getenv("CTOAD_TRACE_SVC") != NULL;
    if (!trace_svc) return svc_impl(c, imm, pc);
    uint64_t in[4] = {c->x[0], c->x[1], c->x[2], c->x[3]};
    svc_impl(c, imm, pc);
    LOG("[svc] %02x(%llx, %llx, %llx, %llx) -> %llx %llx %llx  @%llx\n", imm, in[0], in[1], in[2], in[3], c->x[0],
        c->x[1], c->x[2], pc);
}

static void svc_impl(Cpu *c, uint32_t imm, uint64_t pc) {
    uint64_t *x = c->x;
    switch (imm) {
    case 0x01: {  // SetHeapSize
        uint64_t size = x[1];
        if (size > HEAP_MAX) { x[0] = R_OUT_OF_RESOURCE; break; }
#ifdef __linux__
        if (!heap_size && size) {
            extern void backend_prepare_guest_heap(uint64_t);
            backend_prepare_guest_heap(size);
        }
#endif
        heap_size = size;
        region_remove(HEAP_BASE);
        if (size) region_add(HEAP_BASE, size, 5, 3);
        x[0] = R_OK;
        x[1] = HEAP_BASE;
        break;
    }
    case 0x02: case 0x03: x[0] = R_OK; break;  // SetMemoryPermission / SetMemoryAttribute
    case 0x04:  // MapMemory(dst, src, size): src is inaccessible while mapped, so copying is equivalent
        check_map("MapMemory", x[0], x[2]);
        if (ENV("CTOAD_LOG_MAPS")) LOG("[kernel] MapMemory %llx+%llx\n", (unsigned long long)x[0], (unsigned long long)x[2]);
        memcpy((void *)x[0], (void *)x[1], x[2]);
        region_add(x[0], x[2], 0xB, 3);
        x[0] = R_OK;
        break;
    case 0x05:  // UnmapMemory(dst, src, size): copy back
        memcpy((void *)x[1], (void *)x[0], x[2]);
        region_remove(x[0]);
        x[0] = R_OK;
        break;
    case 0x06:  // QueryMemory(out_info, _, addr)
        query_memory(x[2], x[0]);
        x[0] = R_OK;
        x[1] = 0;
        break;
    case 0x07: { LOG("ExitProcess\n"); extern void vk_exit_now(void); vk_exit_now(); }
    case 0x08: {  // CreateThread(_, entry, arg, stack_top, prio, core)
        KThread *t = thread_new(x[1], x[2], x[3], (int)x[4], (int)(int32_t)x[5]);
        t->handle = kernel_new_handle(&t->obj);
        LOG("[kernel] CreateThread entry=%llx stack=%llx prio=%d core=%d -> %x (id %llu)\n", x[1], x[3], (int)x[4],
            (int)(int32_t)x[5], t->handle, (unsigned long long)t->id);
        x[0] = R_OK;
        x[1] = t->handle;
        break;
    }
    case 0x09: {  // StartThread
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o || o->type != KOBJ_THREAD) { x[0] = R_INVALID_HANDLE; break; }
        thread_start((KThread *)o);
        x[0] = R_OK;
        break;
    }
    case 0x0A: longjmp(t_cur->unwind, 1);  // ExitThread: back to thread_main, which signals the thread object
    case 0x0B: {  // SleepThread (in slices of at most 50 ms: a reboot doesn't wait out a long sleep)
        int64_t ns = (int64_t)x[0];
        gate_leave(t_cur);  // (a yield too: the core's other ready threads of this priority go first)
        if (ns <= 0) { sched_yield(); break; }
        for (uint64_t end = plat_now_ns() + (uint64_t)ns, now; !g_rt_unwind && (now = plat_now_ns()) < end;) {
            uint64_t d = end - now < 50000000 ? end - now : 50000000;
            struct timespec ts = {(time_t)(d / 1000000000), (long)(d % 1000000000)};
            nanosleep(&ts, NULL);
            g_blocked_ns += plat_now_ns() - now;
        }
        break;
    }
    case 0x0C: {  // GetThreadPriority(_, handle)
        KObject *o = handle_get((uint32_t)x[1]);
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        x[1] = o ? (uint64_t)((KThread *)o)->prio : 0;
        break;
    }
    case 0x0D: {  // SetThreadPriority
        KObject *o = handle_get((uint32_t)x[0]);
        if (o) ((KThread *)o)->prio = (int)x[1];
        if (o && (KThread *)o == t_cur) plat_thread_guest_priority(guest_prio_high((int)x[1]));  // (its own: see thread_main)
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        break;
    }
    case 0x0E: {  // GetThreadCoreMask(_, _, handle)
        KObject *o = handle_get((uint32_t)x[2]);
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        x[1] = o ? (uint64_t)((KThread *)o)->core : 0;
        x[2] = 0xF;
        break;
    }
    case 0x0F: {  // SetThreadCoreMask(handle, ideal core, mask): one core in the mask pins the thread there (gate)
        KObject *o = handle_get((uint32_t)x[0]);
        uint64_t mask = x[2] & ((1u << GATE_CORES) - 1);
        if (o && o->type == KOBJ_THREAD && mask) {
            KThread *th = (KThread *)o;
            th->gate_want = (mask & (mask - 1)) ? -1 : __builtin_ctzll(mask);
            if (getenv("CTOAD_LOG_CORES"))
                LOG("[kernel] SetThreadCoreMask thread %llu (prio %d): ideal %d mask %llx\n", (unsigned long long)th->id, th->prio,
                    (int)(int32_t)x[1], (unsigned long long)x[2]);
        }
        x[0] = R_OK;
        break;
    }
    case 0x10: x[0] = t_cur->core; break;  // GetCurrentProcessorNumber
    case 0x11: case 0x12: case 0x17: {  // SignalEvent / ClearEvent / ResetSignal
        pthread_mutex_lock(&g_klock);
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o) x[0] = R_INVALID_HANDLE;
        else {
            KObject *ev = o->type == KOBJ_EVENT ? o : NULL;
            if (!ev) x[0] = R_INVALID_HANDLE;
            else {
                if (imm == 0x11) kernel_signal(ev);
                else if (imm == 0x17 && !ev->signaled) { x[0] = R_INVALID_STATE; pthread_mutex_unlock(&g_klock); break; }
                else ev->signaled = false;
                x[0] = R_OK;
            }
        }
        pthread_mutex_unlock(&g_klock);
        break;
    }
    case 0x13: {  // MapSharedMemory(handle, addr, size, perm)
        KObject *o = handle_get((uint32_t)x[0]);
        if (!o || o->type != KOBJ_SHMEM) { x[0] = R_INVALID_HANDLE; break; }
        KSharedMem *s = (KSharedMem *)o;
        check_map("MapSharedMemory", x[1], x[2]);
        if (ENV("CTOAD_LOG_MAPS")) LOG("[kernel] MapSharedMemory %llx+%llx\n", (unsigned long long)x[1], (unsigned long long)x[2]);
        memset((void *)x[1], 0, x[2]);
        s->guest_addr = x[1];  // HLE services write straight into the guest's mapping
        region_add(x[1], x[2], 6, 3);
        if (s->on_map) s->on_map(s);
        x[0] = R_OK;
        break;
    }
    case 0x14: region_remove(x[1]); x[0] = R_OK; break;  // UnmapSharedMemory
    case 0x15: {  // CreateTransferMemory(_, addr, size, perm)
        KTransferMem *t = calloc(1, sizeof *t);
        t->obj.type = KOBJ_TMEM;
        t->addr = x[1];
        t->size = x[2];
        x[0] = R_OK;
        x[1] = kernel_new_handle(&t->obj);
        break;
    }
    case 0x16:  // CloseHandle
        pthread_mutex_lock(&g_klock);
        handle_close((uint32_t)x[0]);
        pthread_mutex_unlock(&g_klock);
        x[0] = R_OK;
        break;
    case 0x18: {  // WaitSynchronization(_, handles, count, timeout)
        int32_t idx = -1;
        x[0] = svc_wait_synchronization(x[1], (int32_t)x[2], (int64_t)x[3], &idx);
        x[1] = (uint32_t)idx;
        break;
    }
    case 0x19: {  // CancelSynchronization
        pthread_mutex_lock(&g_klock);
        KObject *o = handle_get((uint32_t)x[0]);
        if (o && o->type == KOBJ_THREAD) {
            ((KThread *)o)->cancel = true;
            wake((KThread *)o);
            x[0] = R_OK;
        } else x[0] = R_INVALID_HANDLE;
        pthread_mutex_unlock(&g_klock);
        break;
    }
    case 0x1A: x[0] = svc_arbitrate_lock((uint32_t)x[0], x[1], (uint32_t)x[2]); break;
    case 0x1B: x[0] = svc_arbitrate_unlock(x[0]); break;
    case 0x1C: x[0] = svc_wait_process_wide_key(x[0], x[1], (uint32_t)x[2], (int64_t)x[3]); break;
    case 0x1D: svc_signal_process_wide_key(x[0], (int32_t)x[1]); x[0] = R_OK; break;
    case 0x1E: x[0] = rt_ticks(); break;
    case 0x1F: {  // ConnectToNamedPort(_, name)
        uint32_t h = ipc_connect_named_port((const char *)(uintptr_t)x[1]);
        x[0] = h ? R_OK : R_NOT_FOUND;
        x[1] = h;
        break;
    }
    case 0x21: gate_leave(t_cur); x[0] = ipc_handle_request(c, (uint32_t)x[0]); break;  // SendSyncRequest (blocks the caller)
    case 0x22: {  // SendSyncRequestWithUserBuffer(buf, size, handle)
        gate_leave(t_cur);
        uint64_t saved = c->tpidrro;
        c->tpidrro = x[0];
        x[0] = ipc_handle_request(c, (uint32_t)x[2]);
        c->tpidrro = saved;
        break;
    }
    case 0x24: x[0] = R_OK; x[1] = 0x81; break;  // GetProcessId
    case 0x25: {  // GetThreadId(_, handle)
        KObject *o = handle_get((uint32_t)x[1]);
        x[0] = o ? R_OK : R_INVALID_HANDLE;
        x[1] = o ? ((KThread *)o)->id : 0;
        break;
    }
    case 0x26:  // Break
        if (x[0] & 0x80000000u) { LOG("[kernel] Break notification %llx\n", x[0]); x[0] = R_OK; break; }
        FATAL("svcBreak(reason=%llx, info=%llx, size=%llx) at %llx\n", x[0], x[1], x[2], pc);
    case 0x27: debug_string(x[0], x[1]); x[0] = R_OK; break;
    case 0x29: {  // GetInfo(_, id0, handle, id1)
        uint32_t id0 = (uint32_t)x[1];
        uint64_t v = 0;
        uint32_t r = R_OK;
        switch (id0) {
        case 0: v = 0xF; break;
        case 1: v = 0xFFFFFFFFFFFFFFFFull; break;
        case 2: v = ALIAS_BASE; break;
        case 3: v = ALIAS_SIZE; break;
        case 4: v = HEAP_BASE; break;
        case 5: v = HEAP_MAX; break;
        case 6: case 21: v = 0xCD500000ull; break;  // application memory (3.2 GB, as on hardware)
        case 7: case 22: v = heap_size + 0x4000000; break;
        case 8: v = 0; break;
        case 9: v = 0; break;
        case 11: v = ((uint64_t)arc4random() << 32) | arc4random(); break;
        case 12: v = GUEST_LO; break;
        case 13: v = GUEST_HI - GUEST_LO; break;
        case 14: v = STACK_BASE; break;
        case 15: v = STACK_SIZE; break;
        case 16: case 17: v = 0; break;
        case 18: v = PROGRAM_ID; break;
        case 20: v = 0; break;
        case 65001:  // InfoType_MesosphereCurrentProcess: the current process's handle 
            v = PSEUDO_PROCESS;
            break;
        default: r = R_INVALID_ENUM; LOG("[kernel] GetInfo unknown id %u/%llu\n", id0, x[3]);
        }
        x[0] = r;
        x[1] = v;
        break;
    }
    case 0x2C:  // MapPhysicalMemory(addr, size)
        check_map("MapPhysicalMemory", x[0], x[1]);
        memset((void *)x[0], 0, x[1]);
        region_add(x[0], x[1], 0x7, 3);
        x[0] = R_OK;
        break;
    case 0x2D:  // UnmapPhysicalMemory
        region_remove(x[0]);
        x[0] = R_OK;
        break;
    case 0x34: x[0] = svc_wait_for_address(x[0], (uint32_t)x[1], (int32_t)x[2], (int64_t)x[3]); break;
    case 0x35: x[0] = svc_signal_to_address(x[0], (uint32_t)x[1], (int32_t)x[2], (int32_t)x[3]); break;
    case 0x45: {  // CreateEvent -> w1 writable, w2 readable
        KObject *ev = calloc(1, sizeof *ev);
        ev->type = KOBJ_EVENT;
        x[0] = R_OK;
        x[1] = kernel_new_handle(ev);
        x[2] = kernel_new_handle(ev);
        if (ENV("CTOAD_PROF_SVC")) LOG("[evt] guest w=%llx r=%llx lr=%llx\n", (unsigned long long)x[1], (unsigned long long)x[2], (unsigned long long)x[30]);
        break;
    }
    default:
        FATAL("unimplemented svc 0x%x at %llx (x0=%llx x1=%llx x2=%llx)\n", imm, pc, x[0], x[1], x[2]);
    }
}

// Reboot, step 1: stop every guest thread (see rt_unwind_point) and join it. `idle` keeps the window responsive.
void kernel_stop_threads(void (*idle)(void)) {
    unwind_start();  // (g_rt_unwind, then the host waits that registered: a socket call returns now)
    uint64_t t0 = plat_now_ns(), logged = t0;
    for (;;) {
        int live = 0;
        pthread_mutex_lock(&g_klock);
        for (KThread *t = g_threads; t; t = t->anext)
            if (t->started && !t->finished) { live++; wake(t); }
        pthread_cond_broadcast(&g_nothread_cond);
        pthread_mutex_unlock(&g_klock);
        if (!live) break;
        uint64_t now = plat_now_ns();
        if (now - logged > 3000000000ull) {  // (a thread that never reaches a safe point: who and where)
            logged = now;
            LOG("[reboot] still waiting for %d guest threads after %llums:\n", live, (unsigned long long)((now - t0) / 1000000));
            for (KThread *t = g_threads; t; t = t->anext)
                if (t->started && !t->finished)
                    LOG("[reboot]   thread %llu (entry %llx) pc %llx lr %llx wait %d sync %d\n", (unsigned long long)t->id,
                        (unsigned long long)t->entry, (unsigned long long)t->cpu.pc, (unsigned long long)t->cpu.x[30],
                        t->wait_kind, t->in_sync_wait);
        }
        if (idle) idle();
        usleep(2000);
    }
    int n = 0;
    for (KThread *t = g_threads; t; t = t->anext)
        if (t->started && !t->joined) {
#ifdef _WIN32
            extern void plat_thread_join(void *h);
            if (t->win_handle) plat_thread_join(t->win_handle);
            else
#endif
            pthread_join(t->host, NULL);
            t->joined = true; n++;
        }
    LOG("[reboot] %d guest threads stopped in %llums\n", n, (unsigned long long)((plat_now_ns() - t0) / 1000000));
}

// Reboot, step 2 (threads stopped): a fresh kernel. Kernel objects are leaked rather than freed: host statics
// can still point at some (vi.c's vsync event, signalled by its host timer thread).
void kernel_reset(void) {
    pthread_mutex_lock(&g_klock);
    for (KThread *t = g_threads, *next; t; t = next) {
        next = t->anext;
        pthread_cond_destroy(&t->cond);
        free(t);
    }
    g_threads = NULL;
    g_waitlist = NULL;
    g_syncwaiters = NULL;
    memset(handles, 0, sizeof handles);
    nregions = 0;
    heap_size = 0;
    tls_next = TLS_BASE;
    next_thread_id = 0x50;
    g_rt_unwind = 0;
    pthread_mutex_unlock(&g_klock);
}

// CTOAD_THREAD_DUMP=<seconds>[,<seconds>...] (hangs): at those times since boot, every guest thread's wait state
// and call chain. The registers are read while the threads run: a snapshot, good enough to see where each one is.
// Every thread's wait state and guest call chain into the log (the current one marked). Without g_klock when it
// can't be had (a fatal error inside the kernel): the chains of running threads are a snapshot either way.
void kernel_dump_threads(void) {
    bool locked = pthread_mutex_trylock(&g_klock) == 0;
    for (KThread *t = g_threads; t; t = t->anext) {
        static const char *const kinds[] = {"running", "mutex", "condvar", "arbiter"};
        LOG("[threads] thread %llu (handle %x, prio %d, core %d, gate %d%s%s)%s%s %s%s wait %llx\n", (unsigned long long)t->id,
            t->handle, t->prio, t->core, t->gate, t->gate_held ? " held" : "", t->gate_queued ? " queued" : "",
            t == t_cur ? " CURRENT" : "", t->finished ? " finished" : "",
            t->wait_kind < 4 ? kinds[t->wait_kind] : "?", t->in_sync_wait ? " +WaitSynchronization" : "",
            (unsigned long long)t->wait_addr);
        if (!t->finished && t != t_cur) rt_print_guest_chain(&t->cpu);
    }
    if (locked) pthread_mutex_unlock(&g_klock);
}

static void *thread_dump_main(void *arg) {
    const char *spec = arg;
    uint64_t t0 = plat_now_ns();
    for (const char *p = spec; p && *p;) {
        long at = strtol(p, (char **)&p, 10);
        plat_sleep_until_ns(t0 + (uint64_t)at * 1000000000ull);
        LOG("[threads] at %lds:\n", at);
        kernel_dump_threads();
        if (*p == ',') p++;
    }
    return NULL;
}

void kernel_init(void) {
    // Reserve the heap, alias, stack, and TLS regions.
    region_add(TLS_BASE, TLS_SIZE, 0xC, 3);
    // The runtime's own ranges, listed so the game never maps there (not committed here: the HLE heap is committed as
    // host code takes it). The HLE heap missing from this map let the SDK's random pick put the hid shared memory on
    // it (0x7094004000, seen once): host data then overwrote the touch screen's state and the game crashed at start.
    // (CTOAD_QUERY_OLD=1: not listed, as before - for A/B tests)
    if (!ENV("CTOAD_QUERY_OLD")) {
        region_insert(HLE_BASE, HLE_SIZE, 0x10, 0, false);
        region_insert(HLE_HEAP, HLE_HEAP_SIZE, 0x10, 0, false);
    }
    if (ENV("CTOAD_LOG_MAPS")) {  // (what the game is told about the crash's address, the HLE heap, and past the window)
        static const uint64_t probe[] = {0x7094004000ull, HLE_BASE, 0x7085000000ull, GUEST_HI + 0x1000};
        for (int i = 0; i < 4; i++) {
            uint64_t info[5];
            query_memory(probe[i], (uint64_t)(uintptr_t)info);
            LOG("[kernel] QueryMemory %llx: %llx+%llx type %llx\n", (unsigned long long)probe[i], (unsigned long long)info[0],
                (unsigned long long)info[1], (unsigned long long)info[2]);
        }
    }
    for (int i = 0; i < g_nmodules; i++) {
        Module *m = &g_modules[i];
        region_add(m->base + m->text_off, m->ro_off - m->text_off, 3, 5);
        region_add(m->base + m->ro_off, m->data_off - m->ro_off, 3, 1);
        region_add(m->base + m->data_off, m->size - m->data_off, 4, 3);
    }
    static bool dumper;
    if (!dumper && getenv("CTOAD_THREAD_DUMP")) {
        dumper = true;
        pthread_t th;
        pthread_create(&th, NULL, thread_dump_main, (void *)getenv("CTOAD_THREAD_DUMP"));
    }
}

KEvent *kernel_create_event_pair(uint32_t *w, uint32_t *r) {
    KObject *ev = calloc(1, sizeof *ev);
    ev->type = KOBJ_EVENT;
    *w = kernel_new_handle(ev);
    *r = kernel_new_handle(ev);
    if (ENV("CTOAD_PROF_SVC")) { const char *s = plat_symbol((uint64_t)(uintptr_t)__builtin_return_address(0), NULL); LOG("[evt] hle w=%x r=%x from %s\n", *w, *r, s ? s : "?"); }
    return ev;
}

KSharedMem *kernel_create_shared_memory(uint64_t size, void (*on_map)(KSharedMem *), uint32_t *handle) {
    KSharedMem *s = calloc(1, sizeof *s);
    s->obj.type = KOBJ_SHMEM;
    s->size = size;
    s->on_map = on_map;
    *handle = kernel_new_handle(&s->obj);
    return s;
}
