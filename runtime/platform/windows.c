// Windows host layer (runtime/platform.h).
#include <windows.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <process.h>
#include <psapi.h>
#include <shellapi.h>
#include <timeapi.h>
#include <io.h>
#include <signal.h>

#include "../diagnostics.h"
#include "../platform.h"
#include "../rt.h"  // (GUEST / HEAP addresses: plat_mem_map_log)

// ---- guest address space
// The window's reservation, its commits, shared pages and aliases are runtime/platform/windows_mem.c
// (its own file: tests/win_alias_test.c compiles that on a Linux host). These are what is left of the window here.
extern uint64_t g_lo, g_hi;   // the window's bounds (windows_mem.c)
extern bool g_report_crashes;  // the crash handler is installed (windows_mem.c's vectored handler asks)

// ---- time
static LARGE_INTEGER qpf;

uint64_t plat_now_ns(void) {
    if (!qpf.QuadPart) QueryPerformanceFrequency(&qpf);
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (uint64_t)((unsigned __int128)t.QuadPart * 1000000000u / (uint64_t)qpf.QuadPart);
}

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x2
#endif

void plat_sleep_until_ns(uint64_t t) {
    static __thread HANDLE timer;
    if (!timer) {
        timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer) timer = CreateWaitableTimerExW(NULL, NULL, 0, TIMER_ALL_ACCESS);
    }
    for (;;) {
        uint64_t now = plat_now_ns();
        if (now >= t) return;
        uint64_t left = t - now;
        if (left < 200000) { YieldProcessor(); continue; }  // last 0.2 ms: spin (timer slack)
        LARGE_INTEGER due = {.QuadPart = -(LONGLONG)((left - 100000) / 100)};  // relative, 100 ns units
        if (!timer || !SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) { Sleep(1); continue; }
        WaitForSingleObject(timer, INFINITE);
    }
}

void plat_thread_realtime(uint64_t period_ns) {
    (void)period_ns;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
}
int plat_thread_boost_begin(void) {
    int old = GetThreadPriority(GetCurrentThread());
    if (old != THREAD_PRIORITY_ERROR_RETURN && old < THREAD_PRIORITY_TIME_CRITICAL)
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    return old;
}
void plat_thread_guest_priority(bool high) {
    SetThreadPriority(GetCurrentThread(), high ? THREAD_PRIORITY_ABOVE_NORMAL : THREAD_PRIORITY_NORMAL);
}
void plat_thread_boost_end(int old) {
    if (old != THREAD_PRIORITY_ERROR_RETURN && old < THREAD_PRIORITY_TIME_CRITICAL) SetThreadPriority(GetCurrentThread(), old);
}

// ---- process
// Release builds are GUI-subsystem executables (no console window): stdout / stderr go to CaptainToadRecomp.log next to the
// exe, and a fatal error shows a message box (plat_fatal_notice) instead of vanishing. Processes started by this one
// (a re-exec for a fresh address layout) append to the same log.
static char g_log_path[MAX_PATH];
const char *plat_log_path(void) { return g_log_path; }

// Started by a launcher (RecompLauncher), stderr is the launcher's pipe. Before 2026-11-20 nothing was written to the
// file then: crash reports had no log and no reason, no message box came up, and the launcher attached the shader
// preparation's log instead (#115). Now the log goes to the file as without a console, and a thread passes what is
// written on to the launcher's pipe (log_forward). The file is written first, so a crash report reads every line.
// CTOAD_LOG_PIPE_ONLY=1 restores the old way (the pipe only).
static HANDLE g_forward_to = INVALID_HANDLE_VALUE, g_forward_from = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_forward_lock;

static void log_forward_now(void) {  // (what the file got since the last call, to the launcher's pipe)
    if (g_forward_from == INVALID_HANDLE_VALUE) return;
    EnterCriticalSection(&g_forward_lock);
    static char buf[16384];
    DWORD got = 0, put = 0;
    while (g_forward_to != INVALID_HANDLE_VALUE && ReadFile(g_forward_from, buf, sizeof buf, &got, NULL) && got) {
        if (!WriteFile(g_forward_to, buf, got, &put, NULL)) {  // (the launcher stopped reading: the file goes on alone)
            CloseHandle(g_forward_to);
            g_forward_to = INVALID_HANDLE_VALUE;
        }
    }
    LeaveCriticalSection(&g_forward_lock);
}

static unsigned __stdcall log_forward(void *arg) {
    (void)arg;
    for (;;) {
        log_forward_now();
        if (g_forward_to == INVALID_HANDLE_VALUE) return 0;
        Sleep(50);
    }
}

static void log_forward_at_exit(void) { log_forward_now(); }

static int g_parent_stdout = -1;  // (the stdout this process was given, before it went into the log)

void plat_parent_line(const char *line) {
    if (g_parent_stdout < 0) {  // (stdout as given: a console, or not moved)
        printf("%s\n", line);
        fflush(stdout);
        return;
    }
    fprintf(stderr, "%s\n", line);  // (the log)
    char buf[1100];
    int n = snprintf(buf, sizeof buf, "%s\n", line);
    if (n > (int)sizeof buf - 1) n = (int)sizeof buf - 1;
    if (n > 0 && _write(g_parent_stdout, buf, (unsigned)n) < 0) {}
}

