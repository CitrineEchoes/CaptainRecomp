// Host OS layer: everything the runtime needs that differs between macOS and Windows.
// Implementations: runtime/platform/macos.c, runtime/platform/windows.c (the Makefile picks one).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#include "platform/win_compat.h"
#elif defined(__linux__)
#include "platform/linux_compat.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

// ---- guest address space
// Claim [lo, hi) for the guest at exactly that address, readable/writable (pages may be backed lazily).
bool plat_reserve_guest(uint64_t lo, uint64_t hi);
// The guest's whole address space, at start-up (runtime/main.c's constructor): the window [lo, hi) (rt.h
// GUEST_LO..GUEST_HI). False: the window isn't free (main.c re-execs for a fresh layout).
bool plat_reserve_guest_space(uint64_t lo, uint64_t hi);
// Make sure [addr, addr+size) inside the guest window is backed (before the OS itself writes there, e.g.
// file reads); a no-op where the whole window is backed from the start.
void plat_commit(uint64_t addr, uint64_t size);
// In-place reboot: every page of [lo, hi) back to zero (and unbacked), the window still claimed.
bool plat_reset_guest(uint64_t lo, uint64_t hi);
// Pages of [addr, addr+size) in the guest window the CPU wrote since the last call over them (write tracking: Windows
// MEM_WRITE_WATCH), their addresses into pages[] (at most max), and the tracking reset for the range. Returns the
// count (max: maybe more), or -1 where there is no tracking (macOS, Linux). Page size: *page.
int plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint64_t *page);
enum { PLAT_PROT_NONE = 0, PLAT_PROT_READ = 1, PLAT_PROT_RW = 3 };
int plat_protect(uint64_t addr, uint64_t size, int prot);  // 0 on success
#define PLAT_PAGE 0x4000ull  // largest page size we deal with (macOS 16K; multiple of Windows' 4K)

// Shared memory behind a guest range, and second mappings of it (a write through one is a write at the original
// address). Nothing in the runtime maps them now (they were for code mods, removed); kept with their platform tests
// (tests/win_alias_test.c, tests/mac_alias_test.c). Linux has it (shared mappings); Windows has it with
// the window reserved as 64 KB placeholders (platform/windows_mem.c; plain Windows would return false); macOS has it with
// Mach VM (platform/macos.c: mach_vm_remap of the same pages, which needs the alias at the same offset in its page(s) as
// its source - 16 KB pages on Apple Silicon).
// [addr, addr+size): SHARED, zeroed pages instead of the window's private ones (the range is inside the guest window;
// before the image is copied in).
bool plat_share(uint64_t addr, uint64_t size);
// A second mapping of those pages at dst: a write at dst is a write at src (and back). src must be shared (plat_share).
bool plat_alias(uint64_t dst, uint64_t src, uint64_t size);
// The alias gone again: [dst, dst+size) back to the window's own pages (Linux: PROT_NONE; Windows: placeholders;
// macOS: fresh zero pages, as plat_reset_guest).
bool plat_unalias(uint64_t dst, uint64_t size);

// ---- time
uint64_t plat_now_ns(void);                // monotonic
void plat_sleep_until_ns(uint64_t t);      // precise wait for plat_now_ns() >= t
void plat_thread_realtime(uint64_t period_ns);  // periodic timing thread (vsync): don't coalesce its timers
// The calling thread at the realtime threads' priority for a short section (a lock they wait on), then back: returns
// the priority to give plat_thread_boost_end. (Windows; elsewhere nothing - raising a priority needs privileges.)
int plat_thread_boost_begin(void);
void plat_thread_boost_end(int old);
// The calling guest thread one step above normal (high: a Switch priority the game gives its time-critical threads,
// such as its sound) or back to normal (runtime/kernel.c thread_main, SetThreadPriority). Linux: a lower nice value
// where allowed (fails quietly without the privilege); macOS: nothing.
void plat_thread_guest_priority(bool high);

// ---- process
void plat_init(void);                                // first thing in main()
bool plat_exe_path(char *buf, size_t size);
void plat_exec(char *const argv[]);  // replace the process (NULL = same command line); returns only on failure
#if defined(_WIN32) || defined(__linux__)
void plat_terminate(void);  // end the process now, skipping DLL teardown (exit status 0)
#endif

