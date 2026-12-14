// Linux host layer (runtime/platform.h). x86-64 and aarch64.
#define _GNU_SOURCE
#include <SDL3/SDL.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>

#include "../diagnostics.h"
#include "../paths.h"
#include "../platform.h"
#include "../rt.h"

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

// ---- guest address space
// Everything readable/writable from the start, like macOS: the guest maps at 4K granularity, and untouched pages
// cost nothing (MAP_NORESERVE: the 12 GB window doesn't count against overcommit).
// The guest heap in huge pages (2 MB, transparent huge pages): the renderer imports the heap as one GPU buffer
// (nvn/vulkan/exec.c gmem_import), and the amdgpu kernel driver walks such an imported range page by page on every
// submission - 3.1 GB in 4 KB pages took 4.3 ms per submission on a handheld PC, 45% of the render thread. madvise lets
// the kernel assemble huge pages there (by default it only does where asked). CTOAD_THP=0: as before.
// madvise alone isn't enough when memory is fragmented: a handheld PC session had 96 MB of huge pages in all and
// ~3 ms per submission. A thread of its own asks the kernel to assemble the heap's used part into huge pages
// (MADV_COLLAPSE, Linux 6.1+: it compacts memory to do it), now and then - 20 s after start, then every 60 s.
#ifndef MADV_COLLAPSE
#define MADV_COLLAPSE 25
#endif
static atomic_bool gpu_owned_heap;
void plat_guest_heap_gpu_owned(bool owned) { atomic_store(&gpu_owned_heap,owned); }
static void *heap_collapse_thread(void *a) {
    (void)a;
    { struct timespec ts = {20, 0}; nanosleep(&ts, NULL); }
    for (int round = 0;; round++) {
        extern uint64_t kernel_heap_size(void);
        uint64_t size = kernel_heap_size() & ~((2ull << 20) - 1);
        if (size && !atomic_load(&gpu_owned_heap)) {
            struct timespec t0, t1;
            clock_gettime(CLOCK_MONOTONIC, &t0);
            int ok = 0, inval = 0, other = 0, first_err = 0;
            for (uint64_t off = 0; off < size; off += 64ull << 20) {  // (in 64 MB steps: an error in one leaves the rest)
                uint64_t n = size - off < (64ull << 20) ? size - off : 64ull << 20;
                if (madvise((void *)(uintptr_t)(HEAP_BASE + off), n, MADV_COLLAPSE) == 0) ok++;
                else if (errno == EINVAL) inval++, first_err = first_err ? first_err : errno;
                else other++, first_err = first_err ? first_err : errno;
            }
            clock_gettime(CLOCK_MONOTONIC, &t1);
            if (round < 3)
                fprintf(stderr, "[mem] guest heap into huge pages: %d of %d parts (%d refused, %d busy or no memory, first error %s; %.0f ms)\n",
                        ok, ok + inval + other, inval, other, first_err ? strerror(first_err) : "none",
                        (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6);
            if (!ok && !other) return NULL;  // (not supported here at all)
        }
        struct timespec ts = {60, 0};
        nanosleep(&ts, NULL);
    }
    return NULL;
}
static void heap_huge_pages(uint64_t lo, uint64_t hi) {
    const char *e = getenv("CTOAD_THP");
    if (e && !atoi(e)) return;
    uint64_t a = HEAP_BASE > lo ? HEAP_BASE : lo, b = HEAP_BASE + HEAP_MAX < hi ? HEAP_BASE + HEAP_MAX : hi;
    if (a < b && madvise((void *)(uintptr_t)a, b - a, MADV_HUGEPAGE) != 0)
        fprintf(stderr, "[mem] huge pages for the guest heap not available (%s)\n", strerror(errno));
    static bool started;
    if (a < b && !started) {
        started = true;
        pthread_t t;
        if (pthread_create(&t, NULL, heap_collapse_thread, NULL) == 0) pthread_detach(t);
    }
}

bool plat_reserve_guest(uint64_t lo, uint64_t hi) {
    void *p = mmap((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) return false;
    if (p != (void *)(uintptr_t)lo) { munmap(p, hi - lo); return false; }  // (kernels before 4.17: just a hint)
    heap_huge_pages(lo, hi);
    return true;
}

bool plat_reserve_guest_space(uint64_t lo, uint64_t hi) { return plat_reserve_guest(lo, hi); }

// Fresh zero pages over the whole window (the old ones are released at once).
bool plat_reset_guest(uint64_t lo, uint64_t hi) {
    bool ok = mmap((void *)(uintptr_t)lo, hi - lo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED,
                   -1, 0) == (void *)(uintptr_t)lo;
    if (ok) { atomic_store(&gpu_owned_heap,false); heap_huge_pages(lo, hi); }
    return ok;
}

void plat_commit(uint64_t addr, uint64_t size) { (void)addr; (void)size; }

int plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint64_t *page) {  // (no write tracking)
    (void)addr; (void)size; (void)pages; (void)max; (void)page;
    return -1;
}

int plat_protect(uint64_t addr, uint64_t size, int prot) {
    int p = prot == PLAT_PROT_NONE ? PROT_NONE : prot == PLAT_PROT_READ ? PROT_READ : PROT_READ | PROT_WRITE;
    return mprotect((void *)(uintptr_t)addr, size, p);
}

// ---- shared pages and their aliases (platform.h; unused by the runtime now)
// The window is private anonymous memory. An alias has to be the same physical pages: a shared
// (MAP_SHARED|MAP_ANONYMOUS) page mapped twice - mremap with old_size 0 and MREMAP_MAYMOVE|MREMAP_FIXED puts a second
// mapping of the same pages at dst.
#ifndef MREMAP_FIXED
#define MREMAP_FIXED 0x2
#endif
static bool inside_window(uint64_t addr, uint64_t size) {
    return addr >= GUEST_RESERVE_LO && size && addr + size <= GUEST_HI;
}

bool plat_share(uint64_t addr, uint64_t size) {
    if (!inside_window(addr, size)) return false;
    uint64_t page = (uint64_t)sysconf(_SC_PAGESIZE);
    uint64_t a = addr & ~(page - 1), e = (addr + size + page - 1) & ~(page - 1);
    void *p = mmap((void *)(uintptr_t)a, e - a, PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED || p != (void *)(uintptr_t)a) {
        if (p != MAP_FAILED) munmap(p, e - a);
        fprintf(stderr, "[plat] share %llx+%llx: %s\n", (unsigned long long)addr, (unsigned long long)size, strerror(errno));
        return false;
    }
    return true;
}

bool plat_alias(uint64_t dst, uint64_t src, uint64_t size) {
    if (!inside_window(dst, size) || !inside_window(src, size)) return false;
    if (dst < src + size && src < dst + size) return false;  // (the alias is somewhere else)
    void *p = mremap((void *)(uintptr_t)src, 0, size, MREMAP_MAYMOVE | MREMAP_FIXED, (void *)(uintptr_t)dst);
    if (p == MAP_FAILED || p != (void *)(uintptr_t)dst) {
        fprintf(stderr, "[plat] alias %llx of %llx+%llx: %s\n", (unsigned long long)dst, (unsigned long long)src,
                (unsigned long long)size, strerror(errno));
        return false;
    }
    return true;
}

bool plat_unalias(uint64_t dst, uint64_t size) {
    void *p = mmap((void *)(uintptr_t)dst, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    return p == (void *)(uintptr_t)dst;
}

// ---- time
uint64_t plat_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

void plat_sleep_until_ns(uint64_t t) {
    struct timespec ts = {.tv_sec = (time_t)(t / 1000000000u), .tv_nsec = (long)(t % 1000000000u)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
}

// Real-time scheduling where the user may have it (rtkit / limits.conf), else just a higher priority: keeps the
// vsync thread on time while the guest threads load every core.
void plat_thread_realtime(uint64_t period_ns) {
    (void)period_ns;
    struct sched_param sp = {.sched_priority = 1};
    if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0) return;
    setpriority(PRIO_PROCESS, (id_t)gettid(), -10);  // (per thread on Linux; fails quietly without CAP_SYS_NICE)
}
int plat_thread_boost_begin(void) { return 0; }  // (see platform.h)
void plat_thread_boost_end(int old) { (void)old; }
void plat_thread_guest_priority(bool high) { setpriority(PRIO_PROCESS, (id_t)gettid(), high ? -5 : 0); }

// ---- process
// Started from a desktop there is no terminal: stdout / stderr go to CaptainToadRecomp.log in the default data folder,
// or RecompLauncher's when the data root goes there (runtime/paths.h; rt_paths_init runs later). Processes started by this one (the
// re-exec for a fresh address layout) append to the same log.
static char g_log_path[1024];
static int g_parent_stdout = -1;  // (the stdout this process was given, before it went into the log)
const char *plat_log_path(void) { return g_log_path; }

static void log_to_file_without_terminal(void) {
    if (isatty(STDERR_FILENO)) return;
    char dir[900];
    const char *env = getenv("CTOAD_DATA_ROOT"), *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    struct stat st;
    bool in_game_folder = false;
    if (env && *env) snprintf(dir, sizeof dir, "%s", env);
    // A folder with the game's files as the start folder: the data root there (paths.c rt_paths_init). A source
    // checkout's dev mode keeps stderr wherever it goes already; an AppImage writes the log there - Steam starts a
    // shortcut in the AppImage's folder, which the portable setup fills, so every game started from Steam had its
    // log in Steam's output and the file kept the setup's (a Steam Deck and a Legion Go 2, 2026-12-13).
    else if (stat("extracted", &st) == 0 && S_ISDIR(st.st_mode)) {
        const char *ai = getenv("APPIMAGE");
        if (!ai || !*ai || !getcwd(dir, sizeof dir)) return;
        in_game_folder = true;
    }
    // where the data root goes (the folder named in the installer, the program's own folder, RecompLauncher's data folder):
    // the log with the rest of what the app makes
    else rt_launcher_data_root(dir, sizeof dir);
    (void)xdg, (void)home;
    for (char *c = dir + 1; *c; c++)
        if (*c == '/') { *c = 0; mkdir(dir, 0755); *c = '/'; }
    mkdir(dir, 0755);
    snprintf(g_log_path, sizeof g_log_path, "%s/%s.log", dir, plat_log_name());
    bool append = getenv("CTOAD_LOG_APPEND") != NULL;
    // A process the game started - the shader preparation, the re-exec - has its stderr in a file already:
    // cache/prepare.log, or this log. Kept: moved into this log (CTOAD_LOG_APPEND: the game writes it), the shader
    // preparation's lines were lost - written over by the game, which writes from its own position - whenever
    // CTOAD_DATA_ROOT was set (2026-12-14).
    struct stat es, ls;
    if ((append || in_game_folder) && fstat(STDERR_FILENO, &es) == 0 && S_ISREG(es.st_mode)) {
        if (stat(g_log_path, &ls) != 0 || ls.st_dev != es.st_dev || ls.st_ino != es.st_ino) g_log_path[0] = 0;
        return;
    }
    if (!append) plat_rotate_log(g_log_path, PLAT_LOGS_KEPT);
    if (!freopen(g_log_path, append ? "a" : "w", stderr)) { g_log_path[0] = 0; return; }
    fflush(stdout);
    g_parent_stdout = dup(STDOUT_FILENO);  // (plat_parent_line: RecompLauncher reads the setup step's lines there)
    if (g_parent_stdout >= 0) fcntl(g_parent_stdout, F_SETFD, FD_CLOEXEC);
    dup2(STDERR_FILENO, STDOUT_FILENO);
    setenv("CTOAD_LOG_APPEND", "1", 1);
}

void plat_parent_line(const char *line) {
    if (g_parent_stdout < 0) {  // (stdout as given: a terminal, or not moved)
        printf("%s\n", line);
        fflush(stdout);
        return;
    }
    fprintf(stderr, "%s\n", line);  // (the log)
    char buf[1100];
    int n = snprintf(buf, sizeof buf, "%s\n", line);
    if (n > (int)sizeof buf - 1) n = (int)sizeof buf - 1;
    if (n > 0 && write(g_parent_stdout, buf, (size_t)n) < 0) {}
}

#if defined(__x86_64__)
// The recompiled game code is compiled on this PC for the CPU it has (runtime/gamelib.c: AVX2 as built, or AVX /
// SSE4.2 / baseline on older CPUs, with an id of its own), so any x86-64 CPU runs it: nothing to refuse, only noted.
static void require_cpu(void) {
    extern const char *gamelib_cpu_name(void);
    fprintf(stderr, "[cpu] game code target: %s\n", gamelib_cpu_name());
}
#else
static void require_cpu(void) {}
#endif

// Freed memory handed back to the system every 30 s (a low-priority thread): glibc keeps what was freed in its arenas
// for reuse, and the game's area loads free and allocate in bursts across many threads - the process's memory in RAM
// crept up ~25 MB a minute on a handheld PC with nothing in use (2026-11-16). CTOAD_HEAP_TRIM=0 turns it off; each
// trim's time is logged the first few times.
uint64_t plat_heap_held_bytes(void);
static void *heap_trim_thread(void *arg) {
    (void)arg;
    if (nice(10) < 0) {}
    for (int n = 0;; n++) {
        sleep(30);
        uint64_t held = plat_heap_held_bytes(), t0 = plat_now_ns();
        malloc_trim(0);
        struct mallinfo2 mi = mallinfo2();  // (free: held but not in use - freed chunks between ones in use)
        if (n < 6) fprintf(stderr, "[mem] trim: %.1f ms, malloc held %llu -> %llu MB (%llu MB of it free)\n",
                       (plat_now_ns() - t0) / 1e6, (unsigned long long)(held >> 20),
                       (unsigned long long)(plat_heap_held_bytes() >> 20), (unsigned long long)(mi.fordblks >> 20));
    }
    return NULL;
}

void plat_init(void) {
    // (4 malloc arenas, not up to 8 per core: the game's many threads spread freed memory over up to 32 arenas, which
    // kept growing in RAM over a session on a handheld PC; with 4 their memory stayed flat, FPS unchanged - 2026-11-16.
    // MALLOC_ARENA_MAX set in the environment wins.)
    if (!getenv("MALLOC_ARENA_MAX")) mallopt(M_ARENA_MAX, 4);
    log_to_file_without_terminal();
    require_cpu();
    const char *e = getenv("CTOAD_HEAP_TRIM");
    if (!e || atoi(e) != 0) {
        pthread_t t;
        if (pthread_create(&t, NULL, heap_trim_thread, NULL) == 0) pthread_detach(t);
    }
}

// (inside an AppImage: the binary in its mount, which stays mounted while this process lives - re-exec included)
bool plat_exe_path(char *buf, size_t size) {
    ssize_t n = readlink("/proc/self/exe", buf, size - 1);
    if (n <= 0) return false;
    buf[n] = 0;
    return true;
}

// Our own command line, from /proc/self/cmdline (NUL-separated).
static char **self_argv(void) {
    static char buf[32768];
    static char *argv[256];
    int fd = open("/proc/self/cmdline", O_RDONLY);
    if (fd < 0) return NULL;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return NULL;
    buf[n] = 0;
    int k = 0;
    for (char *p = buf; p < buf + n && k < 255; p += strlen(p) + 1) argv[k++] = p;
    argv[k] = NULL;
    return argv;
}

void plat_exec(char *const argv[]) {
    diagnostics_session_end();  // (closed as it should: the new process starts its own)
    if (argv) { execv(argv[0], argv); return; }
    char path[4096];
    char **av = self_argv();
    if (av && plat_exe_path(path, sizeof path)) execv(path, av);
}

// ---- diagnostics
// Exported symbols only (the Makefile links with -rdynamic); frames in the generated code are left to the caller,
// which maps them to guest functions (runtime/dispatch.c). Static runtime functions come out as the nearest guest
// function, so backtrace lines also give the offset in the executable (addr2line -fe CaptainToadRecomp <offset>).
const char *plat_symbol(uint64_t pc, uint64_t *offset) {
    Dl_info di = {0};
    if (!dladdr((void *)(uintptr_t)pc, &di)) return NULL;
    if (!di.dli_sname) {
        // A library without symbol names (a graphics driver's .so is stripped): its file name and the offset in it, as
        // Windows reports "igvk64.dll+0x5cfab2" - before 1.2.2 these were "?+0", the crash report's "the PC port's own
        // code" (#217, #238, both inside the driver)
        if (!di.dli_fname || !di.dli_fbase) return NULL;
        const char *slash = strrchr(di.dli_fname, '/');
        if (offset) *offset = pc - (uint64_t)(uintptr_t)di.dli_fbase;
        return slash ? slash + 1 : di.dli_fname;
    }
    if (offset) *offset = pc - (uint64_t)(uintptr_t)di.dli_saddr;
    return di.dli_sname;
}

// Fatal error without a terminal: say so in a message box rather than vanishing (the details are in the log).
uint64_t plat_process_cpu_ns(void) {
    struct timespec ts;
    return clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) ? 0 : (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
uint64_t plat_private_bytes(void) {  // (anonymous memory, resident or swapped: what Windows counts as private)
    FILE *f = fopen("/proc/self/status", "r");
    char line[256];
    unsigned long long kb, anon = 0, swap = 0;
    while (f && fgets(line, sizeof line, f)) {
        if (sscanf(line, "RssAnon: %llu", &kb) == 1) anon = kb;
        else if (sscanf(line, "VmSwap: %llu", &kb) == 1) swap = kb;
    }
    if (f) fclose(f);
    return (anon + swap) << 10;
}
uint64_t plat_resident_bytes(void) {
    FILE *f = fopen("/proc/self/statm", "r");
    unsigned long long size = 0, rss = 0;
    if (f) {
        if (fscanf(f, "%llu %llu", &size, &rss) != 2) rss = 0;
        fclose(f);
    }
    return rss * (uint64_t)sysconf(_SC_PAGESIZE);
}
uint64_t plat_total_ram(void) { return (uint64_t)sysconf(_SC_PHYS_PAGES) * (uint64_t)sysconf(_SC_PAGESIZE); }
uint64_t plat_available_ram(void) {  // (the kernel's MemAvailable: free memory plus the caches it can drop)
    FILE *f = fopen("/proc/meminfo", "r");
    char line[256];
    unsigned long long kb = 0;
    while (f && fgets(line, sizeof line, f))
        if (sscanf(line, "MemAvailable: %llu", &kb) == 1) break;
    if (f) fclose(f);
    return (uint64_t)kb << 10;
}
uint64_t plat_guest_bytes(void) { return 0; }
uint64_t plat_heap_bytes(void) {  // (malloc's memory in use: small blocks plus its own mmap'd big ones)
    struct mallinfo2 m = mallinfo2();
    return (uint64_t)m.uordblks + (uint64_t)m.hblkhd;
}
uint64_t plat_heap_held_bytes(void) {  // (what malloc holds from the system, in use or free in its arenas)
    struct mallinfo2 m = mallinfo2();
    return (uint64_t)m.arena + (uint64_t)m.hblkhd;
}
void plat_heap_histogram(void) {}
void plat_heap_check(const char *where) { (void)where; }

// An error before the game has a window of its own (the first start: no Vulkan driver, say), in a plain window of ours:
// SDL's text, the software renderer. SDL's message box draws its own X11 window without WM_CLASS and with a WM_NAME
// that older tools can't read (the AppImage catalog's test, xdotool 2016, never saw it), and in a Wayland session
// without Xwayland it needs zenity. Closed by Enter / Escape / a click / a controller button / the window's X.
static bool error_window(const char *text) {
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) return false;
    SDL_InitSubSystem(SDL_INIT_GAMEPAD);  // (a controller's A button closes it)
    enum { W = 760, SCALE = 2, CH = 8 * SCALE, LINE = 12 * SCALE, MARGIN = 20 };
    const int cols = (W - 2 * MARGIN) / CH;
    // word-wrapped lines (a word longer than a line - a path - is cut where the line ends)
    static char lines[64][128];
    int n = 0, len = 0;
    for (const char *p = text; *p && n < 60;) {
        if (*p == '\n') { lines[n][len] = 0; n++, len = 0; p++; continue; }
        size_t word = strcspn(p, " \n");
        if (len && len + (int)word > cols) { lines[n][len] = 0; n++, len = 0; }
        if (*p == ' ' && !len) { p++; continue; }
        size_t take = word ? word : 1;
        if (take > (size_t)(cols - len)) take = (size_t)(cols - len);
        memcpy(lines[n] + len, p, take);
        len += (int)take, p += take;
        if (len >= cols) { lines[n][len] = 0; n++, len = 0; }
    }
    if (len) lines[n][len] = 0, n++;
    const char *hint = "Enter or a click closes this window.";
    int h = MARGIN * 2 + (n + 2) * LINE;
    SDL_Window *w = SDL_CreateWindow(RT_APP_NAME, W, h, 0);
    if (!w) return false;
    SDL_Renderer *r = SDL_CreateRenderer(w, "software");
    if (!r) r = SDL_CreateRenderer(w, NULL);
    if (!r) { SDL_DestroyWindow(w); return false; }
    SDL_SetRenderScale(r, SCALE, SCALE);
    for (bool done = false; !done;) {
        SDL_SetRenderDrawColor(r, 32, 32, 36, 255);
        SDL_RenderClear(r);
        SDL_SetRenderDrawColor(r, 235, 235, 235, 255);
        for (int i = 0; i < n; i++)
            SDL_RenderDebugText(r, MARGIN / (float)SCALE, (MARGIN + i * LINE) / (float)SCALE, lines[i]);
        SDL_SetRenderDrawColor(r, 150, 150, 160, 255);
        SDL_RenderDebugText(r, MARGIN / (float)SCALE, (MARGIN + (n + 1) * LINE) / (float)SCALE, hint);
        SDL_RenderPresent(r);
        SDL_Event e;
        if (!SDL_WaitEventTimeout(&e, 250)) continue;
        do {
            switch (e.type) {
            case SDL_EVENT_QUIT: case SDL_EVENT_WINDOW_CLOSE_REQUESTED: case SDL_EVENT_MOUSE_BUTTON_UP:
            case SDL_EVENT_GAMEPAD_BUTTON_DOWN: done = true; break;
            case SDL_EVENT_KEY_DOWN:
                if (e.key.key == SDLK_RETURN || e.key.key == SDLK_ESCAPE || e.key.key == SDLK_SPACE) done = true;
                break;
            case SDL_EVENT_GAMEPAD_ADDED: SDL_OpenGamepad(e.gdevice.which); break;
            }
        } while (SDL_PollEvent(&e));
    }
    SDL_DestroyRenderer(r);
    SDL_DestroyWindow(w);
    return true;
}

// An error box that never hangs. Before the game's window: error_window. After it (a crash in play): SDL's message box,
// which tries zenity first and waits for it to end - and zenity can hang without ever showing a window (seen on
// a KDE desktop). With zenity out of PATH, SDL draws its own X11 box; only if that fails in a Wayland session (no
// Xwayland) is zenity tried. Only called just before the process ends, so the changed PATH doesn't matter.
void plat_error_box(const char *text) {
    int windows = 0;
    SDL_Window **list = SDL_WasInit(SDL_INIT_VIDEO) ? SDL_GetWindows(&windows) : NULL;
    SDL_free(list);
    if (!windows && error_window(text)) return;
    const char *path = getenv("PATH");
    char *saved = path ? strdup(path) : NULL;
    setenv("PATH", "", 1);
    bool shown = SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, RT_APP_NAME, text, NULL);
    if (saved) setenv("PATH", saved, 1);
    free(saved);
    if (!shown && getenv("WAYLAND_DISPLAY"))  // (no display at all: zenity would hang too)
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, RT_APP_NAME, text, NULL);
}

