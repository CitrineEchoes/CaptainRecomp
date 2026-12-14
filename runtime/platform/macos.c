// macOS host layer (runtime/platform.h).
#include <crt_externs.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <unistd.h>

#include "../platform.h"
#include "../rt.h"  // GUEST_LO / GUEST_HI (the window the aliases live in)
#include "../diagnostics.h"

static mach_timebase_info_data_t tb;

// Started from Finder there is no terminal: stdout / stderr go to CaptainToadRecomp.log in the data folder
// (~/Library/Application Support/<bundle id>, runtime/paths.h; rt_paths_init runs later, so the same rule is applied
// here). Processes started by this one (the re-exec for a fresh address layout) append to the same log.
#include <sys/stat.h>
#include "../paths.h"
static char g_log_path[1024];
static int g_parent_stdout = -1;  // (the stdout this process was given, before it went into the log)
const char *plat_log_path(void) { return g_log_path; }
static void log_to_file_without_terminal(void) {
    if (isatty(STDERR_FILENO)) return;
    char dir[900], path[1024];
    const char *env = getenv("CTOAD_DATA_ROOT"), *home = getenv("HOME");
    struct stat st;
    if (env && *env) snprintf(dir, sizeof dir, "%s", env);
    else if (stat("extracted", &st) == 0 && S_ISDIR(st.st_mode)) return;  // dev mode: wherever stderr goes already
    else snprintf(dir, sizeof dir, "%s/Library/Application Support/" RT_BUNDLE_ID, home && *home ? home : "/tmp");
    for (char *c = dir + 1; *c; c++)
        if (*c == '/') { *c = 0; mkdir(dir, 0755); *c = '/'; }
    mkdir(dir, 0755);
    snprintf(path, sizeof path, "%s/%s.log", dir, plat_log_name());
    bool append = getenv("CTOAD_LOG_APPEND") != NULL;
    if (!append) plat_rotate_log(path, PLAT_LOGS_KEPT);
    if (!freopen(path, append ? "a" : "w", stderr)) return;
    snprintf(g_log_path, sizeof g_log_path, "%s", path);
    fflush(stdout);
    g_parent_stdout = dup(STDOUT_FILENO);  // (plat_parent_line: RecompLauncher reads the setup step's lines there)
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

void plat_init(void) { log_to_file_without_terminal(); }

bool plat_reserve_guest(uint64_t lo, uint64_t hi) {
    // Everything readable/writable: macOS pages are 16K but the guest maps at 4K granularity.
    // Untouched pages cost nothing.
    mach_vm_address_t a = lo;
    return mach_vm_allocate(mach_task_self(), &a, hi - lo, VM_FLAGS_FIXED) == KERN_SUCCESS;
}

// The app's start-up (runtime/main.c's constructor): the window.
bool plat_reserve_guest_space(uint64_t lo, uint64_t hi) { return plat_reserve_guest(lo, hi); }

// Fresh zero pages over the whole window (the old ones are released at once).
bool plat_reset_guest(uint64_t lo, uint64_t hi) {
    mach_vm_address_t a = lo;
    return mach_vm_allocate(mach_task_self(), &a, hi - lo, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE) == KERN_SUCCESS;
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
// A shared range is anonymous VM memory (plat_share: mach_vm_allocate), and mach_vm_remap with copy=FALSE maps that
// memory at another address rather than copying it: a write through the alias is a write at the original. A Mach mapping
// covers whole pages - 16 KB on Apple Silicon, 4 KB on Intel Macs - so the alias has to sit at the same offset in its
// page as its source, and a range is rounded to the pages it touches.
extern vm_size_t vm_page_size;  // (<mach/vm_page_size.h>: the VM's page, not a hardware one)
static uint64_t page_size(void) {
    static uint64_t page;
    if (!page) page = vm_page_size ? (uint64_t)vm_page_size : (uint64_t)getpagesize();
    return page;
}
static bool inside_window(uint64_t addr, uint64_t size) {
    if (!size) return false;
    return addr >= GUEST_LO && addr + size <= GUEST_HI;
}

// Fresh anonymous pages over the range, as Linux's MAP_SHARED|MAP_ANONYMOUS|MAP_FIXED and Windows' new section: a range
// shared twice starts empty again, and the range is an object of its own for the aliases below.
bool plat_share(uint64_t addr, uint64_t size) {
    if (!inside_window(addr, size)) return false;
    uint64_t page = page_size();
    mach_vm_address_t a = addr & ~(page - 1);
    uint64_t len = ((addr + size + page - 1) & ~(page - 1)) - a;
    if (mach_vm_allocate(mach_task_self(), &a, len, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE) != KERN_SUCCESS) {
        fprintf(stderr, "[plat] share %llx+%llx: no pages\n", (unsigned long long)addr, (unsigned long long)size);
        return false;
    }
    return true;
}

bool plat_alias(uint64_t dst, uint64_t src, uint64_t size) {
    if (!inside_window(dst, size) || !inside_window(src, size)) return false;
    if (dst < src + size && src < dst + size) return false;  // (the alias is somewhere else)
    uint64_t page = page_size();
    if ((dst - src) % page) {
        fprintf(stderr, "[plat] alias %llx of %llx+%llx: they are at %llx and %llx in their %llu KB pages\n",
                (unsigned long long)dst, (unsigned long long)src, (unsigned long long)size,
                (unsigned long long)(dst % page), (unsigned long long)(src % page), (unsigned long long)(page >> 10));
        return false;
    }
    uint64_t lo = src & ~(page - 1), low = src - lo;
    uint64_t len = ((src + size + page - 1) & ~(page - 1)) - lo;
    mach_vm_address_t a = (mach_vm_address_t)(dst - low);  // (the alias's page: the source page's start, moved by dst - src)
    vm_prot_t cur = VM_PROT_NONE, max = VM_PROT_NONE;  // (VM_PROT_NONE: the source's protections)
    kern_return_t kr = mach_vm_remap(mach_task_self(), &a, len, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                                     mach_task_self(), lo, 0 /* copy: share the pages, don't copy them */, &cur, &max,
                                     VM_INHERIT_NONE);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "[plat] alias %llx of %llx+%llx: mach_vm_remap %llu KB at %llx: %d\n", (unsigned long long)dst,
                (unsigned long long)src, (unsigned long long)size, (unsigned long long)(len >> 10),
                (unsigned long long)(dst - low), (int)kr);
        return false;
    }
    return true;
}

