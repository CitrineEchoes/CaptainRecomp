// Runtime-internal declarations.
#pragma once
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>

#include "cpu.h"
#include "platform.h"

#define LOG(...) fprintf(stderr, __VA_ARGS__)
#define FATAL(...) (fprintf(stderr, "FATAL: " __VA_ARGS__), rt_fatal_trace())
// A debug switch (an CTOAD_* variable) that is set or not, read once: for code the game calls thousands of times a
// second - getenv on Windows searches the whole environment under the C library's lock (nvnTextureInitialize /
// Finalize spent ~11% of the game thread's busy time in it, 2026-11-21).
#define ENV_ON(name) ({ static int env_on_ = -1; if (env_on_ < 0) env_on_ = getenv(name) != NULL; env_on_; })

// ---- address space layout (guest addresses == host addresses)
// Guest addresses must fit in 39 bits, so the guest lives in a 12.5 GB window at 0x70_0000_0000 claimed at startup (see
// main.c). macOS keeps 0xFC0000000-0x7000000000 reserved in every process (no access; mach_vm_allocate there fails with
// KERN_NO_SPACE - the app, dyld's shared cache, stacks and malloc sit lower).
#define GUEST_LO     0x7000000000ull
#define GUEST_HI     0x7320000000ull
#define GUEST_RESERVE_LO GUEST_LO  // (the host reservation: the window itself)
// As the console's rtld has them (main, subsdk0, sdk): the bases `make gen` generates the modules at. Each image fits in
// its slot (a slot's size is what the next base leaves it: main's in 48 MB, subsdk0's in 16 MB, sdk's in 0x8000000).
#define MAIN_BASE    0x7000000000ull
#define SUBSDK0_BASE 0x7003000000ull   // (a game's extra library, if it has one)
#define SDK_BASE     0x7004000000ull   // system libraries: image fits in 0x8000000 (128 MB)
#define HLE_BASE     0x7080000000ull   // fake addresses for host-implemented functions
#define HLE_SIZE     0x0000100000ull
#define TLS_BASE     0x7090000000ull
#define TLS_SIZE     0x0000100000ull
#define HLE_HEAP     0x7092000000ull   // guest-visible memory owned by host code
#define HLE_HEAP_SIZE 0x000E000000ull
#define ALIAS_BASE   0x7100000000ull   // alias region (svcMapMemory targets)
#define ALIAS_SIZE   0x0100000000ull
#define HEAP_BASE    0x7240000000ull
#define HEAP_MAX     0x00D0000000ull   // 3.25 GB

// ---- loader.c
typedef struct Module {
    const char *name;
    uint8_t build_id[8];  // (the first 8 bytes of the NSO's 32)
    uint64_t base, size;
    uint64_t text_off, text_size, ro_off, ro_size, data_off, data_size;
    uint64_t dynamic, init, fini, init_array, init_array_sz, fini_array, fini_array_sz;
    uint64_t symtab, strtab, nsyms;
    const char *file;  // the NSO it was loaded from (main, sdk, ...)
} Module;

extern Module g_modules[5];
extern int g_nmodules;
Module *loader_module(const char *name);  // NULL if that module isn't loaded
uint64_t loader_peek_base(const char *name);  // its base (rt.h's, above) whatever is loaded; 0: not a game module
// The guest image size an NSO loads as (load_nso: its data segment's end plus bss, to 16 KB); 0: not an NSO.
uint64_t loader_nso_size(const char *path);

