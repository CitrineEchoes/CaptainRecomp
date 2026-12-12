// What bsd.c, sfdnsres.c and runtime/kernel.c (linked for g_rt_unwind) expect from the rest of the runtime, for
// tests/bsd_test.c. No guest thread ever runs here: the core gate, the crash handler, the renderer and IPC do nothing.
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "../runtime/hle.h"

// (the core gate and the reboot hook call are kernel.c's own: no guest thread runs here, so the gate does nothing and
// the reboot test drives kernel_stop_threads, which runs the host-wait hook bsd.c registered)

uint64_t plat_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
void plat_sleep_until_ns(uint64_t t) {
    struct timespec ts = {(time_t)(t / 1000000000ull), (long)(t % 1000000000ull)};
    nanosleep(&ts, NULL);
}
void plat_commit(uint64_t addr, uint64_t size) { (void)addr, (void)size; }
void plat_thread_guest_priority(bool high) { (void)high; }
const char *plat_symbol(uint64_t pc, uint64_t *offset) { (void)pc, *offset = 0; return NULL; }
void plat_print_backtrace(void) {}

void rt_fatal_trace(void) {
    fprintf(stderr, "FATAL in the BSD test\n");
    _Exit(2);
}
void rt_print_guest_chain(const Cpu *c) { (void)c; }
void crash_handler_install(void) {}

void guest_call(Cpu *c, uint64_t addr) { (void)c, (void)addr; }
int ipc_handle_request(Cpu *c, uint32_t handle) { (void)c, (void)handle; return 0; }
uint32_t ipc_connect_named_port(const char *name) { (void)name; return 0; }

#ifdef _WIN32
// (kernel.c's Windows thread creation and join, runtime/platform/windows.c's: no guest thread is started here, so
// neither is reached - kernel_stop_threads joins nothing - but the link needs them on a Windows build)
void *plat_thread_start_reserved(void *(*fn)(void *), void *arg, uint64_t stack) {
    (void)fn, (void)arg, (void)stack;
    return NULL;
}
void plat_thread_join(void *h) { (void)h; }
#endif

// (kernel.c's other links: the frame count, sampling, the VSync event, the renderer's heap and exit - nothing of it
// loads here)
volatile int g_fnprof;
Module g_modules[5];
int g_nmodules;
uint64_t renderer_present_count(void) { return 0; }
Module *loader_module(const char *name) { (void)name; return NULL; }
int plat_protect(uint64_t addr, uint64_t size, int prot) { (void)addr, (void)size, (void)prot; return 0; }

void sampler_main_thread(void *arg) { (void)arg; }
uint32_t vi_vsync_handle(void) { return 0; }
void backend_prepare_guest_heap(void) {}
void vk_exit_now(void) { _Exit(3); }