bool plat_unalias(uint64_t dst, uint64_t size) {
    if (!inside_window(dst, size)) return false;
    uint64_t page = page_size();
    mach_vm_address_t a = dst & ~(page - 1);
    uint64_t len = ((dst + size + page - 1) & ~(page - 1)) - a;
    if (mach_vm_allocate(mach_task_self(), &a, len, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE) != KERN_SUCCESS) {
        fprintf(stderr, "[plat] unalias %llx+%llx: no fresh pages\n", (unsigned long long)dst, (unsigned long long)size);
        return false;
    }
    return true;
}

uint64_t plat_now_ns(void) {
    if (!tb.denom) mach_timebase_info(&tb);
    return mach_absolute_time() * tb.numer / tb.denom;
}

void plat_sleep_until_ns(uint64_t t) {
    if (!tb.denom) mach_timebase_info(&tb);
    mach_wait_until(t * tb.denom / tb.numer);
}

// Real-time (time-constraint) thread: exempt from the timer coalescing macOS applies to
// ordinary threads when the app isn't frontmost, which otherwise stretches 16ms waits to ~100ms.
void plat_thread_realtime(uint64_t period_ns) {
    if (!tb.denom) mach_timebase_info(&tb);
    uint64_t period = period_ns * tb.denom / tb.numer;
    thread_time_constraint_policy_data_t pol = {
        .period = (uint32_t)period,
        .computation = (uint32_t)(period / 20),
        .constraint = (uint32_t)(period / 4),
        .preemptible = 1,
    };
    thread_policy_set(pthread_mach_thread_np(pthread_self()), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&pol,
                      THREAD_TIME_CONSTRAINT_POLICY_COUNT);
}
int plat_thread_boost_begin(void) { return 0; }  // (see platform.h)
void plat_thread_boost_end(int old) { (void)old; }
void plat_thread_guest_priority(bool high) { (void)high; }