// Fatal error (rt_fatal_trace): the last FATAL / exception line of the log in a message box (as on Windows)
void plat_fatal_notice(void) {
    if (!g_log_path[0]) return;
    fflush(stderr);
    static char text[2900];  // (the reason, what to try and the error line: runtime/diagnostics.c)
    diagnostics_fatal_text(text, sizeof text);
    size_t l = strlen(text);
    // The crash report (runtime/diagnostics.c) is saved before the box shows. Not diagnostics_fatal_dialog here: its
    // SDL message box with buttons goes through zenity, which can hang without a window (plat_error_box). The next
    // start's page offers to copy the report's text or show the file instead.
    char report[1200];
    if (diagnostics_capture_crash(report, sizeof report))
        snprintf(text + l, sizeof text - l, "\n\nA crash report was saved: %s\nThe next start offers to copy its text for a "
                 "bug report.", report);
    else snprintf(text + l, sizeof text - l, "\n\nLog: %s", g_log_path);
    plat_error_box(text);
}

const char *rt_host_fn_name(uint64_t pc, uint64_t *offset);  // runtime/dispatch.c

void plat_print_backtrace(void) {
    void *bt[64];
    int n = backtrace(bt, 64);
    Dl_info self = {0};
    dladdr((void *)plat_print_backtrace, &self);
    for (int i = 0; i < n; i++) {
        uint64_t pc = (uint64_t)(uintptr_t)bt[i], off = 0;
        Dl_info di = {0};
        if (!dladdr(bt[i], &di)) di.dli_fname = NULL;
        bool ours = di.dli_fbase && di.dli_fbase == self.dli_fbase;
        const char *s = plat_symbol(pc, &off);
        if (!s && ours) s = rt_host_fn_name(pc, &off);
        const char *mod = di.dli_fname ? (strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname) : "?";
        uint64_t moff = pc - (uint64_t)(uintptr_t)di.dli_fbase;
        if (s && ours) fprintf(stderr, "  #%-2d %016llx %s+%llx (CaptainToadRecomp+%llx)\n", i, (unsigned long long)pc, s,
                               (unsigned long long)off, (unsigned long long)moff);
        else if (s) fprintf(stderr, "  #%-2d %016llx %s+%llx (%s)\n", i, (unsigned long long)pc, s, (unsigned long long)off, mod);
        else fprintf(stderr, "  #%-2d %016llx %s+%llx\n", i, (unsigned long long)pc, mod, (unsigned long long)moff);
    }
}