static void log_to_file_without_console(void) {
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    bool piped = false;
    if (err && err != INVALID_HANDLE_VALUE) {
        // A console, or a file a parent gave us (the shader preparation's log): as it is. A pipe: file + forwarding,
        // unless this is a process started again by one that forwards already (CTOAD_LOG_APPEND: it appends to the
        // file the first one passes on).
        // RecompLauncher's Play gives the game a file of its own (its game-output log), not a pipe: the same then, or
        // the game's own log - what its crash report attaches - stayed as the last run without the launcher left it
        // (seen 2026-11-21, launcher 0.90: CaptainToadRecomp.log untouched by a whole played session).
        DWORD type = GetFileType(err);
        bool launcher_file = type == FILE_TYPE_DISK && getenv("RECOMPLAUNCHER") && !getenv("CTOAD_LOG_APPEND");
        if ((type != FILE_TYPE_PIPE && !launcher_file) || getenv("CTOAD_LOG_PIPE_ONLY")) return;
        if (!getenv("CTOAD_LOG_APPEND") &&
            !DuplicateHandle(GetCurrentProcess(), err, GetCurrentProcess(), &g_forward_to, 0, FALSE, DUPLICATE_SAME_ACCESS))
            return;
        piped = true;
    }
    char exe[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, exe, sizeof exe);
    if (!n || n >= sizeof exe) return;
    char *slash = strrchr(exe, '\\');
    if (slash) slash[1] = 0;
    snprintf(g_log_path, sizeof g_log_path, "%s%s.log", exe, plat_log_name());
    bool append = getenv("CTOAD_LOG_APPEND") != NULL;
    if (piped) {  // (a failed freopen closes stderr: with a pipe there is something to lose, so try the file first)
        FILE *probe = fopen(g_log_path, "ab");
        if (!probe) {
            g_log_path[0] = 0;
            if (g_forward_to != INVALID_HANDLE_VALUE) CloseHandle(g_forward_to), g_forward_to = INVALID_HANDLE_VALUE;
            return;
        }
        fclose(probe);
    }
    if (!append) {  // (the last sessions' logs kept: a player who restarts after a freeze still has the log of the freeze)
        char prev[MAX_PATH + 16];
        snprintf(prev, sizeof prev, "%s%s.previous.log", exe, plat_log_name());
        remove(prev);  // (1.0's single previous log: now name.1.log ... name.4.log)
        plat_rotate_log(g_log_path, PLAT_LOGS_KEPT);
    }
    if (!freopen(g_log_path, append ? "ab" : "wb", stderr)) { g_log_path[0] = 0; return; }
    setvbuf(stderr, NULL, _IONBF, 0);
    fflush(stdout);
    g_parent_stdout = _dup(_fileno(stdout));  // (plat_parent_line: RecompLauncher reads the setup step's lines there)
    if (g_parent_stdout >= 0) SetHandleInformation((HANDLE)_get_osfhandle(g_parent_stdout), HANDLE_FLAG_INHERIT, 0);
    _dup2(_fileno(stderr), _fileno(stdout));
    _putenv("CTOAD_LOG_APPEND=1");
    if (g_forward_to != INVALID_HANDLE_VALUE) {
        wchar_t wpath[MAX_PATH];
        if (MultiByteToWideChar(CP_ACP, 0, g_log_path, -1, wpath, MAX_PATH))
            g_forward_from = CreateFileW(wpath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (g_forward_from == INVALID_HANDLE_VALUE) {
            CloseHandle(g_forward_to);
            g_forward_to = INVALID_HANDLE_VALUE;
            return;
        }
        InitializeCriticalSection(&g_forward_lock);
        atexit(log_forward_at_exit);
        HANDLE t = (HANDLE)_beginthreadex(NULL, 64 << 10, log_forward, NULL, 0, NULL);
        if (t) CloseHandle(t);
        fprintf(stderr, "[log] started with a piped output (a launcher): this file is written and passed on to it\n");
    }
}

// The recompiled game code is compiled on this PC for the CPU it has (runtime/gamelib.c: AVX2 as built, or AVX /
// SSE4.2 / baseline on older CPUs, with an id of its own), so any x86-64 CPU runs it: nothing to refuse, only noted.
static void require_cpu(void) {
    extern const char *gamelib_cpu_name(void);
    fprintf(stderr, "[cpu] game code target: %s\n", gamelib_cpu_name());
}

// Heap corruption ends the process from inside the heap (0xC0000374), with no exception to report and often long
// after the write that did it: CTOAD_HEAPCHECK=1 validates the heap at these checks and stops at the first
// that finds it broken (slow).
void rt_fatal_trace(void) __attribute__((noreturn));  // runtime/dispatch.c
uint64_t plat_process_cpu_ns(void) {
    FILETIME c, e, k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return 0;
    uint64_t kt = ((uint64_t)k.dwHighDateTime << 32) | k.dwLowDateTime, ut = ((uint64_t)u.dwHighDateTime << 32) | u.dwLowDateTime;
    return (kt + ut) * 100;
}

uint64_t plat_private_bytes(void) {
    PROCESS_MEMORY_COUNTERS_EX m = {.cb = sizeof m};
    return K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&m, sizeof m) ? m.PrivateUsage : 0;
}

uint64_t plat_resident_bytes(void) {
    PROCESS_MEMORY_COUNTERS m = {.cb = sizeof m};
    return K32GetProcessMemoryInfo(GetCurrentProcess(), &m, sizeof m) ? m.WorkingSetSize : 0;
}

