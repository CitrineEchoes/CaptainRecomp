// Windows guest window: placeholders, a section's pages mapped at a module's address and again as a code mod's RW alias
// (runtime/platform/windows_mem.c: platform.h's plat_reserve_guest, plat_commit, plat_share, plat_alias, plat_unalias,
// the exception handler's first-touch commit). Standalone: no game, no SDL, the real memory code.
//
// Build and run on a Windows host natively (the CI's windows-2022 runner: MSYS2 UCRT64 clang), or cross-built by clang's
// MinGW target and run under Wine on a Linux host:
//   clang --target=x86_64-w64-mingw32 -D_FILE_OFFSET_BITS=64 -D_POSIX_THREAD_SAFE_FUNCTIONS -D_CRT_RAND_S
//       -DWIN32_LEAN_AND_MEAN -DNOMINMAX -O1 -g -std=c11 -Iruntime -Iruntime/nvn
//       -o build/win_alias_test.exe tests/win_alias_test.c runtime/platform/windows_mem.c
//   WINEPREFIX=/tmp/wab-wineprefix WINEDEBUG=-all "<wine>" build/win_alias_test.exe
// (`make test-win-native` builds and runs this and the Windows runtime's other tests; `make test-win-alias` just this
// one. WINE=... for Proton-GE's, WIN_PREFIX=<a throwaway prefix>.)
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "platform.h"

// rt.h's layout (the real places), without its generated-code headers.
enum {
    TEST_GUEST_RESERVE_LO = 0x6FFF000000ull,  // GUEST_RESERVE_LO (the window starts at the code mod's rtld slot)
    TEST_GUEST_HI = 0x7320000000ull,          // GUEST_HI
    TEST_GUEST_LO = 0x7000000000ull,          // GUEST_LO (main starts here; the rtld slot is below it)
    TEST_MAIN_BASE = 0x7000000000ull,         // MAIN_BASE
    TEST_ALIAS_BASE = 0x7100000000ull,        // ALIAS_BASE (the code mod's aliases)
};

// windows_mem.c's questions, answered here: the placeholder window is what this test is about (in the game,
// runtime/codemod.c reads the files and runtime/dispatch.c handles watchpoints).
bool codemod_peek(void) { return true; }
bool rt_fault_watch(uint64_t fault_addr, uint64_t host_pc) {
    (void)fault_addr, (void)host_pc;
    return false;
}

static int g_checks, g_failed;
static void check(bool ok, const char *what) {
    g_checks++;
    if (!ok) g_failed++;
    printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
}