static void crash_handler(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = ctx;
    static volatile int depth;
    if (sig == SIGABRT && depth++ > 0) { signal(SIGABRT, SIG_DFL); abort(); }  // (nested: just die)
    uint64_t fa = (uint64_t)(uintptr_t)si->si_addr;
#if defined(__aarch64__)
    uint64_t pc = uc->uc_mcontext.pc, lr = uc->uc_mcontext.regs[30];
#else
    // x86-64 has no link register: report the return address on top of the stack (valid at function entry)
    uint64_t pc = (uint64_t)uc->uc_mcontext.gregs[REG_RIP], sp = (uint64_t)uc->uc_mcontext.gregs[REG_RSP], lr = 0;
    if (sig != SIGSEGV || (fa & ~0xFFFull) != (sp & ~0xFFFull)) lr = *(uint64_t *)(uintptr_t)sp;
#endif
    // (a page guarded until the GPU's write to it is done: nvn/vulkan/exec.c - waits there, then the access is retried)
    extern int renderer_guard_fault(uint64_t addr, bool can_step, bool is_write);
#if defined(__x86_64__)
    int g = sig == SIGSEGV ? renderer_guard_fault(fa, true, (uc->uc_mcontext.gregs[REG_ERR] & 2) != 0) : 0;
    if (g == 2) {  // (next to the GPU's results: that page is open for one instruction - trap flag, step_handler)
        uc->uc_mcontext.gregs[REG_EFL] |= 0x100;
        return;
    }
#else
    int g = sig == SIGSEGV ? renderer_guard_fault(fa, false, false) : 0;
#endif
    if (g) {
        static int log = -1, n;  // CTOAD_LOG_GUARD=1: where the first 40 came from
        if (log < 0) log = getenv("CTOAD_LOG_GUARD") != NULL;
        if (log && n++ < 40) {
            uint64_t off = 0;
            const char *s = plat_symbol(pc, &off);
            if (!s) s = rt_host_fn_name(pc, &off);
            fprintf(stderr, "[guard] fault at %llx from %s+%llx (pc %llx, lr %llx)\n", (unsigned long long)fa,
                    s ? s : "?", (unsigned long long)off, (unsigned long long)pc, (unsigned long long)lr);
        }
        return;
    }
    if (rt_fault_watch(fa, pc)) return;
    char what[32];
    snprintf(what, sizeof what, "signal %d", sig);
    rt_fault_report(what, fa, pc, lr);
}