// Which game the loaded files are, from main's build id (loader_load). GAME_CAPTAIN_TOAD: Captain Toad: Treasure Tracker
// 1.4 (64-bit; its 1.0 is a 32-bit program, which this recompiler doesn't lift).
typedef enum { GAME_OTHER, GAME_CAPTAIN_TOAD = 3 } Game;
extern Game g_game;
static inline bool game_is_captain_toad(void) { return g_game == GAME_CAPTAIN_TOAD; }
extern const char *g_game_version;  // "1.4", "1.4.2": the loaded game's (NULL: unknown)
const char *loader_peek_version(const char *nso_path);  // the same, from the file's header alone
const char *loader_peek_any_version(const char *nso_path);  // the same, for a version that is known but not offered too
Game loader_peek_game(const char *nso_path);  // from the file's header alone, before loading (GAME_OTHER: unknown)
void loader_load(const char *exefs_dir);  // (again after a reboot: modules are reloaded into wiped memory)
uint64_t loader_find_symbol(const char *name);
const char *loader_symbol_at(uint64_t addr, uint64_t *offset);
const char *loader_object_at(uint64_t addr, uint64_t *offset);
// ---- dispatch.c
typedef void (*HostFn)(Cpu *c);
void dispatch_init(void);
GuestFn dispatch_lookup(uint64_t addr);
uint64_t hle_register(const char *name, HostFn fn);  // returns fake guest address
HostFn hle_lookup_impl(const char *name);
void hle_override(uint64_t guest_addr, HostFn fn, const char *name);
void rt_fatal_trace(void) __attribute__((noreturn));
void rt_print_guest_chain(const Cpu *c);  // lr and the x29 frame chain, with symbol names (stderr)
void crash_handler_install(void);  // per thread (alternate signal stack)
// ---- kernel.c
typedef struct KThread KThread;
void kernel_init(void);
void kernel_stop_threads(void (*idle)(void));  // reboot: unwind every guest thread and join it (idle: called while waiting)
void kernel_reset(void);                       // reboot: empty handle table, memory map, thread list
KThread *kernel_create_main_thread(uint64_t entry, uint64_t stack_size, int prio);
void kernel_run_main(KThread *t, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3);
uint32_t kernel_current_thread_handle(void);
// Core gates (kernel.c): a guest thread about to wait in host code (vsync, GPU) lets the other threads of its core
// run; it takes the core back when it returns to guest code (SVC exit, HLE return, kernel_gate_reenter).
void kernel_block_begin(void);
void kernel_gate_reenter(void);
// A stretch of guest code run off the core gate (a decoder: no shared per-core state) - unlike kernel_block_begin, an SVC
// inside it (a file read, a lock) doesn't take the core back on its way out; kernel_ungated_end does. Nests.
void kernel_ungated_begin(void);
void kernel_ungated_end(void);
void kernel_preempt_point(void);  // (fnprof.c: a function entry while a higher-priority thread waits for a core)
Cpu *kernel_current_cpu(void);

// ---- ipc.c
typedef struct Service Service;
int ipc_handle_request(Cpu *c, uint32_t handle);
uint32_t ipc_connect_named_port(const char *name);

// ---- in-place reboot (main.c): boot the game again without leaving the process
enum { RT_REBOOT_NONE, RT_REBOOT_GAME };  // GAME: boot the game again (the menu, tests)
void rt_request_reboot(int kind);  // any thread; the window loop (ui_run) returns it and main() carries it out
int rt_reboot_requested(void);
extern volatile int g_rt_unwind;   // set while guest threads are being stopped (kernel.c)
void rt_unwind_point(void);        // guest threads: unwind to thread_main if a reboot is stopping them
// A host wait that only ends when asked (a service's blocking host call: bsd.c's sockets): a service registers its stop
// here once, and kernel_stop_threads runs every one as unwinding starts, before it waits for the guest threads - so a
// thread sitting in such a call wakes, returns through its svc, and reaches the reboot's safe point. The function runs
// on every reboot: it must be safe to call again.
void rt_unwind_hook(void (*fn)(void));

// ---- ui (runtime/nvn/metal.m)
int ui_run(void);  // window loop; returns the reboot kind requested (the window stays open)

// ---- helpers
void guest_call(Cpu *c, uint64_t addr);   // call guest function at addr (saves/restores x30)
uint64_t guest_sym(const char *name);     // cached loader_find_symbol, fatal if missing
void *hle_alloc(uint64_t size);           // zeroed guest-visible memory (never freed)
extern const char *g_romfs_dir;
// Captain Toad: Treasure Tracker, and the base its add-on contents are numbered from (services/fs.c, misc.c)
#define PROGRAM_ID 0x01009BF0072D4000ull
#define AOC_BASE_ID 0x01009BF0072D5000ull
#define CT_SEASON "\xe3\x82\xb7\xe3\x83\xbc\xe3\x82\xba\xe3\x83\xb3"  // (Captain Toad: its title menu's buttons, this and a number)
int fs_dlc_list(int32_t *out, int max);
