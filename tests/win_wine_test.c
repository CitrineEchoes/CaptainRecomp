// Wine detection is false on real Windows: runtime/gamebuild.c's zig_clang() asks ntdll for Wine's own export
// (GetModuleHandleW(L"ntdll.dll") + GetProcAddress(.., "wine_get_version")), and picks the compiler the setup builds
// the game code with from the answer - `zig clang` under Wine (zig cc's cache can't work there: NtLockFile), `zig cc`
// on Windows. If the check were true on Windows, every player's build would take the Wine-only path.
//
// The same program runs both places: on Windows the export must be absent (the check passes), and under Wine - a local
// run, where Wine's ntdll exports it - it says so and skips the check instead of failing. That skip is also what proves
// the probe works: it finds the export where it does exist.
//
// `make test-win-native` builds and runs it on Windows natively (MSYS2 UCRT64 clang, the CI's windows-2022 runner) or,
// cross-built by MinGW, under Wine on a Linux host.
#include <windows.h>

#include <stdio.h>
#include <stdlib.h>

static int checks, failures;

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    FARPROC wine = nt ? GetProcAddress(nt, "wine_get_version") : NULL;
    printf("ntdll.dll: %s, wine_get_version: %s\n", nt ? "loaded" : "NOT loaded", wine ? "present" : "absent");
    if (!nt) {
        checks++, failures++;
        printf("FAIL  GetModuleHandleW(L\"ntdll.dll\") returned NULL\n");
    } else if (wine) {
        const char *(*version)(void) = (const char *(*)(void))(void *)wine;
        printf("skip  Wine %s detected (a local run): on a real Windows host the export is absent\n", version());
    } else {
        checks++;
        printf("ok   wine_get_version is absent: real Windows, so zig_clang() is off and the setup builds with `zig cc`\n");
    }
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