uint64_t plat_total_ram(void) {
    MEMORYSTATUSEX m = {.dwLength = sizeof m};
    return GlobalMemoryStatusEx(&m) ? m.ullTotalPhys : 0;
}
uint64_t plat_available_ram(void) {
    MEMORYSTATUSEX m = {.dwLength = sizeof m};
    return GlobalMemoryStatusEx(&m) ? m.ullAvailPhys : 0;
}

uint64_t plat_heap_bytes(void) {  // (committed in the process's heaps: malloc, and drivers' own heaps)
    HANDLE h[64];
    DWORD n = GetProcessHeaps(64, h);
    uint64_t sum = 0;
    for (DWORD i = 0; i < n && i < 64; i++) {
        HEAP_SUMMARY s = {.cb = sizeof s};
        if (HeapSummary(h[i], 0, &s)) sum += s.cbCommitted;
    }
    return sum;
}

// CTOAD_HEAP_HIST=<frame>: the allocated blocks of the process's heaps by size (the sizes holding the most bytes): a
// leak shows as many blocks of one size
void plat_heap_histogram(void) {
    enum { N = 1 << 14 };
    static struct { uint64_t size, count; } tab[N];
    memset(tab, 0, sizeof tab);
    HANDLE h[64];
    DWORD nh = GetProcessHeaps(64, h);
    uint64_t blocks = 0, bytes = 0, other = 0;
    for (DWORD i = 0; i < nh && i < 64; i++) {
        if (!HeapLock(h[i])) continue;
        PROCESS_HEAP_ENTRY e = {0};
        while (HeapWalk(h[i], &e)) {
            if (!(e.wFlags & PROCESS_HEAP_ENTRY_BUSY)) continue;
            uint64_t sz = e.cbData;
            blocks++, bytes += sz;
            uint32_t s = (uint32_t)((sz * 0x9E3779B97F4A7C15ull) >> 50) & (N - 1), probes = 0;
            while (tab[s].count && tab[s].size != sz && ++probes < N) s = (s + 1) & (N - 1);
            if (probes >= N) { other += sz; continue; }
            tab[s].size = sz, tab[s].count++;
        }
        HeapUnlock(h[i]);
    }
    fprintf(stderr, "[heap] %d heaps, %llu blocks, %llu MB (sizes not counted: %llu MB); most bytes:\n", (int)nh,
            (unsigned long long)blocks, (unsigned long long)(bytes >> 20), (unsigned long long)(other >> 20));
    for (int k = 0; k < 16; k++) {
        int best = -1;
        for (int s = 0; s < N; s++)
            if (tab[s].count && (best < 0 || tab[s].size * tab[s].count > tab[best].size * tab[best].count)) best = s;
        if (best < 0) break;
        fprintf(stderr, "[heap]   %llu bytes x %llu = %llu MB\n", (unsigned long long)tab[best].size,
                (unsigned long long)tab[best].count, (unsigned long long)(tab[best].size * tab[best].count >> 20));
        tab[best].count = 0;
    }
}

uint64_t plat_guest_bytes(void) {  // (the committed regions of the window)
    uint64_t sum = 0;
    MEMORY_BASIC_INFORMATION mi;
    for (uint64_t a = g_lo; a < g_hi && VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi); a = (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize)
        if (mi.State == MEM_COMMIT) sum += mi.RegionSize;
    return sum;
}

// A thread whose stack is only reserved: its pages are committed as it grows into them. (winpthreads' pthread_create
// passes the stack size to _beginthreadex as the size to commit: each guest thread's 256 MB stack (kernel.c) was 256 MB
// of committed memory up front - ~40 threads, ~10 GB, nearly all never touched; #99, an 8 GB PC.) Returns the thread's
// handle (plat_thread_join), NULL if it could not start.
typedef struct { void *(*fn)(void *); void *arg; } ThreadStart;
static unsigned __stdcall reserved_thread_main(void *p) {
    ThreadStart s = *(ThreadStart *)p;
    free(p);
    s.fn(s.arg);
    return 0;
}
void *plat_thread_start_reserved(void *(*fn)(void *), void *arg, uint64_t stack) {
    ThreadStart *s = malloc(sizeof *s);
    s->fn = fn, s->arg = arg;
    uintptr_t h = _beginthreadex(NULL, (unsigned)stack, reserved_thread_main, s, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!h) free(s);
    return (void *)h;
}
void plat_thread_join(void *h) {
    WaitForSingleObject((HANDLE)h, INFINITE);
    CloseHandle((HANDLE)h);
}