// (x86-64) after the one instruction a guarded page was opened for (crash_handler): closed again, the trap flag off
static void step_handler(int sig, siginfo_t *si, void *ctx) {
    extern bool renderer_guard_stepping(void);
    extern void renderer_guard_step_end(void);
    if (renderer_guard_stepping()) {
        renderer_guard_step_end();
#if defined(__x86_64__)
        ((ucontext_t *)ctx)->uc_mcontext.gregs[REG_EFL] &= ~0x100;
#endif
        return;
    }
    (void)si;
    signal(sig, SIG_DFL);  // (not ours: as without this handler)
    raise(sig);
}

// The thread's alternate signal stack (1 MB, for the crash handler) freed when the thread ends: the game starts and
// ends threads at every area load, and each one's stack stayed allocated - ~30 MB more memory for each kingdom visited
// on a handheld PC, gigabytes over an evening (owner's report, 2026-11-16).
static pthread_key_t altstack_key;
static pthread_once_t altstack_once = PTHREAD_ONCE_INIT;
static void altstack_free(void *p) {
    stack_t off = {.ss_flags = SS_DISABLE};
    sigaltstack(&off, NULL);  // (no longer in use by this thread before it goes)
    free(p);
}
static void altstack_key_make(void) { pthread_key_create(&altstack_key, altstack_free); }

