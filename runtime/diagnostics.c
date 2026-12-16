#include "diagnostics.h"
#include <SDL3/SDL.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifndef _WIN32
#include <signal.h>
#include <sys/utsname.h>
#endif
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
#if defined(__i386__) || defined(__x86_64__)
#include <cpuid.h>
#endif
#ifdef _WIN32
#include <windows.h>
#include <process.h>
#include <tlhelp32.h>
#endif
#include "paths.h"
#include "platform.h"
#include "rt.h"
#include "settings.h"
#include "version.h"

static char gpu[1024], fault[256], fault_short[128];  // (short: what and the address - no host addresses, for signatures)
static atomic_bool gpu_ready, fault_ready;
static atomic_flag fault_claimed = ATOMIC_FLAG_INIT;
static atomic_uint sequence;
static char build[128] = "unavailable";
static char where_sym[160];        // the faulting code's symbol (dispatch.c rt_fault_report): f_<guest>, module, function
static uint64_t where_off;
static atomic_bool where_ready;
static uint64_t start_ns;          // (the session's length in a report)
static char parent[96] = "unknown";  // what started the game: Explorer, a launcher, Steam...
// A report about the previous session (diagnostics_session_check): its log instead of this one's
static const char *prev_log;
static bool prev_session;
#define PREV_SESSION_REASON "No error was recorded: the system may have ended the game (for example, when it ran out " \
                            "of memory), or it was forced to close."
static const char *report_log(void) { return prev_session ? (prev_log ? prev_log : "") : plat_log_path(); }

void diagnostics_fault_where(const char *sym, uint64_t off) {
    snprintf(where_sym, sizeof where_sym, "%s", sym && *sym ? sym : "?");
    where_off = off;
    atomic_store(&where_ready, true);
}

// The process that started this one (a launcher, Steam, Explorer, a terminal): many reports come from launchers
static void parent_name(void) {
#ifdef _WIN32
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32 e = {.dwSize = sizeof e};
    DWORD me = GetCurrentProcessId(), ppid = 0;
    for (BOOL ok = Process32First(snap, &e); ok; ok = Process32Next(snap, &e))
        if (e.th32ProcessID == me) { ppid = e.th32ParentProcessID; break; }
    e.dwSize = sizeof e;
    for (BOOL ok = ppid && Process32First(snap, &e); ok; ok = Process32Next(snap, &e))
        if (e.th32ProcessID == ppid) { snprintf(parent, sizeof parent, "%s", e.szExeFile); break; }
    CloseHandle(snap);
#elif defined(__linux__)
    char path[64], name[96] = "";
    snprintf(path, sizeof path, "/proc/%d/comm", (int)getppid());
    FILE *f = fopen(path, "r");
    if (f) {
        if (fgets(name, sizeof name, f)) { name[strcspn(name, "\r\n")] = 0; snprintf(parent, sizeof parent, "%s", name); }
        fclose(f);
    }
#endif
}

void diagnostics_init(void) {
    start_ns = plat_now_ns();
    parent_name();
    {   // (the log's first line: which build, when, started by what - a launcher's log shows the same)
        time_t now = time(NULL);
        struct tm utc;
#ifdef _WIN32
        gmtime_s(&utc, &now);
#else
        gmtime_r(&now, &utc);
#endif
        char date[32];
        strftime(date, sizeof date, "%Y-%m-%d %H:%M:%S UTC", &utc);
        fprintf(stderr, "[session] CaptainRecomp %s (%s), %s, started by %s\n", APP_VERSION, SDL_GetPlatform(), date, parent);
    }
    // A small streaming fingerprint identifies private builds sharing a version
    // number. Cache it at startup; do not open the binary from a crash handler.
    char path[1024], bytes[4096];
    if (!plat_exe_path(path, sizeof path)) return;
    FILE *file = fopen(path, "rb");
    if (!file) return;
    uint64_t hash = 14695981039346656037ull, size = 0;
    size_t got;
    while ((got = fread(bytes, 1, sizeof bytes, file))) {
        size += got;
        for (size_t i = 0; i < got; i++) { hash ^= (unsigned char)bytes[i]; hash *= 1099511628211ull; }
    }
    if (!ferror(file)) snprintf(build, sizeof build, "fnv1a64:%016llx (%llu bytes)",
        (unsigned long long)hash, (unsigned long long)size);
    fclose(file);
}

void diagnostics_gpu(const char *description) {
    snprintf(gpu, sizeof gpu, "%s", description);
    atomic_store(&gpu_ready, true);
}

void diagnostics_fault(const char *what, uint64_t address, uint64_t pc, uint64_t lr) {
    if (atomic_flag_test_and_set(&fault_claimed)) return;
    snprintf(fault, sizeof fault, "%s, address %#llx, host PC %#llx, host LR %#llx",
             what, (unsigned long long)address, (unsigned long long)pc, (unsigned long long)lr);
    snprintf(fault_short, sizeof fault_short, "%s accessing %#llx", what, (unsigned long long)address);
    atomic_store(&fault_ready, true);
}

static void cpu_description(char text[128]) {
    snprintf(text, 128, "unavailable");
#if defined(__i386__) || defined(__x86_64__)
    if (__get_cpuid_max(0x80000000, NULL) >= 0x80000004) {
        unsigned words[12];
        for (unsigned i = 0; i < 3; i++)
            __get_cpuid(0x80000002 + i, &words[4*i], &words[4*i+1], &words[4*i+2], &words[4*i+3]);
        memcpy(text, words, sizeof words);
        text[sizeof words] = 0;
    }
#elif defined(__linux__)
    FILE *f = fopen("/proc/cpuinfo", "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof line, f)) {
            if (strncmp(line, "model name", 10) && strncmp(line, "Hardware", 8)) continue;
            char *value = strchr(line, ':');
            if (value) { snprintf(text, 128, "%s", value + 1); break; }
        }
        fclose(f);
    }
#endif
    text[strcspn(text, "\r\n")] = 0;
    for (size_t n = strlen(text); n && text[n - 1] == ' '; n--) text[n - 1] = 0;  // (the CPU's own name is space-padded)
}

// Where the fault was: the recompiled game's code (f_<guest address>), a driver or other library (name.dll / .so), ours
static bool is_driver(const char *s) {
    return strstr(s, "nvoglv") || strstr(s, "nvidia") || strstr(s, "amdvlk") || strstr(s, "amdxx") || strstr(s, "radv") ||
           strstr(s, "igvk") || strstr(s, "vulkan") || strstr(s, "libvk");
}
static const char *place_of(bool located) {
    if (!located) return "unknown (no exception: see the log's last lines)";
    if (!strncmp(where_sym, "f_7", 3)) return "the game's own code (recompiled)";
    if (is_driver(where_sym)) return "the graphics driver";
    if (strstr(where_sym, ".dll") || strstr(where_sym, ".so")) return "a library (see Where)";
    return "the PC port's own code";
}