// (tests, CTOAD_MEM_TRACE) What the committed memory is made of, into the log: the guest window (and its heap), the
// process's heaps (malloc), other private allocations (the largest by allocation, e.g. a driver's), and mapped views.
void plat_mem_map_log(void) {
    enum { TOP = 10 };
    struct { uint64_t base, bytes; } top[TOP] = {{0}};
    uint64_t guest = 0, heap = 0, other = 0, mapped = 0, image = 0, cur_base = 0, cur = 0;
    MEMORY_BASIC_INFORMATION mi;
    for (uint64_t a = 0x10000; VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi); a = (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize) {
        uint64_t b = (uint64_t)(uintptr_t)mi.BaseAddress, ab = (uint64_t)(uintptr_t)mi.AllocationBase;
        if (ab != cur_base || mi.State == MEM_FREE) {  // (one allocation ends: into the top list)
            for (int i = 0; cur && i < TOP; i++)
                if (cur > top[i].bytes) {
                    memmove(&top[i + 1], &top[i], (TOP - 1 - i) * sizeof top[0]);
                    top[i].base = cur_base, top[i].bytes = cur;
                    break;
                }
            cur_base = ab, cur = 0;
        }
        if (mi.State != MEM_COMMIT) continue;
        if (mi.Type == MEM_MAPPED) { mapped += mi.RegionSize; continue; }
        if (mi.Type == MEM_IMAGE) { image += mi.RegionSize; continue; }
        if (b >= g_lo && b < g_hi) {
            guest += mi.RegionSize;
            uint64_t lo = b > HEAP_BASE ? b : HEAP_BASE, hi = b + mi.RegionSize < HEAP_BASE + HEAP_MAX ? b + mi.RegionSize : HEAP_BASE + HEAP_MAX;
            if (hi > lo) heap += hi - lo;  // (a region can start below the heap: count the overlap)
            continue;
        }
        other += mi.RegionSize;
        cur += mi.RegionSize;
    }
    uint64_t heaps = plat_heap_bytes();
    fprintf(stderr, "[memmap] private %llu MB: guest window %llu (heap %llu), other %llu (process heaps %llu); mapped %llu, images %llu\n",
        (unsigned long long)(plat_private_bytes() >> 20), (unsigned long long)(guest >> 20), (unsigned long long)(heap >> 20),
        (unsigned long long)(other >> 20), (unsigned long long)(heaps >> 20), (unsigned long long)(mapped >> 20),
        (unsigned long long)(image >> 20));
    char line[512];
    int n = snprintf(line, sizeof line, "[memmap] largest other:");
    for (int i = 0; i < TOP && top[i].bytes && n < (int)sizeof line - 40; i++)
        n += snprintf(line + n, sizeof line - n, " %llx:%llu", (unsigned long long)top[i].base, (unsigned long long)(top[i].bytes >> 20));
    LOG("%s MB\n", line);
}

void plat_heap_check(const char *where) {
    static int on = -1;
    if (on < 0) on = getenv("CTOAD_HEAPCHECK") != NULL;
    if (on && !HeapValidate(GetProcessHeap(), 0, NULL)) {
        fprintf(stderr, "FATAL: heap corrupted (found at %s)\n", where);
        rt_fatal_trace();
    }
}

// Fatal error (rt_fatal_trace): the last FATAL / exception line of the log in a message box, when there is no console.
void plat_fatal_notice(void) {
    if (!g_log_path[0]) return;
    fflush(stderr);
    log_forward_now();  // (a launcher gets the fatal lines before the box waits)
    static char text[2600];  // (the reason, what to try and the error line: runtime/diagnostics.c)
    diagnostics_fatal_text(text, sizeof text);
    size_t l = strlen(text);
    snprintf(text + l, sizeof text - l, "\n\nLog: %s", g_log_path);
    diagnostics_fatal_dialog(text);
}

void plat_init(void) {
    log_to_file_without_console();
    require_cpu();
    _fmode = _O_BINARY;  // fopen/open default to binary (the runtime's "r"/"w" files are binary or LF text)
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
    SetConsoleOutputCP(CP_UTF8);
    // CTOAD_AFFINITY=<mask> (tests): only these logical processors, as on a CPU with fewer cores (0x55: 4 cores, 0x5: 2)
    const char *affinity = getenv("CTOAD_AFFINITY");
    if (affinity) {
        DWORD_PTR mask = (DWORD_PTR)strtoull(affinity, NULL, 0);
        if (!SetProcessAffinityMask(GetCurrentProcess(), mask))
            fprintf(stderr, "[cpu] could not set affinity %s (Windows error %lu)\n", affinity, (unsigned long)GetLastError());
        else fprintf(stderr, "[cpu] affinity 0x%llx\n", (unsigned long long)mask);
    }
    timeBeginPeriod(1);  // 1 ms Sleep / condition-variable timeouts (default 15.6 ms)
    // Opt out of EcoQoS and of Windows 11 ignoring the timer resolution while the window is occluded.
    PROCESS_POWER_THROTTLING_STATE pt = {
        .Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION,
        .ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION,
        .StateMask = 0,
    };
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof pt);
}

bool plat_exe_path(char *buf, size_t size) {
    DWORD n = GetModuleFileNameA(NULL, buf, (DWORD)size);
    return n > 0 && n < size;
}

// Quote one argument the way CommandLineToArgvW / the CRT parse it back.
static void append_arg(char *out, size_t cap, const char *a) {
    size_t n = strlen(out);
    bool q = !*a || strpbrk(a, " \t\"") != NULL;
    if (n && n + 1 < cap) out[n++] = ' ';
    if (q && n + 1 < cap) out[n++] = '"';
    for (const char *p = a; *p; p++) {
        int bs = 0;
        while (*p == '\\') { bs++; p++; }
        int reps = !*p ? (q ? 2 * bs : bs) : *p == '"' ? 2 * bs + 1 : bs;
        for (int i = 0; i < reps && n + 1 < cap; i++) out[n++] = '\\';
        if (!*p) break;
        if (n + 1 < cap) out[n++] = *p;
    }
    if (q && n + 1 < cap) out[n++] = '"';
    out[n] = 0;
}