// Child processes. stdout + stderr go to log_path (NULL = /dev/null).
typedef intptr_t PlatProc;  // 0 = failed to start
PlatProc plat_spawn(const char *const argv[], const char *log_path, bool append_log);
#ifdef _WIN32
// The same with Control Flow Guard off for the child (the game code generator); error: 0, or why it ran with CFG
PlatProc plat_spawn_no_cfg(const char *const argv[], const char *log_path, bool append_log, unsigned long *error);
#endif
int plat_proc_wait(PlatProc p, bool block);  // exit code, or -1 while still running (block = false)
void plat_proc_kill(PlatProc p);             // end it and what it started (then it's gone: no wait)
bool plat_remove_tree(const char *dir);      // rm -rf
#ifdef _WIN32
#define PLAT_EXE_SUFFIX ".exe"
#define PLAT_VENV_PYTHON "venv/Scripts/python.exe"  // relative to the venv's parent
#else
#define PLAT_EXE_SUFFIX ""
#define PLAT_VENV_PYTHON "venv/bin/python"
#endif

// ---- diagnostics
// Name of the host function containing pc (guest functions are f_<addr>), NULL if unknown.
const char *plat_symbol(uint64_t pc, uint64_t *offset);
void plat_print_backtrace(void);
uint64_t plat_process_cpu_ns(void);  // CPU time this process has used, all threads (0 where unknown)
uint64_t plat_private_bytes(void);  // memory committed by this process (the status line; 0 where unknown)
uint64_t plat_resident_bytes(void);  // this process's memory in RAM (Task Manager's "memory", RSS; 0 where unknown)
uint64_t plat_total_ram(void);       // the machine's RAM (0 where unknown)
uint64_t plat_available_ram(void);   // RAM the system can still give out now, without swapping (0 where unknown)
uint64_t plat_guest_bytes(void);    // ... of it in the guest address space (0 where unknown)
uint64_t plat_heap_bytes(void);     // ... of it in the process's heaps (malloc; 0 where unknown)
void plat_heap_histogram(void);     // the heaps' blocks by size, to stderr (CTOAD_HEAP_HIST; Windows)
void plat_heap_check(const char *where);  // CTOAD_HEAPCHECK=1: stop at the first check that finds the heap corrupted
void plat_sample_this_thread(uint64_t now_ms);  // CTOAD_SAMPLE=<file>: sample this thread's stacks (Windows; profiling); now_ms: the clock samples are stamped with
void plat_fatal_notice(void);  // a fatal error is about to end the process: tell the user (Windows release: message box)
#ifdef __linux__
void plat_error_box(const char *text);  // an error message box that never waits on a hung zenity
#endif
const char *plat_log_path(void); // current file log, or "" when output goes to a terminal/pipe
// --configure (the configuration program: settings only, no game - runtime/main.c sets CTOAD_CONFIGURE before
// plat_init). Its log is CaptainToadConfiguration.log, so opening it never replaces the game's last log (a freeze's).
#include <stdlib.h>
#include <string.h>
static inline bool plat_configure_mode(void) {
    const char *e = getenv("CTOAD_CONFIGURE");
    return e && *e && strcmp(e, "0") != 0;
}
static inline const char *plat_log_name(void) { return plat_configure_mode() ? "CaptainToadConfiguration" : "CaptainToadRecomp"; }
// Before a log file is started again: name.log -> name.1.log -> ... -> name.<keep>.log (the oldest goes). A player who
// starts the game again after a problem still has its log, and the ones before (2026-12-14: a Steam Deck's play log
// was replaced by the next start's before anyone copied it).
#include <stdio.h>
static inline void plat_rotate_log(const char *path, int keep) {
    size_t n = strlen(path);
    if (n < 5 || n > 1000 || strcmp(path + n - 4, ".log")) return;
    char from[1024], to[1024];
    int stem = (int)(n - 4);
    snprintf(to, sizeof to, "%.*s.%d.log", stem, path, keep);
    remove(to);
    for (int i = keep - 1; i >= 1; i--) {
        snprintf(from, sizeof from, "%.*s.%d.log", stem, path, i);
        snprintf(to, sizeof to, "%.*s.%d.log", stem, path, i + 1);
        rename(from, to);  // (a missing one: nothing)
    }
    snprintf(to, sizeof to, "%.*s.1.log", stem, path);
    rename(path, to);
}
#define PLAT_LOGS_KEPT 4        // the game's log: the previous starts' logs kept
#define PLAT_PREP_LOGS_KEPT 3   // cache/prepare*.log: the previous preparations' kept
// A line for the program that started this one, on the stdout it gave (a launcher reading RecompLauncher's "progress"
// lines), also when stdout was moved into the log file; and in the log.
void plat_parent_line(const char *line);
void plat_crash_handler_install(void);  // per thread where the OS needs it (alternate signal stack)
// Called by the crash handler (runtime/dispatch.c): true = fault handled (watchpoint), resume.
bool rt_fault_watch(uint64_t fault_addr, uint64_t host_pc);
void rt_fault_report(const char *what, uint64_t fault_addr, uint64_t host_pc, uint64_t host_lr) __attribute__((noreturn));

#ifdef __cplusplus
}
#endif