// ---- Why the game stopped, in plain words (2026-11-19: reports said only "No host exception recorded", and players
// could not tell running out of memory from a driver problem or a missing file)

// The log's last "FATAL: " line, or its last "*** " line (an exception, abort()) when that came later
static bool last_error_line(char *out, size_t n) {
    out[0] = 0;
    const char *log = report_log();
    if (!log || !*log) return false;
    fflush(stderr);
    FILE *f = fopen(log, "rb");
    if (!f) return false;
    static char tail[16384];  // (static: a crash handler's stack may be small)
    fseek(f, 0, SEEK_END);
    long sz = ftell(f), from = sz > (long)sizeof tail - 1 ? sz - (long)sizeof tail + 1 : 0;
    fseek(f, from, SEEK_SET);
    size_t got = fread(tail, 1, sizeof tail - 1, f);
    tail[got] = 0;
    fclose(f);
    char *line = NULL, *star = NULL;
    for (char *p = tail; (p = strstr(p, "FATAL: ")) != NULL; p++) line = p;
    for (char *p = tail; (p = strstr(p, "*** ")) != NULL; p++) star = p;
    if (star && (!line || star > line)) line = star;
    if (!line) return false;
    size_t len = strcspn(line, "\r\n");
    snprintf(out, n, "%.*s", (int)(len < 400 ? len : 400), line);
    return true;
}

// The PC's free memory when it is nearly gone (a crash then is most likely an allocation that failed): MB left, or -1
static long long memory_low_mb(void) {
    if (getenv("CTOAD_TEST_MEMORY_LOW")) return 42;  // (tests: as if memory had run out)
#ifdef _WIN32
    MEMORYSTATUSEX m = {.dwLength = sizeof m};
    if (!GlobalMemoryStatusEx(&m)) return -1;
    // (the commit limit, RAM + page file: what an allocation needs on Windows)
    if (m.ullAvailPageFile < (512ull << 20) || m.ullAvailPageFile < m.ullTotalPageFile / 50) return (long long)(m.ullAvailPageFile >> 20);
#elif defined(__linux__)
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return -1;
    char line[128];
    unsigned long long avail = ~0ull, swap = 0, v;
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "MemAvailable: %llu kB", &v) == 1) avail = v;
        else if (sscanf(line, "SwapFree: %llu kB", &v) == 1) swap = v;
    }
    fclose(f);
    if (avail != ~0ull && avail + swap < (256ull << 10)) return (long long)((avail + swap) >> 10);
#endif
    return -1;
}

static void cpu_features(char *out, size_t n) {
#if defined(__x86_64__)
    __builtin_cpu_init();
    snprintf(out, n, "AVX2 %s, FMA %s, BMI2 %s, AVX %s, SSE4.2 %s", __builtin_cpu_supports("avx2") ? "yes" : "no",
             __builtin_cpu_supports("fma") ? "yes" : "no", __builtin_cpu_supports("bmi2") ? "yes" : "no",
             __builtin_cpu_supports("avx") ? "yes" : "no", __builtin_cpu_supports("sse4.2") ? "yes" : "no");
#else
    snprintf(out, n, "(not x86-64)");
#endif
}

// ---- The log's first lines: this PC (2026-12-14: a Steam Deck's and a Legion Go 2's problems took days of asking
// for files by hand). What the machine is, its system, processor, memory and how the game was started - nothing
// personal (no user, host or serial number).

static void trim(char *s) {
    s[strcspn(s, "\r\n")] = 0;
    for (size_t n = strlen(s); n && (s[n - 1] == ' ' || s[n - 1] == '\t'); n--) s[n - 1] = 0;
}

// (a maker's placeholder in the firmware, not a name)
static bool placeholder(const char *s) {
    static const char *const junk[] = {"To be filled", "Default string", "System Product Name", "System Version",
                                       "System manufacturer", "Not Applicable", "Not Specified", "None", "O.E.M."};
    if (strlen(s) < 2) return true;
    for (size_t i = 0; i < sizeof junk / sizeof *junk; i++)
        if (strstr(s, junk[i])) return true;
    return false;
}

static void add_word(char *out, size_t n, const char *word) {
    char w[128];
    snprintf(w, sizeof w, "%s", word);
    trim(w);
    if (placeholder(w) || strstr(out, w)) return;  // (a model already in the maker's name or the other way round)
    size_t len = strlen(out);
    snprintf(out + len, n - len, "%s%s", len ? " " : "", w);
}

#ifdef __linux__
static bool read_line(const char *path, char *out, size_t n) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    bool ok = fgets(out, (int)n, f) != NULL;
    fclose(f);
    if (ok) trim(out);
    return ok && out[0];
}
#endif

static void machine_name(char *out, size_t n) {
    out[0] = 0;
#ifdef __linux__
    static const char *const dmi[] = {"/sys/class/dmi/id/sys_vendor", "/sys/class/dmi/id/product_name",
                                      "/sys/class/dmi/id/product_version"};
    char v[128];
    for (size_t i = 0; i < 3; i++)
        if (read_line(dmi[i], v, sizeof v)) add_word(out, n, v);
    if (!out[0] && read_line("/proc/device-tree/model", v, sizeof v)) add_word(out, n, v);  // (ARM boards)
#elif defined(_WIN32)
    static const char *const names[] = {"SystemManufacturer", "SystemProductName", "SystemFamily"};
    for (size_t i = 0; i < 3; i++) {
        char v[128];
        DWORD size = sizeof v;
        if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\BIOS", names[i], RRF_RT_REG_SZ, NULL, v,
                         &size) == ERROR_SUCCESS)
            add_word(out, n, v);
    }
#elif defined(__APPLE__)
    char v[128];
    size_t size = sizeof v;
    if (!sysctlbyname("hw.model", v, &size, NULL, 0)) add_word(out, n, v);
#endif
    if (!out[0]) snprintf(out, n, "unknown");
}