// No exec() on Windows: start the new process with the same console / standard handles and stand in for it until it
// ends (its exit code becomes ours). A job object takes it down with this process: whoever started us (a script's
// kill, a closed console) stops the game, not just this stand-in - exiting at once left the game running unseen.
// (The job is given at creation, not by starting the process suspended and assigning it: see spawn_child.)
#ifndef PROC_THREAD_ATTRIBUTE_JOB_LIST
#define PROC_THREAD_ATTRIBUTE_JOB_LIST 0x0002000D
#endif
void plat_exec(char *const argv[]) {
    diagnostics_session_end();  // (closed as it should: the new process starts its own)
    PROCESS_INFORMATION pi;
    BOOL ok = FALSE;
    fflush(stdout);
    fflush(stderr);
    static wchar_t wcmd[32768];
    if (!argv) {
        wcsncpy(wcmd, GetCommandLineW(), 32767);
        wcmd[32767] = 0;
    } else {
        static char cmd[32768];
        cmd[0] = 0;
        for (int i = 0; argv[i]; i++) append_arg(cmd, sizeof cmd, argv[i]);
        MultiByteToWideChar(CP_UTF8, 0, cmd, -1, wcmd, 32768);
    }
    HANDLE job = CreateJobObjectW(NULL, NULL);  // (kept open until we exit: closing it kills the job's processes)
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE};
    if (job && !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li)) { CloseHandle(job); job = NULL; }
    STARTUPINFOEXW six = {.StartupInfo = {.cb = sizeof six}};
    SIZE_T size = 0;
    if (job) {
        InitializeProcThreadAttributeList(NULL, 1, 0, &size);
        six.lpAttributeList = size ? (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(size) : NULL;
        if (!six.lpAttributeList || !InitializeProcThreadAttributeList(six.lpAttributeList, 1, 0, &size) ||
            !UpdateProcThreadAttribute(six.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof job, NULL, NULL)) {
            free(six.lpAttributeList);
            six.lpAttributeList = NULL;
        }
    }
    if (six.lpAttributeList)
        ok = CreateProcessW(NULL, wcmd, NULL, NULL, TRUE, EXTENDED_STARTUPINFO_PRESENT, NULL, NULL, &six.StartupInfo, &pi);
    if (!ok) {
        STARTUPINFOW si = {.cb = sizeof si};
        ok = CreateProcessW(NULL, wcmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    }
    if (six.lpAttributeList) {
        DeleteProcThreadAttributeList(six.lpAttributeList);
        free(six.lpAttributeList);
    }
    if (!ok) return;
    CloseHandle(pi.hThread);
    // (this process only waits from here on: its memory given back to Windows - #206, the waiting process showed 3.2 GB
    // in Task Manager beside the game; what it touches again comes back from the page file)
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    log_forward_now();  // (the new process appended to our log; ExitProcess skips atexit)
    ExitProcess(code);
}

// ---- diagnostics
// DLL frames are named module+offset; frames in our own executable are left to the caller, which maps
// them to guest functions (runtime/dispatch.c) - mingw builds carry DWARF, not PDB symbols.
const char *plat_symbol(uint64_t pc, uint64_t *offset) {
    static __thread char name[MAX_PATH];
    HMODULE m;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)(uintptr_t)pc, &m))
        return NULL;
    if (m == GetModuleHandleA(NULL)) return NULL;
    char path[MAX_PATH];
    if (!GetModuleFileNameA(m, path, sizeof path)) return NULL;
    const char *b = strrchr(path, '\\');
    snprintf(name, sizeof name, "%s", b ? b + 1 : path);
    if (offset) *offset = pc - (uint64_t)(uintptr_t)m;
    return name;
}

const char *rt_host_fn_name(uint64_t pc, uint64_t *offset);  // runtime/dispatch.c

void plat_print_backtrace(void) {
    void *bt[64];
    USHORT n = RtlCaptureStackBackTrace(0, 64, bt, NULL);
    uint64_t exe = (uint64_t)(uintptr_t)GetModuleHandleA(NULL);
    for (int i = 0; i < n; i++) {
        uint64_t pc = (uint64_t)(uintptr_t)bt[i], off = 0;
        const char *s = rt_host_fn_name(pc, &off);  // (game functions first: the OS can only name ctoad_game.dll as a whole)
        if (!s) s = plat_symbol(pc, &off);
        if (s) fprintf(stderr, "  #%-2d %016llx %s+%llx\n", i, (unsigned long long)pc, s, (unsigned long long)off);
        else fprintf(stderr, "  #%-2d %016llx CaptainToadRecomp+%llx\n", i, (unsigned long long)pc,
                     (unsigned long long)(pc - exe));
    }
}

static LONG WINAPI unhandled_filter(EXCEPTION_POINTERS *ep) {
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    uint64_t fa = er->NumberParameters >= 2 ? er->ExceptionInformation[1] : 0;
    char what[48];
    snprintf(what, sizeof what, "exception %08lx", er->ExceptionCode);
    // x64 has no link register: report the return address on top of the stack (valid at function entry).
    uint64_t lr = 0;
    MEMORY_BASIC_INFORMATION mi;
    if (VirtualQuery((void *)(uintptr_t)ep->ContextRecord->Rsp, &mi, sizeof mi) && mi.State == MEM_COMMIT)
        lr = *(uint64_t *)(uintptr_t)ep->ContextRecord->Rsp;
    rt_fault_report(what, fa, ep->ContextRecord->Rip, lr);
}