void plat_crash_handler_install(void) {
    pthread_once(&altstack_once, altstack_key_make);
    if (!pthread_getspecific(altstack_key)) {  // (once per thread)
        stack_t ss = {.ss_sp = malloc(1 << 20), .ss_size = 1 << 20};
        if (ss.ss_sp && sigaltstack(&ss, NULL) == 0) pthread_setspecific(altstack_key, ss.ss_sp);
        else free(ss.ss_sp);
    }
    struct sigaction sa = {0};
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    struct sigaction st = {0};
    st.sa_sigaction = step_handler;
    st.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGTRAP, &st, NULL);
}

// ---- child processes
#include <ftw.h>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;

PlatProc plat_spawn(const char *const argv[], const char *log_path, bool append_log) {
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, log_path ? log_path : "/dev/null",
                                     O_WRONLY | O_CREAT | (append_log ? O_APPEND : O_TRUNC), 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    posix_spawnattr_t at;  // (its own process group: plat_proc_kill ends what it starts, e.g. a compiler's own child)
    posix_spawnattr_init(&at);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&at, 0);
    pid_t pid;
    int rc = posix_spawn(&pid, argv[0], &fa, &at, (char *const *)argv, environ);
    posix_spawnattr_destroy(&at);
    posix_spawn_file_actions_destroy(&fa);
    return rc ? 0 : (PlatProc)pid;
}