bool plat_exe_path(char *buf, size_t size) {
    uint32_t len = (uint32_t)size;
    return _NSGetExecutablePath(buf, &len) == 0;
}

void plat_exec(char *const argv[]) {
    diagnostics_session_end();  // (closed as it should: the new process starts its own)
    if (argv) { execv(argv[0], argv); return; }
    char path[4096];
    if (plat_exe_path(path, sizeof path)) execv(path, *_NSGetArgv());
}

const char *plat_symbol(uint64_t pc, uint64_t *offset) {
    Dl_info di = {0};
    if (!dladdr((void *)(uintptr_t)pc, &di) || !di.dli_sname) return NULL;
    if (offset) *offset = pc - (uint64_t)(uintptr_t)di.dli_saddr;
    return di.dli_sname;
}

uint64_t plat_process_cpu_ns(void) { return 0; }
uint64_t plat_private_bytes(void) { return 0; }
uint64_t plat_resident_bytes(void) { return 0; }
uint64_t plat_total_ram(void) { return 0; }
uint64_t plat_available_ram(void) { return 0; }
uint64_t plat_guest_bytes(void) { return 0; }
uint64_t plat_heap_bytes(void) { return 0; }
void plat_heap_histogram(void) {}
void plat_heap_check(const char *where) { (void)where; }
void plat_fatal_notice(void) {}  // (the log / terminal shows it)

void plat_print_backtrace(void) {
    void *bt[64];
    int n = backtrace(bt, 64);
    char **syms = backtrace_symbols(bt, n);
    for (int i = 0; i < n; i++) fprintf(stderr, "  %s\n", syms[i]);
}

static void crash_handler(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = ctx;
    static volatile int depth;
    if (sig == SIGABRT && depth++ > 0) { signal(SIGABRT, SIG_DFL); abort(); }  // (nested: just die - the report
                                                                               // itself aborting looped, 5.7 GB log)
    uint64_t fa = (uint64_t)si->si_addr;
    uint64_t pc = uc->uc_mcontext->__ss.__pc, lr = uc->uc_mcontext->__ss.__lr;
    if (rt_fault_watch(fa, pc)) return;
    char what[32];
    snprintf(what, sizeof what, "signal %d", sig);
    rt_fault_report(what, fa, pc, lr);
}

// (the thread's alternate signal stack freed when the thread ends - as runtime/platform/linux.c: it leaked 1 MB a thread)
static pthread_key_t altstack_key;
static pthread_once_t altstack_once = PTHREAD_ONCE_INIT;
static void altstack_free(void *p) {
    stack_t off = {.ss_flags = SS_DISABLE};
    sigaltstack(&off, NULL);
    free(p);
}
static void altstack_key_make(void) { pthread_key_create(&altstack_key, altstack_free); }

void plat_crash_handler_install(void) {
    pthread_once(&altstack_once, altstack_key_make);
    if (!pthread_getspecific(altstack_key)) {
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
    sigaction(SIGABRT, &sa, NULL);
}

// ---- child processes
#include <fcntl.h>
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
    return WIFEXITED(st) ? WEXITSTATUS(st) : 255;
}

static int rm_entry(const char *path, const struct stat *sb, int flag, struct FTW *ftw) {
    (void)sb, (void)flag, (void)ftw;
    return remove(path);
}
bool plat_remove_tree(const char *dir) { return nftw(dir, rm_entry, 16, FTW_DEPTH | FTW_PHYS) == 0; }

void plat_sample_this_thread(uint64_t now_ms) { (void)now_ms; }  // (Windows only)
// (the Vulkan backend's quick exit - runtime/nvn/vulkan/device.c; the Metal one quits through exit()'s handlers)
void vk_exit_now(void) { diagnostics_session_end(); exit(0); }