// abort() and the C runtime's invalid-parameter check end the process with a fast fail (0xC0000409) that no exception
// filter sees: report those as well (rt_fatal_trace puts SIGABRT back to the default before its own abort)
static void abort_handler(int sig) {
    (void)sig;
    fprintf(stderr, "\n*** abort()\n");
    rt_fatal_trace();
}
static void invalid_parameter(const wchar_t *expr, const wchar_t *fn, const wchar_t *file, unsigned line, uintptr_t r) {
    (void)expr, (void)fn, (void)file, (void)line, (void)r;  // (all NULL in the release C runtime)
    fprintf(stderr, "\n*** C runtime: invalid parameter\n");
    rt_fatal_trace();
}

void plat_crash_handler_install(void) {
    ULONG guarantee = 64 << 10;  // room for the report after a stack overflow
    SetThreadStackGuarantee(&guarantee);
    if (g_report_crashes) return;
    g_report_crashes = true;
    SetUnhandledExceptionFilter(unhandled_filter);
    signal(SIGABRT, abort_handler);
    _set_invalid_parameter_handler(invalid_parameter);
}

// ---- POSIX shims (win_compat.h)
static ssize_t prw(int fd, void *buf, size_t n, off_t off, bool write) {
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    if (h == INVALID_HANDLE_VALUE) return -1;
    size_t done = 0;
    while (done < n) {
        OVERLAPPED ov = {0};
        uint64_t o = (uint64_t)off + done;
        ov.Offset = (DWORD)o;
        ov.OffsetHigh = (DWORD)(o >> 32);
        DWORD chunk = n - done > 0x40000000 ? 0x40000000 : (DWORD)(n - done), got = 0;
        BOOL ok = write ? WriteFile(h, (const char *)buf + done, chunk, &got, &ov)
                        : ReadFile(h, (char *)buf + done, chunk, &got, &ov);
        if (!ok) {
            if (GetLastError() == ERROR_HANDLE_EOF) break;
            return done ? (ssize_t)done : -1;
        }
        if (!got) break;
        done += got;
    }
    return (ssize_t)done;
}
ssize_t pread(int fd, void *buf, size_t n, off_t off) { return prw(fd, buf, n, off, false); }
ssize_t pwrite(int fd, const void *buf, size_t n, off_t off) { return prw(fd, (void *)buf, n, off, true); }

// ---- child processes
// Control Flow Guard off for one child (plat_spawn_no_cfg), as a process mitigation policy: it wins over a system-wide
// Exploit protection setting, which the exe's header (tools/pe_no_cfg.py) does not. The generator needs it: unicorn
// longjmps out of the code it generated, which CFG ends as an attack (0xC0000409) - LAS Recomp #337.
#ifndef PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY
#define PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY 0x00020007
#endif
#ifndef PROC_THREAD_ATTRIBUTE_JOB_LIST
#define PROC_THREAD_ATTRIBUTE_JOB_LIST 0x0002000D
#endif
#ifndef PROCESS_CREATION_MITIGATION_POLICY_CONTROL_FLOW_GUARD_ALWAYS_OFF
#define PROCESS_CREATION_MITIGATION_POLICY_CONTROL_FLOW_GUARD_ALWAYS_OFF (0x00000002ull << 40)
#endif
static PlatProc spawn_child(const char *const argv[], const char *log_path, bool append_log, unsigned long *no_cfg);

PlatProc plat_spawn(const char *const argv[], const char *log_path, bool append_log) {
    return spawn_child(argv, log_path, append_log, NULL);
}

PlatProc plat_spawn_no_cfg(const char *const argv[], const char *log_path, bool append_log, unsigned long *error) {
    unsigned long e = 0;
    PlatProc p = spawn_child(argv, log_path, append_log, &e);
    if (error) *error = e;
    return p;
}