void plat_proc_kill(PlatProc p) {
    kill(-(pid_t)p, SIGKILL);
    waitpid((pid_t)p, NULL, 0);
}

int plat_proc_wait(PlatProc p, bool block) {
    int st = 0;
    pid_t r = waitpid((pid_t)p, &st, block ? 0 : WNOHANG);
    if (r == 0) return -1;
    if (r < 0) return 255;
    if (WIFSIGNALED(st)) {  // (the log says which: "exit 255" alone hid a Legion Go 2's out-of-memory kill, 2026-12-13)
        int sig = WTERMSIG(st);
        LOG("[proc] process %d ended by signal %d (%s)%s", (int)r, sig, strsignal(sig), WCOREDUMP(st) ? ", core dumped" : "");
        if (sig == SIGKILL)  // (nothing in the game sends it but a cancel: the system's out-of-memory killer, most likely)
            LOG(" - killed from outside: most likely the system ran out of memory (RAM free now %llu MB; "
                "journalctl -k | grep -i oom)", (unsigned long long)(plat_available_ram() >> 20));
        LOG("\n");
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : 255;
}

static int rm_entry(const char *path, const struct stat *sb, int flag, struct FTW *ftw) {
    (void)sb, (void)flag, (void)ftw;
    return remove(path);
}
bool plat_remove_tree(const char *dir) { return nftw(dir, rm_entry, 16, FTW_DEPTH | FTW_PHYS) == 0; }

// End the process at once, skipping the library teardown: as on Windows, the GPU driver's threads crashed in exit()
// while the game's threads still submitted work.
void plat_terminate(void) { diagnostics_session_end(); _exit(0); }

void plat_sample_this_thread(uint64_t now_ms) { (void)now_ms; }  // (Windows only)