static void os_name(char *out, size_t n) {
    snprintf(out, n, "%s", SDL_GetPlatform());
#ifdef _WIN32
    LONG (WINAPI *version)(OSVERSIONINFOW *) = (void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
    OSVERSIONINFOW v = {.dwOSVersionInfoSize = sizeof v};
    if (version && !version(&v)) snprintf(out, n, "Windows %lu.%lu build %lu", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
#else
    char name[128] = "";
#ifdef __linux__
    // (the host's: in Steam's runtime or a flatpak /etc/os-release is the container's)
    static const char *const files[] = {"/run/host/os-release", "/etc/os-release", "/usr/lib/os-release"};
    for (size_t i = 0; i < 3 && !name[0]; i++) {
        FILE *f = fopen(files[i], "r");
        if (!f) continue;
        char line[256];
        while (fgets(line, sizeof line, f))
            if (!strncmp(line, "PRETTY_NAME=", 12)) {
                char *v = line + 12;
                trim(v);
                if (*v == '"' || *v == '\'') { v++; size_t l = strlen(v); if (l && (v[l - 1] == '"' || v[l - 1] == '\'')) v[l - 1] = 0; }
                snprintf(name, sizeof name, "%s", v);
                break;
            }
        fclose(f);
    }
#elif defined(__APPLE__)
    char ver[64];
    size_t vs = sizeof ver;
    if (!sysctlbyname("kern.osproductversion", ver, &vs, NULL, 0)) snprintf(name, sizeof name, "macOS %s", ver);
#endif
    struct utsname u;
    bool have_u = uname(&u) == 0;
    if (name[0] && have_u) snprintf(out, n, "%s (%s %s, %s)", name, u.sysname, u.release, u.machine);
    else if (name[0]) snprintf(out, n, "%s", name);
    else if (have_u) snprintf(out, n, "%s %s (%s)", u.sysname, u.release, u.machine);
#endif
}

static void memory_line(char *out, size_t n) {
    unsigned long long total = 0, avail = 0, swap = 0, swap_free = 0;
#ifdef __linux__
    FILE *f = fopen("/proc/meminfo", "r");
    char line[128];
    unsigned long long v;
    while (f && fgets(line, sizeof line, f)) {
        if (sscanf(line, "MemTotal: %llu kB", &v) == 1) total = v << 10;
        else if (sscanf(line, "MemAvailable: %llu kB", &v) == 1) avail = v << 10;
        else if (sscanf(line, "SwapTotal: %llu kB", &v) == 1) swap = v << 10;
        else if (sscanf(line, "SwapFree: %llu kB", &v) == 1) swap_free = v << 10;
    }
    if (f) fclose(f);
#elif defined(_WIN32)
    MEMORYSTATUSEX m = {.dwLength = sizeof m};
    if (GlobalMemoryStatusEx(&m)) {
        total = m.ullTotalPhys, avail = m.ullAvailPhys;
        // (the page file: the commit limit beyond RAM)
        swap = m.ullTotalPageFile > m.ullTotalPhys ? m.ullTotalPageFile - m.ullTotalPhys : 0;
        swap_free = m.ullAvailPageFile > m.ullAvailPhys ? m.ullAvailPageFile - m.ullAvailPhys : 0;
    }
#elif defined(__APPLE__)
    uint64_t mem = 0;
    size_t size = sizeof mem;
    if (!sysctlbyname("hw.memsize", &mem, &size, NULL, 0)) total = mem;
#endif
    if (!total) total = plat_total_ram();
    if (!avail) avail = plat_available_ram();
    const double gb = 1024.0 * 1024 * 1024;
    int len = snprintf(out, n, "%.1f GB RAM (%.1f GB free)", total / gb, avail / gb);
#ifdef _WIN32
    const char *swap_name = "page file";
#else
    const char *swap_name = "swap";
#endif
    if (len > 0 && (size_t)len < n) {
        if (swap) snprintf(out + len, n - len, ", %s %.1f GB (%.1f GB free)", swap_name, swap / gb, swap_free / gb);
#ifndef __APPLE__
        else snprintf(out + len, n - len, ", no %s", swap_name);
#endif
    }
}

// How the game was started: by what, under Steam, in a container, gamescope, an AppImage; the desktop session
static void launch_line(char *out, size_t n) {
    snprintf(out, n, "by %s", parent);
    size_t len = strlen(out);
#define ADD(...) do { if (len < n) { int k_ = snprintf(out + len, n - len, __VA_ARGS__); if (k_ > 0) len += (size_t)k_; } } while (0)
    const char *e;
    if ((e = getenv("SteamGameId")) && *e) ADD(", Steam (game id %s)", e);
    else if ((e = getenv("SteamAppId")) && *e) ADD(", Steam (app %s)", e);
    else if (getenv("STEAM_COMPAT_CLIENT_INSTALL_PATH") || getenv("SteamEnv")) ADD(", Steam");
#ifdef __linux__
    struct stat st;
    if ((e = getenv("FLATPAK_ID")) && *e) ADD(", flatpak %s", e);
    else if (stat("/.flatpak-info", &st) == 0) ADD(", flatpak");
    if (getenv("PRESSURE_VESSEL_RUNTIME") || stat("/run/pressure-vessel", &st) == 0) ADD(", Steam Linux Runtime");
    if (getenv("GAMESCOPE_WAYLAND_DISPLAY")) ADD(", gamescope");
    if ((e = getenv("APPIMAGE")) && *e) ADD(", AppImage");
    const char *type = getenv("XDG_SESSION_TYPE"), *desk = getenv("XDG_CURRENT_DESKTOP");
    if ((type && *type) || (desk && *desk))
        ADD("; session %s%s%s", type && *type ? type : "", type && *type && desk && *desk ? " " : "", desk && *desk ? desk : "");
    else if (getenv("WAYLAND_DISPLAY")) ADD("; session wayland");
    else if (getenv("DISPLAY")) ADD("; session x11");
#endif
#undef ADD
}

bool diagnostics_is_legion_go2(void) {
    static int known = -1;
    if (known >= 0) return known;
    const char *e = getenv("CTOAD_LEGION");
    if (e && *e) return known = atoi(e) != 0;
    char m[256];
    machine_name(m, sizeof m);
    const char *g = strstr(m, "Legion Go ");
    known = 0;
    if (g && strncmp(g + 10, "S ", 2)) {  // ("Legion Go 8AHP2": its model ends in 2)
        size_t n = strcspn(g + 10, " ");
        known = n >= 4 && g[10 + n - 1] == '2';
    }
    return known;
}

void diagnostics_log_system(void) {
    char machine[256], os[256], cpu[128], feats[128], mem[160], launch[384];
    machine_name(machine, sizeof machine);
    os_name(os, sizeof os);
    cpu_description(cpu);
    cpu_features(feats, sizeof feats);
    memory_line(mem, sizeof mem);
    launch_line(launch, sizeof launch);
    fprintf(stderr, "[system] machine: %s\n", machine);
    fprintf(stderr, "[system] OS: %s\n", os);
    fprintf(stderr, "[system] CPU: %s, %d logical processors (%s)\n", cpu, SDL_GetNumLogicalCPUCores(), feats);
    fprintf(stderr, "[system] memory: %s\n", mem);
    fprintf(stderr, "[system] started %s\n", launch);
}

static bool has(const char *s, const char *a) { return strstr(s, a) != NULL; }

// crashed: false for a report made from the menu with nothing wrong
static void classify(bool crashed, char *head, size_t hn, char *advice, size_t an, char *detail, size_t dn) {
    char line[420];
    bool error = last_error_line(line, sizeof line), faulted = atomic_load(&fault_ready);
    if (!crashed && !faulted) error = false;  // (a menu report: an old FATAL line in the log isn't why)
    bool fatal = error && !strncmp(line, "FATAL: ", 7);
    const char *msg = fatal ? line + 7 : line;
    unsigned long code = 0;
    int sig = 0;
    if (faulted) {
        if (!strncmp(fault_short, "exception ", 10)) code = strtoul(fault_short + 10, NULL, 16);
        else if (!strncmp(fault_short, "signal ", 7)) sig = atoi(fault_short + 7);
    }
    long long low = memory_low_mb();
    snprintf(advice, an, "Attach this report to a bug report.");
    snprintf(detail, dn, "%s", error ? line : faulted ? fault_short : "none recorded (see the log's last lines)");
    if (prev_session) {  // (nothing of this process: the last session's log only)
        snprintf(head, hn, "%s", PREV_SESSION_REASON);
        snprintf(advice, an, "If it happens again, attach this report: the log's last lines show what the game was doing.");
        if (!error) snprintf(detail, dn, "none recorded (see the log's last lines)");
        return;
    }
#ifdef _WIN32
    const char *driver = "Install the latest graphics driver (NVIDIA, AMD or Intel).";
#else
    const char *driver = "Update the graphics driver (your distribution's Mesa or NVIDIA driver).";
#endif
    int vk = 0;  // (a Vulkan call's error: "<call> failed: -N (file:line)", runtime/nvn/vulkan/vk.h VK_CHECK)
    const char *f = fatal ? strstr(msg, " failed: -") : NULL;
    if (f) vk = atoi(f + 9);
    const char *mem_advice = "Close other programs, set Performance > Memory use to Low, or let the system manage a larger "
                             "page file / swap.";
    if (fatal && (has(msg, "out of memory for a texture") || vk == -2 || has(msg, "OUT_OF_DEVICE_MEMORY"))) {
        snprintf(head, hn, "Out of graphics memory (VRAM)");
        snprintf(advice, an, "Lower the internal resolution (Graphics), set Performance > Memory use to Low and close other "
                 "programs. With integrated graphics, graphics memory is the PC's RAM and page file: turn on Performance > "
                 "Low GPU memory mode.");
    } else if (fatal && (vk == -1 || has(msg, "out of host memory") || has(msg, "out of memory") || has(msg, "cannot allocate"))) {
        snprintf(head, hn, "Out of memory (RAM)");
        snprintf(advice, an, "%s", mem_advice);
    } else if (fatal && (vk == -4 || has(msg, "device lost") || has(msg, "DEVICE_LOST"))) {
        snprintf(head, hn, "Vulkan device lost: the graphics card stopped responding");
        snprintf(advice, an, "%s Turn off GPU overclocks, lower the internal resolution, and try without the upscaler and "
                 "frame generation. If it happens in the same place every time, attach this report.", driver);
    } else if (fatal && (has(msg, "cannot open ") || has(msg, "cannot load ") || !strncmp(msg, "romfs: ", 7) ||
                         has(msg, "isn't in exefs") || has(msg, "no game code for") || has(msg, " is missing"))) {
        snprintf(head, hn, "A game file is missing or cannot be read");
        snprintf(advice, an, "The file named below could not be read. Check that the game's folder (extracted/: exefs and "
                 "romfs) is complete and its drive is connected, or run the setup again with your game files.");
    } else if (fatal && (vk || has(msg, "Vulkan") || has(msg, "VK_"))) {
        if (vk) snprintf(head, hn, "Graphics driver error (Vulkan error %d)", vk);
        else snprintf(head, hn, "Graphics driver error (Vulkan)");
        snprintf(advice, an, "%s The game needs Vulkan 1.3.", driver);
    } else if (code == 0xc000001d || code == 0xc0000096 || sig == 4) {
        char cpu[128], feats[128];
        cpu_description(cpu);
        cpu_features(feats, sizeof feats);
        snprintf(head, hn, "Illegal instruction: the processor lacks an instruction the game uses (CPU features)");
        snprintf(advice, an, "This build may need a newer processor than this one (%s). Attach this report: it names the "
                 "processor and its features.", cpu);
        snprintf(detail, dn, "%s; CPU features: %s", faulted ? fault_short : line, feats);
    } else if (fatal) {
        size_t len = strcspn(msg, "\r\n");
        while (len && (msg[len - 1] == ' ' || msg[len - 1] == '.')) len--;
        snprintf(head, hn, "Error: %.*s", (int)(len < 140 ? len : 140), msg);
    } else if (code == 0xc0000017 || ((faulted || error) && low >= 0)) {
        snprintf(head, hn, "Out of memory (RAM): the game crashed with %lld MB of memory left", low < 0 ? 0 : low);
        snprintf(advice, an, "%s", mem_advice);
    } else if (code == 0xc00000fd) {
        snprintf(head, hn, "Stack overflow");
    } else if (code == 0xc0000374) {
        snprintf(head, hn, "Memory corruption (heap)");
    } else if (code == 0xc0000409 || sig == 6 || (error && has(line, "abort()"))) {
        snprintf(head, hn, "The program aborted");
    } else if (faulted || error) {
        bool located = atomic_load(&where_ready);
        const char *kind = code == 0xc0000005 || sig == 11 ? " (access violation)" : sig == 7 ? " (bus error)" :
                           sig == 8 || code == 0xc0000094 ? " (arithmetic error)" : "";
        if (located && is_driver(where_sym)) {
            snprintf(head, hn, "A crash in the graphics driver%s", kind);
            snprintf(advice, an, "%s Attach this report if it keeps happening.", driver);
        } else if (located) snprintf(head, hn, "A crash%s in %s", kind, place_of(true));
        else snprintf(head, hn, "A crash%s", kind);
    } else if (crashed) {
        snprintf(head, hn, "The game stopped without an error message");
        snprintf(advice, an, "Attach this report: the log's last lines show what the game was doing.");
    } else {
        snprintf(head, hn, "No crash: a report made from the menu");
        snprintf(advice, an, "Attach it to the bug report it belongs to.");
    }
}

void diagnostics_reason(char *head, size_t hn, char *advice, size_t an, char *detail, size_t dn) {
    classify(true, head, hn, advice, an, detail, dn);
}

void diagnostics_fatal_text(char *text, size_t capacity) {
    char head[256], advice[512], detail[480];
    classify(true, head, sizeof head, advice, sizeof advice, detail, sizeof detail);
    snprintf(text, capacity, "CaptainRecomp stopped.\n\nReason: %s\n\n%s\n\nError: %s", head, advice, detail);
}

// ---- The report as a zip (owner 2026-12-14: one file to attach, each log whole): report.txt, the settings, the game's
// logs and the shader preparation's. Stored, not compressed (no zlib here); each entry's size and CRC-32 written into its
// header once its data is in, read back from the file - so the report's text and the logs stream straight in.
typedef struct { char name[96]; uint32_t crc, size, offset; } ZipEntry;
static ZipEntry zip_entries[32];
static int zip_count;
static long zip_data;  // the open entry's data offset (-1: none)
static uint16_t zip_time, zip_date;

static void zip_put16(FILE *f, unsigned v) { fputc(v & 0xff, f); fputc(v >> 8 & 0xff, f); }
static void zip_put32(FILE *f, uint32_t v) { zip_put16(f, v & 0xffff); zip_put16(f, v >> 16); }

static uint32_t zip_crc(uint32_t crc, const unsigned char *p, size_t n) {
    static uint32_t table[256];
    if (!table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xedb88320u ^ c >> 1 : c >> 1;
            table[i] = c;
        }
    crc = ~crc;
    while (n--) crc = table[(crc ^ *p++) & 0xff] ^ crc >> 8;
    return ~crc;
}

static bool zip_begin(FILE *f, const char *name) {
    if (zip_count >= (int)(sizeof zip_entries / sizeof *zip_entries)) return false;
    ZipEntry *e = &zip_entries[zip_count];
    snprintf(e->name, sizeof e->name, "%s", name);
    e->offset = (uint32_t)ftell(f);
    size_t n = strlen(e->name);
    zip_put32(f, 0x04034b50); zip_put16(f, 10); zip_put16(f, 0x0800); zip_put16(f, 0);  // (stored; UTF-8 names)
    zip_put16(f, zip_time); zip_put16(f, zip_date);
    zip_put32(f, 0); zip_put32(f, 0); zip_put32(f, 0);  // (CRC and sizes: zip_end)
    zip_put16(f, (unsigned)n); zip_put16(f, 0);
    fwrite(e->name, 1, n, f);
    zip_data = ftell(f);
    return true;
}

static void zip_end(FILE *f) {
    if (zip_data < 0) return;
    ZipEntry *e = &zip_entries[zip_count++];
    fflush(f);
    long end = ftell(f);
    e->size = (uint32_t)(end - zip_data);
    e->crc = 0;
    unsigned char bytes[16384];
    fseek(f, zip_data, SEEK_SET);
    for (long left = end - zip_data; left > 0;) {
        size_t got = fread(bytes, 1, left < (long)sizeof bytes ? (size_t)left : sizeof bytes, f);
        if (!got) break;
        e->crc = zip_crc(e->crc, bytes, got);
        left -= (long)got;
    }
    fseek(f, (long)e->offset + 14, SEEK_SET);
    zip_put32(f, e->crc); zip_put32(f, e->size); zip_put32(f, e->size);
    fseek(f, end, SEEK_SET);
    zip_data = -1;
}

static void zip_finish(FILE *f) {
    long start = ftell(f);
    for (int i = 0; i < zip_count; i++) {
        const ZipEntry *e = &zip_entries[i];
        size_t n = strlen(e->name);
        zip_put32(f, 0x02014b50); zip_put16(f, 20); zip_put16(f, 10); zip_put16(f, 0x0800); zip_put16(f, 0);
        zip_put16(f, zip_time); zip_put16(f, zip_date);
        zip_put32(f, e->crc); zip_put32(f, e->size); zip_put32(f, e->size);
        zip_put16(f, (unsigned)n); zip_put16(f, 0); zip_put16(f, 0); zip_put16(f, 0); zip_put16(f, 0);
        zip_put32(f, 0); zip_put32(f, e->offset);
        fwrite(e->name, 1, n, f);
    }
    long size = ftell(f) - start;
    zip_put32(f, 0x06054b50); zip_put16(f, 0); zip_put16(f, 0); zip_put16(f, (unsigned)zip_count);
    zip_put16(f, (unsigned)zip_count); zip_put32(f, (uint32_t)size); zip_put32(f, (uint32_t)start); zip_put16(f, 0);
}

// A file whole into the zip as `name` (over 32 MB: its first MB and its last 31)
static void zip_file(FILE *f, const char *name, const char *path) {
    if (!path || !*path) return;
    FILE *in = fopen(path, "rb");
    if (!in) return;
    if (fseek(in, 0, SEEK_END) || ftell(in) <= 0) { fclose(in); return; }
    const long limit = 32l << 20, size = ftell(in);
    fseek(in, 0, SEEK_SET);
    if (!zip_begin(f, name)) { fclose(in); return; }
    char bytes[16384];
    long head = size > limit ? 1l << 20 : size;
    for (int part = 0; part < 2; part++) {
        for (long left = head; left > 0;) {
            size_t got = fread(bytes, 1, left < (long)sizeof bytes ? (size_t)left : sizeof bytes, in);
            if (!got) break;
            fwrite(bytes, 1, got, f);
            left -= (long)got;
        }
        if (size <= limit) break;
        fprintf(f, "\n[Middle of the file left out: the file is %ld bytes.]\n", size);
        fseek(in, size - (limit - (1l << 20)), SEEK_SET);
        head = limit - (1l << 20);
    }
    fclose(in);
    zip_end(f);
}

static bool report_directory(char directory[1024]) {
    char fallback[1024];
    const char *root = NULL, *log = plat_log_path();
    if (log && *log) snprintf(fallback, sizeof fallback, "%s", log);
    else if (rt_data_root() && *rt_data_root()) root = rt_data_root();
    else if (!plat_exe_path(fallback, sizeof fallback)) return false;
    if (!root || !*root) {
        char *a = strrchr(fallback, '/'), *b = strrchr(fallback, '\\');
        char *last = !a ? b : !b ? a : a > b ? a : b;
        if (!last) return false;
        *last = 0;
        root = fallback;
    }
    return snprintf(directory, 1024, "%s/reports", root) < 1024;
}

static bool write_report(char *path, size_t capacity, bool crash) {
    if (!capacity) return false;
    path[0] = 0;
    char directory[1024];
    if (!report_directory(directory)) return false;
    if (mkdir(directory, 0755) && errno != EEXIST) return false;
    time_t now = time(NULL);
    struct tm utc;
#ifdef _WIN32
    gmtime_s(&utc, &now);
    unsigned pid = (unsigned)_getpid();
#else
    gmtime_r(&now, &utc);
    unsigned pid = (unsigned)getpid();
#endif
    char date[32];
    strftime(date, sizeof date, "%Y%m%d-%H%M%S", &utc);
    int len = snprintf(path, capacity, "%s/report-%s-%u-%u.zip", directory, date, pid, atomic_fetch_add(&sequence, 1));
    if (len < 0 || (size_t)len >= capacity) { path[0] = 0; return false; }
    int flags = O_CREAT | O_EXCL | O_RDWR;  // (read too: each zip entry's CRC is read back)
#ifdef _WIN32
    flags |= O_BINARY;
#endif
    int fd = open(path, flags, 0600);
    if (fd < 0) { path[0] = 0; return false; }
    FILE *out = fdopen(fd, "w+b");
    if (!out) { close(fd); remove(path); path[0] = 0; return false; }
    zip_count = 0;
    zip_data = -1;
    zip_time = (uint16_t)(utc.tm_hour << 11 | utc.tm_min << 5 | utc.tm_sec / 2);
    zip_date = (uint16_t)((utc.tm_year - 80) << 9 | (utc.tm_mon + 1) << 5 | utc.tm_mday);
    if (!zip_begin(out, "report.txt")) { fclose(out); remove(path); path[0] = 0; return false; }
    char cpu[128];
    cpu_description(cpu);
    char os[256], machine[256];
    os_name(os, sizeof os);
    machine_name(machine, sizeof machine);
    // ---- Summary: what a player or a developer reads first (format 2, 2026-11-17; 3: the reason first, 2026-11-19)
    extern uint64_t renderer_present_count(void);
    Module *main = loader_module("main");
    char build_id[40] = "not loaded", game[48] = "not loaded";
    if (main) {
        for (unsigned i = 0; i < 8 && i < sizeof main->build_id; i++) snprintf(build_id + 2 * i, 3, "%02x", main->build_id[i]);
        snprintf(game, sizeof game, "%s", g_game_version ? g_game_version : "another version");
    }
    bool faulted = atomic_load(&fault_ready), located = atomic_load(&where_ready);
    const char *place = place_of(located);
    // The first lines: why, in plain words (a player sees these in the issue before anything else)
    char head[256], advice[512], detail[480], feats[128];
    classify(crash, head, sizeof head, advice, sizeof advice, detail, sizeof detail);
    cpu_features(feats, sizeof feats);
    fprintf(out, "Crash reason: %s\nWhat to try: %s\nError: %s\n\n", head, advice, detail);
    if (prev_session) {  // (made at the next start: this process's frame, memory and fault say nothing about it)
        fprintf(out, "CaptainRecomp %s crash report (format 3)\n\n=== Summary ===\n"
                     "What happened: the previous session ended without closing the game and without an error; this "
                     "report was made at the next start\nGame: Captain Toad: Treasure Tracker\n\n", APP_VERSION);
    } else {
    static const char *const tech[TEMPORAL_BACKEND_COUNT] = {"NVIDIA DLSS", "AMD FSR 3.1", "AMD FSR 4", "Intel XeSS", "AMD FSR 2"};
    static const char *const modes[DLSS_MODE_COUNT] = {"off", "native AA", "quality", "balanced", "performance"};
    int tb = g_settings.temporal_backend, tm = *settings_temporal_mode();
    char upscaler[64];
    if (g_settings.temporal_off || tb < 0 || tb >= TEMPORAL_BACKEND_COUNT) snprintf(upscaler, sizeof upscaler, "off");
    else snprintf(upscaler, sizeof upscaler, "%s %s", tech[tb], tm >= 0 && tm < DLSS_MODE_COUNT ? modes[tm] : "?");
    uint64_t secs = start_ns ? (plat_now_ns() - start_ns) / 1000000000ull : 0;
    char signature[256];  // (the same crash from two players gives the same line: what, where)
    snprintf(signature, sizeof signature, "%s | %s+%llx | game %s", faulted ? fault_short : head,
             located ? where_sym : "?", (unsigned long long)(located ? where_off : 0), game);
    fprintf(out, "CaptainRecomp %s %s (format 3)\n\n"
                 "=== Summary ===\n"
                 "What happened: %s\n"
                 "Where: %s (%s+%#llx)\n"
                 "Frame %llu, %llu min %llu s into the session\n"
                 "Frame rate: setting %d; upscaler %s; frame generation %s\n"
                 "Memory: %llu MB in RAM, %llu MB committed, of %llu MB RAM\n"
                 "Game: Captain Toad: Treasure Tracker %s (build %s); started by %s\n"
                 "Signature: %s\n\n",
            APP_VERSION, crash ? "crash report" : "report", faulted ? fault_short : crash ? "no processor exception (the reason "
            "above is the log's last error line)" : "nothing (a report made from the menu)", place,
            located ? where_sym : "?", (unsigned long long)(located ? where_off : 0),
            (unsigned long long)renderer_present_count(), (unsigned long long)(secs / 60), (unsigned long long)(secs % 60),
            settings_game_hz(), upscaler,
            g_settings.frame_gen == FG_FSR ? "AMD FSR" : g_settings.frame_gen == FG_DLSS ? "NVIDIA DLSS" : "off",
            (unsigned long long)(plat_resident_bytes() >> 20), (unsigned long long)(plat_private_bytes() >> 20),
            (unsigned long long)(plat_total_ram() >> 20), game, build_id, parent, signature);
    }
    fprintf(out, "=== This PC ===\nApp: %s\nExecutable fingerprint: %s\nUTC: %s\nMachine: %s\nOS: %s\n"
                 "CPU: %s (%s)\nLogical processors: %d\nRAM: %llu MiB\nGPU / driver: %s\n"
                 "Fault: %s\n", APP_VERSION, build, date, machine, os, cpu, feats, SDL_GetNumLogicalCPUCores(),
                 (unsigned long long)(plat_total_ram() >> 20), atomic_load(&gpu_ready) ? gpu : "unavailable (see log)",
                 faulted ? fault : "no processor exception (see Crash reason at the top, and the log's last lines)");
    if (main) {
        fprintf(out, "Game main build ID: ");
        for (unsigned i = 0; i < sizeof main->build_id; i++) fprintf(out, "%02x", main->build_id[i]);
        fprintf(out, "\n");
    } else fprintf(out, "Game main build ID: not loaded\n");
    fprintf(out, "This zip also holds the saved settings, the game's logs (this start's and the previous ones') and the "
                 "shader preparation's, copied as-is and including local paths. No process memory dump or additional "
                 "game/key/save files are collected.\n");
    if (prev_session) fprintf(out, "The session this report is about: %s\n", prev_log ? prev_log : "unknown");
    fflush(stderr);
    zip_end(out);
    zip_file(out, "settings.ini", settings_current_file());
    // The game's logs: this start's and the ones kept from the starts before (plat_rotate_log); the shader
    // preparation's, the last ones kept (cache/prepare*.log)
    const char *log = plat_log_path();
    size_t ln = log ? strlen(log) : 0;
    bool prev_in = !prev_session || !prev_log;
    if (ln > 4 && !strcmp(log + ln - 4, ".log")) {
        const char *a = strrchr(log, '/'), *b = strrchr(log, '\\');
        const char *base = a > b ? a + 1 : b ? b + 1 : log;
        int bn = (int)strlen(base) - 4;
        for (int i = 0; i <= PLAT_LOGS_KEPT; i++) {
            char p[1100], name[96];
            if (i) snprintf(p, sizeof p, "%.*s.%d.log", (int)(ln - 4), log, i), snprintf(name, sizeof name, "%.*s.%d.log", bn, base, i);
            else snprintf(p, sizeof p, "%s", log), snprintf(name, sizeof name, "%s", base);
            if (prev_log && !strcmp(p, prev_log)) prev_in = true;
            zip_file(out, name, p);
        }
    }
    if (!prev_in) zip_file(out, "previous-session.log", prev_log);
    const char *root = rt_data_root();
    if (root && *root) {
        static const char *const prep[] = {"prepare", "prepare-pipelines"};
        for (int k = 0; k < 2; k++)
            for (int i = 0; i <= PLAT_PREP_LOGS_KEPT; i++) {
                char p[1100], name[96];
                if (i) snprintf(name, sizeof name, "cache/%s.%d.log", prep[k], i);
                else snprintf(name, sizeof name, "cache/%s.log", prep[k]);
                snprintf(p, sizeof p, "%s/%s", root, name);
                zip_file(out, name, p);
            }
    }
    zip_finish(out);
    bool ok = !ferror(out);
    if (fclose(out)) ok = false;
    if (!ok) { remove(path); path[0] = 0; }
    return ok;
}

bool diagnostics_write_report(char *path, size_t capacity) { return write_report(path, capacity, false); }

// The last crash, remembered for the next start: reports/.last-crash holds the report's name, its reason, and "seen"
// once the next start's notice has shown it. Hidden, and not a .txt (issue #75: a player attached the old
// last-crash.txt - only the report's name - instead of the report). Older builds wrote last-crash.txt: still read.
static bool marker_path(char *marker, size_t n, bool legacy) {
    char directory[1024];
    if (!report_directory(directory)) return false;
    return snprintf(marker, n, "%s/%s", directory, legacy ? "last-crash.txt" : ".last-crash") < (int)n;
}

static void marker_write(const char *name, const char *reason, bool seen) {
    char marker[1100], legacy[1100];
    if (!marker_path(marker, sizeof marker, false)) return;
#ifdef _WIN32
    SetFileAttributesA(marker, FILE_ATTRIBUTE_NORMAL);  // (a hidden file can't be replaced by fopen "wb")
#endif
    FILE *out = fopen(marker, "wb");
    if (!out) return;
    fprintf(out, "%s\n%s\n%s", name, reason, seen ? "seen\n" : "");
    fclose(out);
#ifdef _WIN32
    SetFileAttributesA(marker, FILE_ATTRIBUTE_HIDDEN);
#endif
    if (marker_path(legacy, sizeof legacy, true)) remove(legacy);
}

bool diagnostics_capture_crash(char *path, size_t capacity) {
    diagnostics_session_end();  // (reported here: not again at the next start)
    if (!write_report(path, capacity, true)) return false;
    char head[256], advice[8], detail[8];
    classify(true, head, sizeof head, advice, sizeof advice, detail, sizeof detail);
    const char *a = strrchr(path, '/'), *b = strrchr(path, '\\');
    marker_write((a > b ? a : b) + 1, head, false);
    return true;
}

// ---- A session that ended without closing (2026-12-14): the system's out-of-memory killer, a power cut, a forced
// close, leave no report and no error in the log. reports/.session is there while the game runs - its process id and
// its log - and goes when it closes (plat_terminate, plat_exec) or a crash is reported; found at the next start, it
// becomes a report from that session's log (rotated to name.1.log by then) and the last crash's notice.
static bool session_path(char *marker, size_t n) {
    char directory[1024];
    if (!report_directory(directory)) return false;
    return snprintf(marker, n, "%s/.session", directory) < (int)n;
}

static char session_marker[1100];

void diagnostics_session_begin(void) {
    char directory[1024];
    if (!report_directory(directory) || !session_path(session_marker, sizeof session_marker)) return;
    mkdir(directory, 0755);
#ifdef _WIN32
    SetFileAttributesA(session_marker, FILE_ATTRIBUTE_NORMAL);
    unsigned long pid = (unsigned long)GetCurrentProcessId();
#else
    unsigned long pid = (unsigned long)getpid();
#endif
    FILE *out = fopen(session_marker, "wb");
    if (!out) { session_marker[0] = 0; return; }
    fprintf(out, "%lu\n%s\n", pid, plat_log_path());
    fclose(out);
#ifdef _WIN32
    SetFileAttributesA(session_marker, FILE_ATTRIBUTE_HIDDEN);
#endif
}

void diagnostics_session_end(void) {
    if (!session_marker[0]) return;
#ifdef _WIN32
    SetFileAttributesA(session_marker, FILE_ATTRIBUTE_NORMAL);
#endif
    remove(session_marker);
    session_marker[0] = 0;
}

// (the game itself still running with that id: a second start, not an ended session)
static bool game_running(unsigned long pid) {
#ifdef _WIN32
    if (pid == (unsigned long)GetCurrentProcessId()) return true;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!h) return false;
    DWORD code = 0;
    char name[MAX_PATH];
    DWORD len = sizeof name;
    bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE && QueryFullProcessImageNameA(h, 0, name, &len) &&
                 strstr(name, "CaptainToad");
    CloseHandle(h);
    return alive;
#else
    if (pid == (unsigned long)getpid()) return true;  // (plat_exec on Linux / macOS keeps the id)
    if (kill((pid_t)pid, 0) != 0) return false;
#ifdef __linux__
    char path[64], exe[1024];
    snprintf(path, sizeof path, "/proc/%lu/exe", pid);
    ssize_t n = readlink(path, exe, sizeof exe - 1);
    if (n <= 0) return errno == EACCES;  // (not ours to read: someone else's process, kept as running)
    exe[n] = 0;
    return strstr(exe, "CaptainToad") != NULL;
#else
    return true;
#endif
#endif
}

bool diagnostics_session_check(void) {
    char marker[1100], line[1100] = "", log[1100] = "";
    if (!session_path(marker, sizeof marker)) return false;
    FILE *in = fopen(marker, "rb");
    if (!in) return false;
    unsigned long pid = 0;
    bool read = fgets(line, sizeof line, in) && sscanf(line, "%lu", &pid) == 1;
    if (read && fgets(log, sizeof log, in)) log[strcspn(log, "\r\n")] = 0;
    fclose(in);
    if (read && game_running(pid)) return false;
#ifdef _WIN32
    SetFileAttributesA(marker, FILE_ATTRIBUTE_NORMAL);
#endif
    remove(marker);
    // That session's log: this start's log, when it is the same file, has moved it to name.1.log (plat_rotate_log)
    static char prev[1100];
    const char *now = plat_log_path();
    size_t n = strlen(log);
    if (n > 4 && now && !strcmp(now, log) && !strcmp(log + n - 4, ".log"))
        snprintf(prev, sizeof prev, "%.*s.1.log", (int)(n - 4), log);
    else snprintf(prev, sizeof prev, "%s", log);
    prev_log = prev[0] ? prev : NULL;
    prev_session = true;
    char path[1200];
    bool ok = write_report(path, sizeof path, true);
    prev_session = false;
    prev_log = NULL;
    if (!ok) return false;
    const char *a = strrchr(path, '/'), *b = strrchr(path, '\\');
    marker_write((a > b ? a : b) + 1, PREV_SESSION_REASON, false);
    fprintf(stderr, "[report] the last session ended without closing the game (process %lu): %s\n", pid, path);
    return true;
}

bool diagnostics_last_crash_info(char *path, size_t capacity, char *reason, size_t rn, bool *seen) {
    if (reason && rn) reason[0] = 0;
    if (seen) *seen = true;
    if (!capacity) return false;
    path[0] = 0;
    char directory[1024], marker[1100], name[160], why[256] = "", flag[16] = "";
    if (!report_directory(directory)) return false;
    bool legacy = false;
    FILE *in = marker_path(marker, sizeof marker, false) ? fopen(marker, "rb") : NULL;
    if (!in && marker_path(marker, sizeof marker, true)) in = fopen(marker, "rb"), legacy = true;
    if (!in) return false;
    bool read = fgets(name, sizeof name, in) != NULL;
    if (read && !legacy && fgets(why, sizeof why, in)) { if (!fgets(flag, sizeof flag, in)) flag[0] = 0; }
    fclose(in);
    if (!read) return false;
    name[strcspn(name, "\r\n")] = 0;
    why[strcspn(why, "\r\n")] = 0;
    size_t n = strlen(name);
    if (n < 11 || strncmp(name, "report-", 7) || (strcmp(name + n - 4, ".zip") && strcmp(name + n - 4, ".txt")) || strpbrk(name, "/\\:")) return false;
    int len = snprintf(path, capacity, "%s/%s", directory, name);
    struct stat st;
    if (len < 0 || (size_t)len >= capacity || stat(path, &st) || !S_ISREG(st.st_mode)) { path[0] = 0; return false; }
    if (reason && rn) snprintf(reason, rn, "%s", why[0] ? why : "unknown (a report from an older version)");
    if (seen) *seen = legacy || !strncmp(flag, "seen", 4);  // (an older version's crash: no notice for it)
    return true;
}

bool diagnostics_last_crash(char *path, size_t capacity) {
    return diagnostics_last_crash_info(path, capacity, NULL, 0, NULL);
}

void diagnostics_last_crash_seen(void) {
    char path[1200], reason[256];
    bool seen;
    if (!diagnostics_last_crash_info(path, sizeof path, reason, sizeof reason, &seen) || seen) return;
    const char *a = strrchr(path, '/'), *b = strrchr(path, '\\');
    marker_write((a > b ? a : b) + 1, reason, true);
}

// ---- Attaching a report

// The report in the file manager: Explorer with the file selected; elsewhere its folder (file managers differ in
// how to select a file)
bool diagnostics_show_report(const char *path) {
#ifdef _WIN32
    char native[1200], command[1300];
    snprintf(native, sizeof native, "%s", path);
    for (char *p = native; *p; p++) if (*p == '/') *p = '\\';
    snprintf(command, sizeof command, "explorer.exe /select,\"%s\"", native);
    STARTUPINFOA si = {.cb = sizeof si};
    PROCESS_INFORMATION pi;
    if (!CreateProcessA(NULL, command, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
#else
    // file:// addresses of the file and of its folder
    char file_url[3700] = "file://", dir_url[3700];
    size_t n = strlen(file_url), dir_n = 0;
    const char *a = strrchr(path, '/');
    size_t dir_len = a ? (size_t)(a - path) : strlen(path);
    for (size_t i = 0; path[i] && n + 4 < sizeof file_url; i++) {
        if (i == dir_len) dir_n = n;
        unsigned char c = (unsigned char)path[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("/-_.~", c)) file_url[n++] = (char)c;
        else n += (size_t)snprintf(file_url + n, sizeof file_url - n, "%%%02X", c);
    }
    file_url[n] = 0;
    if (!dir_n) dir_n = n;
    snprintf(dir_url, sizeof dir_url, "%.*s", (int)dir_n, file_url);
#ifdef __linux__
    // The file manager asked directly (FileManager1.ShowItems: the folder, the file selected; else xdg-open on the
    // folder), without a startup notice: SDL_OpenURL's - through the desktop portal, with an activation token - left
    // GNOME's busy cursor on until the folder's window was closed (owner 2026-12-14). sh ends at once (its commands
    // in the background), so the wait is short.
    char arg[3800];
    snprintf(arg, sizeof arg, "['%s']", file_url);
    const char *script =
        "unset XDG_ACTIVATION_TOKEN DESKTOP_STARTUP_ID; "
        "( gdbus call --session --dest org.freedesktop.FileManager1 --object-path /org/freedesktop/FileManager1 "
        "--method org.freedesktop.FileManager1.ShowItems \"$1\" '' >/dev/null 2>&1 || "
        "dbus-send --session --print-reply --dest=org.freedesktop.FileManager1 /org/freedesktop/FileManager1 "
        "org.freedesktop.FileManager1.ShowItems array:string:\"$2\" string:'' >/dev/null 2>&1 || "
        "xdg-open \"$3\" >/dev/null 2>&1 ) &";
    const char *argv[] = {"/bin/sh", "-c", script, "sh", arg, file_url, dir_url, NULL};
    PlatProc p = plat_spawn(argv, NULL, false);
    if (!p) return SDL_OpenURL(dir_url);
    return plat_proc_wait(p, true) == 0;
#else
    return SDL_OpenURL(dir_url);
#endif
#endif
}

void diagnostics_fatal_dialog(const char *message) {
    // Save before displaying the dialog: closing it or restarting the game must
    // not erase the only fault log. Export remains best-effort after corruption.
    // (No copy to the clipboard: the report's file, its path shown, owner 2026-12-14.)
    char path[1200];
    bool saved = diagnostics_capture_crash(path, sizeof path);
    static char text[4096];
    if (saved) snprintf(text, sizeof text, "%s\n\nA crash report was saved. To report this, attach this file to the bug "
                        "report:\n%s", message, path);
    else snprintf(text, sizeof text, "%s\n\nNo crash report could be saved: attach the log named above.", message);
    const SDL_MessageBoxButtonData buttons[] = {
        {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Close"},
        {0, 2, "Show report file"}};
    SDL_MessageBoxData box = {.flags = SDL_MESSAGEBOX_ERROR, .title = "CaptainRecomp",
        .message = text, .numbuttons = saved ? 2 : 1, .buttons = buttons};
    // (CTOAD_TEST_CRASH_DIALOG=show / close: tests press that button without showing the box)
    const char *test = getenv("CTOAD_TEST_CRASH_DIALOG");
    for (int round = 0; round < 8; round++) {
        int selected = 0;
        if (test && *test) {
            selected = !strcmp(test, "show") ? 2 : 0;
            fprintf(stderr, "[report] dialog (test): %s\n", text);
            if (round) selected = 0;
        } else if (!SDL_ShowMessageBox(&box, &selected)) {
            fprintf(stderr, "[report] message box unavailable: %s\n", SDL_GetError());
#ifdef _WIN32
            MessageBoxA(NULL, text, box.title, MB_ICONERROR | MB_OK);
#else
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, box.title, text, NULL);
#endif
            return;
        }
        if (selected != 2) return;
        bool done = diagnostics_show_report(path);
        fprintf(stderr, "[report] show report file: %s\n", done ? "done" : "failed");
        snprintf(text, sizeof text, "%s\n\n%s\n%s", message,
                 done ? "The report file is selected in its folder: attach it to the bug report." :
                        "The folder could not be opened. The report file is:",
                 path);
    }
}