// no_cfg: NULL = a plain start; else *no_cfg = 0 when the child runs with CFG off, or the error that prevented it (then
// it is started without the policy)
static PlatProc spawn_child(const char *const argv[], const char *log_path, bool append_log, unsigned long *no_cfg) {
    static __thread char cmd[32768];
    cmd[0] = 0;
    for (int i = 0; argv[i]; i++) append_arg(cmd, sizeof cmd, argv[i]);
    static __thread wchar_t wcmd[32768], wlog[MAX_PATH];
    MultiByteToWideChar(CP_UTF8, 0, cmd, -1, wcmd, 32768);
    MultiByteToWideChar(CP_UTF8, 0, log_path ? log_path : "NUL", -1, wlog, MAX_PATH);
    SECURITY_ATTRIBUTES sa = {.nLength = sizeof sa, .bInheritHandle = TRUE};
    HANDLE log = CreateFileW(wlog, append_log ? FILE_APPEND_DATA : GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             &sa, append_log ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (log == INVALID_HANDLE_VALUE) return 0;
    STARTUPINFOW si = {.cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES, .hStdInput = NULL, .hStdOutput = log,
                       .hStdError = log};
    PROCESS_INFORMATION pi;
    // CreateProcess doesn't resolve relative paths written with '/' (e.g. a helper under tools/): pass the program
    // as a full path, like posix_spawn takes it as given
    static __thread wchar_t wprog[MAX_PATH], wfull[MAX_PATH];
    MultiByteToWideChar(CP_UTF8, 0, argv[0], -1, wprog, MAX_PATH);
    for (wchar_t *p = wprog; *p; p++) if (*p == L'/') *p = L'\\';
    const wchar_t *app = GetFullPathNameW(wprog, MAX_PATH, wfull, NULL) ? wfull : NULL;
    // Every child in one job that ends with this process (a compiler's own children too: no leftovers on quit). The job
    // is given at creation (PROC_THREAD_ATTRIBUTE_JOB_LIST), so the child starts running normally: creating children
    // suspended and resuming them later - with a mitigation policy changed - is what Windows Defender's behaviour
    // model takes for process injection (Trojan:Win32/Bearfoos.A!ml on the shader preparation's start, 2026-11-11).
    static HANDLE job;
    if (!job && (job = CreateJobObjectW(NULL, NULL))) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {0};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
    }
    BOOL ok = FALSE;
    if (no_cfg) *no_cfg = ERROR_NOT_SUPPORTED;
    for (int attempt = 0; !ok && attempt < 3; attempt++) {
        // attempt 0: the job (and CFG off where asked); 1: the job only; 2: neither (older Windows)
        bool with_job = job && attempt < 2, with_policy = no_cfg && attempt == 0;
        if (attempt == 1 && !no_cfg) continue;  // (the same as attempt 0)
        STARTUPINFOEXW six = {.StartupInfo = si};
        six.StartupInfo.cb = sizeof six;
        DWORD64 policy[2] = {PROCESS_CREATION_MITIGATION_POLICY_CONTROL_FLOW_GUARD_ALWAYS_OFF, 0};
        int nattr = with_job + with_policy;
        SIZE_T size = 0;
        if (nattr) {
            InitializeProcThreadAttributeList(NULL, nattr, 0, &size);
            six.lpAttributeList = size ? (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(size) : NULL;
            bool set = six.lpAttributeList && InitializeProcThreadAttributeList(six.lpAttributeList, nattr, 0, &size);
            if (set && with_job)
                set = UpdateProcThreadAttribute(six.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof job, NULL, NULL);
            if (set && with_policy)
                set = UpdateProcThreadAttribute(six.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, policy,
                                                sizeof policy, NULL, NULL);
            if (!set) {
                if (with_policy) *no_cfg = GetLastError();
                if (six.lpAttributeList) DeleteProcThreadAttributeList(six.lpAttributeList);
                free(six.lpAttributeList);
                continue;
            }
        }
        ok = CreateProcessW(app, wcmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | (nattr ? EXTENDED_STARTUPINFO_PRESENT : 0),
                            NULL, NULL, &six.StartupInfo, &pi);
        if (with_policy) *no_cfg = ok ? 0 : GetLastError();  // (older Windows: ERROR_INVALID_PARAMETER; or a policy refuses it)
        if (six.lpAttributeList) {
            DeleteProcThreadAttributeList(six.lpAttributeList);
            free(six.lpAttributeList);
        }
    }
    if (!ok) fprintf(stderr, "[plat] could not start %s (error %lu)\n", argv[0], GetLastError());
    CloseHandle(log);
    if (!ok) return 0;
    CloseHandle(pi.hThread);
    return (PlatProc)pi.hProcess;
}

void plat_proc_kill(PlatProc p) {  // (what it started ends with this process: the job above)
    TerminateProcess((HANDLE)p, 255);
    WaitForSingleObject((HANDLE)p, INFINITE);
    CloseHandle((HANDLE)p);
}

int plat_proc_wait(PlatProc p, bool block) {
    HANDLE h = (HANDLE)p;
    DWORD w = WaitForSingleObject(h, block ? INFINITE : 0);
    if (w == WAIT_TIMEOUT) return -1;
    if (w != WAIT_OBJECT_0) return 255;  // (not a process we can wait for: ended as far as the caller is concerned)
    DWORD code = 255;
    GetExitCodeProcess(h, &code);
    if (code >= 0xC0000000u) {  // (a crash's NTSTATUS: which one, in the log - "exit 255" alone said nothing)
        const char *what = code == 0xC0000005u ? "access violation" : code == 0xC0000017u || code == 0xC000012Du ? "out of memory" :
                           code == 0xC00000FDu ? "stack overflow" : code == 0xC0000409u ? "stack buffer overrun / abort" :
                           code == 0xC000001Du ? "illegal instruction" : code == 0xC0000374u ? "heap corruption" : "a crash";
        LOG("[proc] process %lu ended with %#lx (%s)\n", (unsigned long)GetProcessId(h), (unsigned long)code, what);
    }
    CloseHandle(h);
    return code > 255 ? 255 : (int)code;  // (a crash's NTSTATUS, e.g. 0xC0000409, is not "still running" (-1))
}

bool plat_remove_tree(const char *dir) {
    // SHFileOperation wants a double-NUL-terminated path with backslashes
    static __thread wchar_t w[MAX_PATH + 2];
    int n = MultiByteToWideChar(CP_UTF8, 0, dir, -1, w, MAX_PATH);
    if (n <= 1) return false;
    w[n] = 0;
    for (wchar_t *p = w; *p; p++) if (*p == L'/') *p = L'\\';
    SHFILEOPSTRUCTW op = {.wFunc = FO_DELETE, .pFrom = w, .fFlags = FOF_NO_UI};
    return SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
}

// End the process at once, skipping DLL teardown (from an atexit handler, after flushing). Exit status 0.
void plat_terminate(void) { diagnostics_session_end(); TerminateProcess(GetCurrentProcess(), 0); }

// CTOAD_SAMPLE=<file> (profiling): from the first plat_sample_this_thread() call, every thread of the process is
// sampled ~1000 times a second - its instruction pointer and up to 7 callers (unwound through the modules' unwind
// tables) - into <file> as records of 10 u64: time in ms on the caller's clock (now_ms), the thread id (the caller's
// with bit 32 set), then 8 addresses (0: none). <file>.modules lists the modules (base, size, path) for resolving.
#include <tlhelp32.h>
static DWORD sample_tid;
static int64_t sample_clock;  // (caller's clock - GetTickCount64)
static FILE *sample_out;
static void sample_modules(void) {
    char path[1024];
    snprintf(path, sizeof path, "%s.modules", getenv("CTOAD_SAMPLE"));
    FILE *m = fopen(path, "w");
    HMODULE mods[512];
    DWORD need = 0;
    if (m && EnumProcessModules(GetCurrentProcess(), mods, sizeof mods, &need))
        for (DWORD i = 0; i < need / sizeof *mods && i < 512; i++) {
            MODULEINFO mi;
            char name[MAX_PATH];
            if (GetModuleInformation(GetCurrentProcess(), mods[i], &mi, sizeof mi) && GetModuleFileNameA(mods[i], name, sizeof name))
                fprintf(m, "%llx %lx %s\n", (unsigned long long)(uintptr_t)mi.lpBaseOfDll, (unsigned long)mi.SizeOfImage, name);
        }
    if (m) fclose(m);
    snprintf(path, sizeof path, "%s.funcs", getenv("CTOAD_SAMPLE"));
    extern void rt_dump_host_fns(const char *path);
    rt_dump_host_fns(path);
}
static DWORD WINAPI sample_main(LPVOID arg) {
    (void)arg;
    timeBeginPeriod(1);
    DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
    enum { MAXT = 256 };
    HANDLE th[MAXT];
    DWORD tid[MAXT];
    int nt = 0;
    static uint64_t recs[MAXT][10];
    for (unsigned long n = 0;; n++) {
        if (n % 2000 == 0) {  // (threads come and go: the list again every ~2 s)
            sample_modules();
            for (int i = 0; i < nt; i++) CloseHandle(th[i]);
            nt = 0;
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            THREADENTRY32 te = {.dwSize = sizeof te};
            for (BOOL ok = Thread32First(snap, &te); ok && nt < MAXT; ok = Thread32Next(snap, &te)) {
                if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
                HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
                if (h) th[nt] = h, tid[nt++] = te.th32ThreadID;
            }
            CloseHandle(snap);
        }
        Sleep(1);
        int nrec = 0;
        uint64_t now = (uint64_t)((int64_t)GetTickCount64() + sample_clock);
        for (int t = 0; t < nt; t++) {
            CONTEXT ctx = {.ContextFlags = CONTEXT_FULL};
            if (SuspendThread(th[t]) == (DWORD)-1) continue;
            BOOL ok = GetThreadContext(th[t], &ctx);
            uint64_t *rec = recs[nrec];
            memset(rec, 0, sizeof recs[0]);
            rec[0] = now;
            rec[1] = tid[t] | (tid[t] == sample_tid ? 1ull << 32 : 0);
            // (the leaf, then the callers outside the OS's and the thread library's wait functions: a waiting thread's 7
            // callers were all inside them, and what it waited in couldn't be told)
            static struct { uint64_t lo, hi; } skip[4];
            static int nskip = -1;
            if (nskip < 0) {
                static const char *const names[] = {"ntdll.dll", "KERNELBASE.dll", "libwinpthread-1.dll", "KERNEL32.DLL"};
                nskip = 0;
                for (int k = 0; k < 4; k++) {
                    MODULEINFO mi;
                    HMODULE hm = GetModuleHandleA(names[k]);
                    if (hm && GetModuleInformation(GetCurrentProcess(), hm, &mi, sizeof mi))
                        skip[nskip].lo = (uint64_t)(uintptr_t)mi.lpBaseOfDll, skip[nskip++].hi = (uint64_t)(uintptr_t)mi.lpBaseOfDll + mi.SizeOfImage;
                }
            }
            for (int i = 0, steps = 0; ok && i < 8 && steps < 48; steps++) {
                bool skipped = false;
                for (int k = 0; i > 0 && k < nskip; k++) skipped |= ctx.Rip >= skip[k].lo && ctx.Rip < skip[k].hi;
                if (!skipped) rec[2 + i++] = ctx.Rip;
                DWORD64 base;
                PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &base, NULL);
                if (!fn) {  // a leaf without unwind data: its return address is at the stack pointer
                    if (!ctx.Rsp || IsBadReadPtr((void *)ctx.Rsp, 8)) break;
                    ctx.Rip = *(DWORD64 *)ctx.Rsp;
                    ctx.Rsp += 8;
                } else {
                    void *handler_data;
                    DWORD64 frame;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx.Rip, fn, &ctx, &handler_data, &frame, NULL);
                }
                if (!ctx.Rip) break;
            }
            ResumeThread(th[t]);
            if (ok) nrec++;
        }
        fwrite(recs, sizeof recs[0], (size_t)nrec, sample_out);
        if (n % 500 == 499) fflush(sample_out);
    }
    return 0;
}
void plat_sample_this_thread(uint64_t now_ms) {
    static int done;
    if (done++) return;
    const char *f = getenv("CTOAD_SAMPLE");
    if (!f || !(sample_out = fopen(f, "wb"))) return;
    sample_tid = GetCurrentThreadId();
    sample_clock = (int64_t)now_ms - (int64_t)GetTickCount64();
    CreateThread(NULL, 0, sample_main, NULL, 0, NULL);
}