static void check64(uint64_t got, uint64_t want, const char *what) {
    g_checks++;
    bool ok = got == want;
    if (!ok) g_failed++;
    printf("%s  %s (%#llx, want %#llx)\n", ok ? "ok  " : "FAIL", what, (unsigned long long)got, (unsigned long long)want);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const uint64_t SHARE = TEST_MAIN_BASE;         // a module's address
    const uint64_t SIZE = 0x300000;           // 3 MB: 48 of the window's 64 KB chunks
    const uint64_t DST = TEST_ALIAS_BASE;          // 64 KB-congruent with MAIN_BASE (both 0 in their chunk)
    const uint64_t NEXT = TEST_MAIN_BASE + SIZE;   // the untouched placeholder after the view

    check(plat_reserve_guest(TEST_GUEST_RESERVE_LO, TEST_GUEST_HI), "reserve the guest window (placeholders)");

    // A private 3 MB commit at a module's place, as the loader makes before a module's code is copied in.
    plat_commit(SHARE, SIZE);
    check(*(volatile uint64_t *)(uintptr_t)SHARE == 0, "committed memory reads back zero");

    // Shared pages, then the same pages at another address: a write at one is at the other.
    check(plat_share(SHARE, SIZE), "plat_share at a module's address");
    check(*(volatile uint64_t *)(uintptr_t)SHARE == 0, "the shared pages are zero");
    *(volatile uint8_t *)(uintptr_t)(SHARE + 0x1234) = 0x5a;
    *(volatile uint8_t *)(uintptr_t)(SHARE + 0x200000) = 0xa5;
    check64(*(volatile uint8_t *)(uintptr_t)(SHARE + 0x1234), 0x5a, "a write at a non-zero 4 KB offset (0x1234)");
    check(plat_alias(DST, SHARE, SIZE), "plat_alias at a 64 KB-congruent address");
    check64(*(volatile uint8_t *)(uintptr_t)(DST + 0x1234), 0x5a, "the alias sees the original's write");
    check64(*(volatile uint8_t *)(uintptr_t)(DST + 0x200000), 0xa5, "the alias sees a write 2 MB in");
    *(volatile uint8_t *)(uintptr_t)(DST + 0x200005) = 0x3c;
    check64(*(volatile uint8_t *)(uintptr_t)(SHARE + 0x200005), 0x3c, "a write through the alias is the original's");
    *(volatile uint8_t *)(uintptr_t)(SHARE + 0x3001) = 0xc3;
    check64(*(volatile uint8_t *)(uintptr_t)(DST + 0x3001), 0xc3, "and back the other way");

    check(!plat_alias(TEST_ALIAS_BASE + 0x1000, SHARE, 0x1000), "an alias at a non-congruent address is refused");
    uint64_t pages[4], page = 0;
    check64((uint64_t)(int64_t)plat_written_pages(SHARE, SIZE, pages, 4, &page), (uint64_t)-1,
            "no write tracking in placeholder mode (plat_written_pages)");

    // A chunk nobody has committed, next to the view: the access violation handler commits it and the access is retried.
    check64(*(volatile uint64_t *)(uintptr_t)NEXT, 0, "the first touch next to the view (access violation) reads zero");
    *(volatile uint8_t *)(uintptr_t)(NEXT + 0x40) = 0x77;
    check64(*(volatile uint8_t *)(uintptr_t)(NEXT + 0x40), 0x77, "and is writable after the handler's commit");

    // Gone again: the window's own pages there, and a private commit at the same place is no longer the original's.
    check(plat_unalias(DST, SIZE), "plat_unalias");
    plat_commit(DST, 0x20000);
    *(volatile uint8_t *)(uintptr_t)(DST + 0x1234) = 0x99;
    check64(*(volatile uint8_t *)(uintptr_t)(SHARE + 0x1234), 0x5a, "after the unalias a write there isn't the original's");
    check64(*(volatile uint8_t *)(uintptr_t)(DST + 0x1000), 0, "a fresh commit where the alias was reads zero");

    // A congruent address whose offset in its 64 KB chunk isn't zero: the view starts below it, on the chunk's boundary.
    const uint64_t LOW_DST = TEST_ALIAS_BASE + 0x100000 + 0x2000, LOW_SRC = SHARE + 0x2000;
    check(plat_alias(LOW_DST, LOW_SRC, 0x1000), "plat_alias at a non-zero 64 KB offset (0x2000)");
    *(volatile uint8_t *)(uintptr_t)(LOW_DST + 0x10) = 0x66;  // (the source's SHARE + 0x2010)
    check64(*(volatile uint8_t *)(uintptr_t)(SHARE + 0x2010), 0x66, "a write through it is the source's");
    check(plat_unalias(LOW_DST, 0x1000), "plat_unalias of the non-zero-offset alias");

    // The in-place reboot: every page of the guest's window back to an unbacked placeholder, then used again.
    check(plat_reset_guest(TEST_GUEST_LO, TEST_GUEST_HI), "plat_reset_guest");
    check64(*(volatile uint64_t *)(uintptr_t)SHARE, 0, "after the reset the window's first touch reads zero");
    plat_commit(SHARE, 0x10000);
    *(volatile uint8_t *)(uintptr_t)SHARE = 0x11;
    check64(*(volatile uint8_t *)(uintptr_t)SHARE, 0x11, "a fresh commit after the reset is writable");
    check(plat_share(SHARE, SIZE), "and a fresh share after the reset");
    *(volatile uint8_t *)(uintptr_t)(SHARE + 0x2fffff) = 0x22;
    check64(*(volatile uint8_t *)(uintptr_t)(SHARE + 0x2fffff), 0x22, "its last byte is writable");
    // A second share of the same range, as a reboot's rtld slot gets: the old view goes, the pages are new (zero).
    check(plat_share(SHARE, SIZE), "the same range shared again");
    check64(*(volatile uint8_t *)(uintptr_t)(SHARE + 0x2fffff), 0, "its pages are the new section's (zero)");

    printf("\n%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
