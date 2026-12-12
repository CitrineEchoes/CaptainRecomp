// The Windows guest address space (runtime/platform.h): the window is reserved up front and committed per region. The
// placeholder path below (64 KB placeholders, so a section's pages can be mapped at a module's own address and mapped
// again as an alias: plat_share / plat_alias) was for code mods, removed: nothing takes it now. Its own file:
// tests/win_alias_test.c compiles it on a Linux host, and windows.c has no use for any of it.
//
// Placeholders (Windows 10 1803): VirtualAlloc2(MEM_RESERVE | MEM_RESERVE_PLACEHOLDER) reserves pages without backing
// them, and a view of a pagefile-backed section can replace exactly one placeholder (MapViewOfFile3,
// MEM_REPLACE_PLACEHOLDER). A placeholder can't start or end inside an older reservation, so the window has to be
// reserved as placeholders before anything is mapped into it. plat_reserve_guest makes the plain reservation (with write
// tracking).
#include <windows.h>
#include <stdio.h>

#include "../platform.h"

// VirtualAlloc2 / MapViewOfFile3 / UnmapViewOfFile2 are exported by kernelbase.dll (Windows 10 1803+), not by the
// kernel32.lib older SDKs link against: looked up at run time, so an older Windows still starts (with the plain
// reservation).
typedef PVOID (WINAPI *VirtualAlloc2Fn)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER *, ULONG);
typedef PVOID (WINAPI *MapViewOfFile3Fn)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER *, ULONG);
typedef BOOL (WINAPI *UnmapViewOfFile2Fn)(HANDLE, PVOID, ULONG);
static VirtualAlloc2Fn pVirtualAlloc2;
static MapViewOfFile3Fn pMapViewOfFile3;
static UnmapViewOfFile2Fn pUnmapViewOfFile2;

#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif

static bool placeholders_available(void) {
    HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    if (!kb) kb = LoadLibraryW(L"kernelbase.dll");
    if (!kb) return false;
    pVirtualAlloc2 = (VirtualAlloc2Fn)(void *)GetProcAddress(kb, "VirtualAlloc2");
    pMapViewOfFile3 = (MapViewOfFile3Fn)(void *)GetProcAddress(kb, "MapViewOfFile3");
    pUnmapViewOfFile2 = (UnmapViewOfFile2Fn)(void *)GetProcAddress(kb, "UnmapViewOfFile2");
    return pVirtualAlloc2 && pMapViewOfFile3 && pUnmapViewOfFile2;
}

// The guest window, and how it was reserved. The bounds are shared with windows.c (plat_guest_bytes, plat_mem_map_log).
uint64_t g_lo, g_hi;
static bool g_placeholders;   // the window is 64 KB placeholders (never now: see the top)
static bool g_write_watch;    // the plain reservation tracks writes (the renderer's vertex / index cache)
bool g_report_crashes;        // windows.c plat_crash_handler_install: the crash handler (and rt_fault_watch) is in
#define COMMIT_CHUNK 0x10000ull  // the allocation granularity: placeholders, sections and views start and end on it

bool win_guest_placeholders(void) { return g_placeholders; }

// ---- layout of the placeholder window
static bool inside_window(uint64_t addr, uint64_t size) {
    return addr >= g_lo && size && addr + size <= g_hi;
}

static bool query(uint64_t addr, MEMORY_BASIC_INFORMATION *mi) {
    return VirtualQuery((void *)(uintptr_t)addr, mi, sizeof *mi) == sizeof *mi;
}

static bool is_placeholder(const MEMORY_BASIC_INFORMATION *mi) {
    return mi->State == MEM_RESERVE && mi->Type == MEM_PRIVATE;
}

// [at, at + size): no committed pages (views_only: no mapped ones). A code mod's alias destination is the window's own
// placeholders: something else mapped or committed there must not be replaced. at and size are 64 KB multiples.
static bool range_uncommitted(uint64_t at, uint64_t size, bool views_only) {
    for (uint64_t p = at; p < at + size; p += COMMIT_CHUNK) {
        MEMORY_BASIC_INFORMATION mi;
        if (!query(p, &mi)) return false;
        if (mi.State == MEM_COMMIT && (!views_only || mi.Type == MEM_MAPPED)) return false;
    }
    return true;
}

// A placeholder boundary at `at`: if a larger placeholder covers it, [at, at + 64 KB) becomes a placeholder of its own.
// (VirtualFree with MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER splits a placeholder; the range stays reserved as a placeholder.)
// The query's BaseAddress is where it was asked on Wine (a placeholder region reports back to the allocation's end, not
// from its base), so the allocation's own base says whether `at` already starts one.
static bool split_placeholder_at(uint64_t at) {
    MEMORY_BASIC_INFORMATION mi;
    if (!query(at, &mi) || !is_placeholder(&mi)) return true;  // (free, or committed: nothing to split)
    if ((uint64_t)(uintptr_t)mi.AllocationBase == at) return true;
    if (!VirtualFree((void *)(uintptr_t)at, (SIZE_T)COMMIT_CHUNK, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
        DWORD e = GetLastError();
        if (e == ERROR_INVALID_ADDRESS) return true;  // (already its own placeholder: nothing to split)
        fprintf(stderr, "[plat] split placeholder at %llx: %lu\n", (unsigned long long)at, e);
        return false;
    }
    return true;
}

// [at, at + size) back to free space: its placeholders and private commits released, a view in it unmapped (the view must
// be one of ours: every view in the window is, and was mapped over a placeholder). The caller then reserves one
// placeholder or maps a view exactly there. at and size are 64 KB multiples.
static bool clear_range(uint64_t at, uint64_t size) {
    uint64_t end = at + size;
    if (!split_placeholder_at(at) || !split_placeholder_at(end)) return false;
    for (uint64_t p = at; p < end;) {
        if (!split_placeholder_at(p)) return false;
        MEMORY_BASIC_INFORMATION mi;
        if (!query(p, &mi)) return false;
        uint64_t b = (uint64_t)(uintptr_t)mi.BaseAddress, len = mi.RegionSize;
        uint64_t ab = (uint64_t)(uintptr_t)mi.AllocationBase;
        if (b + len > end || (mi.State != MEM_FREE && (ab < at || ab >= end))) {
            fprintf(stderr, "[plat] %llx+%llx: a %s region at %llx+%llx crosses it\n", (unsigned long long)at,
                    (unsigned long long)size, mi.State == MEM_FREE ? "free" : "mapped", (unsigned long long)b,
                    (unsigned long long)len);
            return false;
        }
        if (mi.State == MEM_FREE) { p = b + len; continue; }
        if (mi.State == MEM_COMMIT && mi.Type == MEM_MAPPED) {
            if (!pUnmapViewOfFile2(GetCurrentProcess(), (void *)(uintptr_t)b, MEM_PRESERVE_PLACEHOLDER) &&
                !UnmapViewOfFile((void *)(uintptr_t)b)) {
                fprintf(stderr, "[plat] unmap %llx+%llx: %lu\n", (unsigned long long)b, (unsigned long long)len, GetLastError());
                return false;
            }
            continue;  // (a placeholder where the view was: released next time round)
        }
        if (!VirtualFree((void *)(uintptr_t)ab, 0, MEM_RELEASE)) {
            fprintf(stderr, "[plat] release %llx+%llx: %lu\n", (unsigned long long)ab, (unsigned long long)len, GetLastError());
            return false;
        }
        // (re-query: a region can hold more than one allocation)
    }
    return true;
}

// [at, at + size) a single placeholder of exactly that size (and nothing in it).
static bool single_placeholder(uint64_t at, uint64_t size) {
    if (!clear_range(at, size)) return false;
    void *p = pVirtualAlloc2(NULL, (void *)(uintptr_t)at, (SIZE_T)size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                             PAGE_NOACCESS, NULL, 0);
    if (p != (void *)(uintptr_t)at) {
        fprintf(stderr, "[plat] placeholder %llx+%llx: %lu\n", (unsigned long long)at, (unsigned long long)size, GetLastError());
        return false;
    }
    return true;
}

// One 64 KB placeholder replaced by private committed pages (the first touch).
static bool commit_range(uint64_t at, uint64_t size) {
    if (!single_placeholder(at, size)) return false;
    void *p = pVirtualAlloc2(NULL, (void *)(uintptr_t)at, (SIZE_T)size, MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER,
                             PAGE_READWRITE, NULL, 0);
    if (p != (void *)(uintptr_t)at) {
        fprintf(stderr, "[plat] commit %llx+%llx: %lu\n", (unsigned long long)at, (unsigned long long)size, GetLastError());
        return false;
    }
    return true;
}

static bool commit_chunk(uint64_t at) { return commit_range(at, COMMIT_CHUNK); }

// The sections the modules' (and the mod's) pages come from, and the views a code mod's aliases put at another address.
enum { MAX_SHARES = 8, MAX_ALIASES = 32 };
typedef struct { uint64_t view, size; } Alias;  // the alias' whole view (it may start below the address the mod asked for)
typedef struct { uint64_t addr, size; HANDLE section; } Share;
static Share g_share[MAX_SHARES];
static int g_nshare;
static Alias g_alias[MAX_ALIASES];
static int g_nalias;

// ---- the window's reservation
static LONG CALLBACK vectored_handler(EXCEPTION_POINTERS *ep) {
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    uint64_t fa = er->ExceptionInformation[1];
    if (fa < g_lo || fa >= g_hi) {
        // (not the window: a watchpoint, or the crash handler's report)
        if (g_report_crashes && rt_fault_watch(fa, ep->ContextRecord->Rip)) return EXCEPTION_CONTINUE_EXECUTION;
        return EXCEPTION_CONTINUE_SEARCH;
    }
    MEMORY_BASIC_INFORMATION mi;
    if (!query(fa, &mi)) return EXCEPTION_CONTINUE_SEARCH;
    if (mi.State == MEM_RESERVE && (g_placeholders ? is_placeholder(&mi) : true)) {
        // The first touch of a window page nobody has backed yet (the guest's own heap / stack / data): commit the
        // 64 KB chunk it is in. Next to a view (or on one): not a placeholder, so the access is a real fault.
        uint64_t chunk = fa & ~(COMMIT_CHUNK - 1);
        if (g_placeholders ? commit_chunk(chunk)
                           : VirtualAlloc((void *)(uintptr_t)chunk, (SIZE_T)COMMIT_CHUNK, MEM_COMMIT, PAGE_READWRITE) != NULL)
            return EXCEPTION_CONTINUE_EXECUTION;
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (g_report_crashes && rt_fault_watch(fa, ep->ContextRecord->Rip)) return EXCEPTION_CONTINUE_EXECUTION;
    return EXCEPTION_CONTINUE_SEARCH;
}

bool plat_reserve_guest(uint64_t lo, uint64_t hi) {
    g_placeholders = false;
    void *p = VirtualAlloc((void *)(uintptr_t)lo, hi - lo, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_READWRITE);
    if (p == (void *)(uintptr_t)lo) g_write_watch = true;
    else p = VirtualAlloc((void *)(uintptr_t)lo, hi - lo, MEM_RESERVE, PAGE_READWRITE);
    if (p != (void *)(uintptr_t)lo) return false;
    g_lo = lo;
    g_hi = hi;
    AddVectoredExceptionHandler(1, vectored_handler);
    return true;
}

bool plat_reserve_guest_space(uint64_t lo, uint64_t hi) { return plat_reserve_guest(lo, hi); }

void plat_commit(uint64_t addr, uint64_t size) {
    if (!size) return;
    if (!g_placeholders) {
        uint64_t a = addr & ~0xFFFull, e = (addr + size + 0xFFF) & ~0xFFFull;
        if (!VirtualAlloc((void *)(uintptr_t)a, e - a, MEM_COMMIT, PAGE_READWRITE))
            fprintf(stderr, "[plat] commit %llx+%llx failed (%lu)\n", (unsigned long long)addr,
                    (unsigned long long)size, GetLastError());
        return;
    }
    // Placeholders are 64 KB: a range is committed to its 64 KB bounds. A run of placeholders (the game's heap, a module's
    // image: a gigabyte and more at once) becomes one placeholder and one commit, not one allocation per chunk.
    uint64_t a = addr & ~(COMMIT_CHUNK - 1), e = (addr + size + COMMIT_CHUNK - 1) & ~(COMMIT_CHUNK - 1);
    for (uint64_t at = a; at < e;) {
        MEMORY_BASIC_INFORMATION mi;
        if (!query(at, &mi)) {
            fprintf(stderr, "[plat] commit %llx+%llx: query %llx failed (%lu)\n", (unsigned long long)addr,
                    (unsigned long long)size, (unsigned long long)at, GetLastError());
            return;
        }
        uint64_t region_end = (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize;
        if (region_end > e || region_end < at) region_end = e;
        if (mi.State == MEM_COMMIT) { at = region_end > at ? region_end : at + COMMIT_CHUNK; continue; }  // (private or a view)
        uint64_t stop = e;
        for (uint64_t p = region_end; p < e;) {  // (the run of uncommitted memory ends at the next committed region)
            MEMORY_BASIC_INFORMATION next;
            if (!query(p, &next)) break;
            if (next.State == MEM_COMMIT) { stop = p; break; }
            uint64_t next_end = (uint64_t)(uintptr_t)next.BaseAddress + next.RegionSize;
            p = next_end > p ? next_end : p + COMMIT_CHUNK;
        }
        if (!commit_range(at, stop - at)) return;
        at = stop;
    }
}

// Decommit everything: placeholders again (the pages come back zeroed when committed again, lazily), the window claimed.
bool plat_reset_guest(uint64_t lo, uint64_t hi) {
    if (!g_placeholders) return VirtualFree((void *)(uintptr_t)lo, hi - lo, MEM_DECOMMIT) != 0;
    // The mod's aliases are views of the modules' sections: gone before the sections' own views.
    for (int i = 0; i < g_nalias;) {
        Alias a = g_alias[i];
        if (a.view + a.size > lo && a.view < hi) {
            if (!pUnmapViewOfFile2(GetCurrentProcess(), (void *)(uintptr_t)a.view, MEM_PRESERVE_PLACEHOLDER)) return false;
            g_alias[i] = g_alias[--g_nalias];
            continue;
        }
        i++;
    }
    for (int i = 0; i < g_nshare;) {
        Share s = g_share[i];
        if (s.addr + s.size > lo && s.addr < hi) {
            if (!pUnmapViewOfFile2(GetCurrentProcess(), (void *)(uintptr_t)s.addr, MEM_PRESERVE_PLACEHOLDER)) return false;
            CloseHandle(s.section);
            g_share[i] = g_share[--g_nshare];
            continue;
        }
        i++;
    }
    if (!split_placeholder_at(lo)) return false;
    for (uint64_t p = lo; p < hi;) {
        MEMORY_BASIC_INFORMATION mi;
        if (!query(p, &mi)) return false;
        uint64_t b = (uint64_t)(uintptr_t)mi.BaseAddress, len = mi.RegionSize;
        if (b < lo) { b = lo, len -= lo - (uint64_t)(uintptr_t)mi.BaseAddress; }
        if (b + len > hi) len = hi - b;
        if (mi.State == MEM_FREE) {
            void *q = pVirtualAlloc2(NULL, (void *)(uintptr_t)b, (SIZE_T)len, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                     PAGE_NOACCESS, NULL, 0);
            if (q != (void *)(uintptr_t)b) return false;
            p = b + len;
            continue;
        }
        if (mi.State == MEM_COMMIT && mi.Type == MEM_PRIVATE) {
            if (!VirtualFree((void *)(uintptr_t)b, 0, MEM_RELEASE)) return false;
            continue;  // (re-query: the freed range is free and gets its placeholder)
        }
        if (mi.State == MEM_COMMIT && mi.Type == MEM_MAPPED) {  // (a view nothing tracks: shouldn't happen)
            if (!pUnmapViewOfFile2(GetCurrentProcess(), (void *)(uintptr_t)b, MEM_PRESERVE_PLACEHOLDER)) return false;
            continue;
        }
        p = b + len;
    }
    return true;
}

int plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint64_t *page) {
    if (g_placeholders || !g_write_watch || addr < g_lo || addr + size > g_hi || max <= 0) return -1;
    ULONG_PTR n = (ULONG_PTR)max;
    DWORD gran = 4096;
    if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, (void *)(uintptr_t)addr, (SIZE_T)size, (PVOID *)pages, &n, &gran) != 0) return -1;
    *page = gran;
    if (n >= (ULONG_PTR)max) ResetWriteWatch((void *)(uintptr_t)addr, (SIZE_T)size);  // (more than fit: caller takes all)
    return (int)n;
}

int plat_protect(uint64_t addr, uint64_t size, int prot) {
    DWORD p = prot == PLAT_PROT_NONE ? PAGE_NOACCESS : prot == PLAT_PROT_READ ? PAGE_READONLY : PAGE_READWRITE, old;
    if (addr >= g_lo && addr < g_hi) plat_commit(addr, size);
    return VirtualProtect((void *)(uintptr_t)addr, size, p, &old) ? 0 : -1;
}

// ---- shared pages and their aliases (a code mod's RW view of the modules' code: platform.h, kernel.c svcMapProcessMemory)
// A pagefile-backed section's pages can be mapped twice: once at the module's address (plat_share) and once wherever the
// mod writes (plat_alias). Both views are replaced placeholders, so the views have to be exactly the placeholders' sizes;
// the window's 64 KB chunks are split, freed and reserved again to make one of the right size and place.
bool plat_share(uint64_t addr, uint64_t size) {
    if (!g_placeholders || !inside_window(addr, size)) return false;
    uint64_t a = addr & ~(COMMIT_CHUNK - 1), e = (addr + size + COMMIT_CHUNK - 1) & ~(COMMIT_CHUNK - 1);
    // A second share of a range already shared (a reboot's rtld slot): its old view goes first.
    for (int i = 0; i < g_nshare;) {
        Share s = g_share[i];
        if (s.addr < e && a < s.addr + s.size) {
            if (s.addr < a || s.addr + s.size > e) {
                fprintf(stderr, "[plat] share %llx+%llx over the shared %llx+%llx\n", (unsigned long long)a,
                        (unsigned long long)(e - a), (unsigned long long)s.addr, (unsigned long long)s.size);
                return false;
            }
            if (!pUnmapViewOfFile2(GetCurrentProcess(), (void *)(uintptr_t)s.addr, MEM_PRESERVE_PLACEHOLDER)) return false;
            CloseHandle(s.section);
            g_share[i] = g_share[--g_nshare];
            continue;
        }
        i++;
    }
    if (g_nshare == MAX_SHARES) return false;
    if (!range_uncommitted(a, e - a, true)) {
        fprintf(stderr, "[plat] share %llx+%llx: another view is in it\n", (unsigned long long)a,
                (unsigned long long)(e - a));
        return false;
    }
    if (!single_placeholder(a, e - a)) return false;
    HANDLE sec = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, (DWORD)((e - a) >> 32), (DWORD)(e - a), NULL);
    if (!sec) {
        fprintf(stderr, "[plat] share %llx+%llx: no section (%lu)\n", (unsigned long long)a, (unsigned long long)(e - a), GetLastError());
        return false;
    }
    void *v = pMapViewOfFile3(sec, GetCurrentProcess(), (void *)(uintptr_t)a, 0, (SIZE_T)(e - a), MEM_REPLACE_PLACEHOLDER,
                              PAGE_READWRITE, NULL, 0);
    if (v != (void *)(uintptr_t)a) {
        fprintf(stderr, "[plat] share %llx+%llx: no view (%lu)\n", (unsigned long long)a, (unsigned long long)(e - a), GetLastError());
        CloseHandle(sec);
        return false;
    }
    g_share[g_nshare++] = (Share){a, e - a, sec};
    return true;
}

bool plat_alias(uint64_t dst, uint64_t src, uint64_t size) {
    if (!g_placeholders || !inside_window(dst, size) || !inside_window(src, size)) return false;
    if (dst < src + size && src < dst + size) return false;  // (the alias is somewhere else)
    // A view starts on a 64 KB boundary and takes the section at a 64 KB offset: the address the mod asked for can only
    // be the source's bytes if the two have the same place in their 64 KB chunks. (LibHakkun's mapRoToRw picks the
    // alias from the free pages it finds; the SMOO-Plus fork picks congruent ones, the official binary doesn't.)
    if ((dst & (COMMIT_CHUNK - 1)) != (src & (COMMIT_CHUNK - 1))) {
        fprintf(stderr, "[plat] alias %llx of %llx+%llx: the addresses are %llx and %llx in their 64 KB chunks\n",
                (unsigned long long)dst, (unsigned long long)src, (unsigned long long)size,
                (unsigned long long)(dst & (COMMIT_CHUNK - 1)), (unsigned long long)(src & (COMMIT_CHUNK - 1)));
        return false;
    }
    Share *sh = NULL;
    for (int i = 0; i < g_nshare; i++)
        if (src >= g_share[i].addr && src + size <= g_share[i].addr + g_share[i].size) sh = &g_share[i];
    if (!sh) {
        fprintf(stderr, "[plat] alias %llx of %llx+%llx: the source isn't shared\n", (unsigned long long)dst,
                (unsigned long long)src, (unsigned long long)size);
        return false;
    }
    if (g_nalias == MAX_ALIASES) return false;
    uint64_t low = src & (COMMIT_CHUNK - 1);  // (the same in dst: congruent)
    uint64_t v = dst - low;                   // the view's 64 KB boundary
    uint64_t vsize = (low + size + COMMIT_CHUNK - 1) & ~(COMMIT_CHUNK - 1);
    uint64_t off = (src - low) - sh->addr;    // the section's 64 KB boundary under the source
    if (off + vsize > sh->size) {
        fprintf(stderr, "[plat] alias %llx of %llx+%llx: past its section (+%llx)\n", (unsigned long long)dst,
                (unsigned long long)src, (unsigned long long)size, (unsigned long long)(sh->size - off));
        return false;
    }
    if (!range_uncommitted(v, vsize, false)) {
        fprintf(stderr, "[plat] alias %llx of %llx+%llx: %llx+%llx is in use\n", (unsigned long long)dst,
                (unsigned long long)src, (unsigned long long)size, (unsigned long long)v, (unsigned long long)vsize);
        return false;
    }
    if (!single_placeholder(v, vsize)) return false;
    void *view = pMapViewOfFile3(sh->section, GetCurrentProcess(), (void *)(uintptr_t)v, off, (SIZE_T)vsize,
                                 MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0);
    if (view != (void *)(uintptr_t)v) {
        fprintf(stderr, "[plat] alias %llx of %llx+%llx: no view (%lu)\n", (unsigned long long)dst, (unsigned long long)src,
                (unsigned long long)size, GetLastError());
        return false;
    }
    g_alias[g_nalias++] = (Alias){v, vsize};
    return true;
}

bool plat_unalias(uint64_t dst, uint64_t size) {
    if (!g_placeholders) return false;
    for (int i = 0; i < g_nalias; i++) {
        Alias *a = &g_alias[i];
        if (dst < a->view || dst + size > a->view + a->size) continue;
        if (!pUnmapViewOfFile2(GetCurrentProcess(), (void *)(uintptr_t)a->view, MEM_PRESERVE_PLACEHOLDER)) return false;
        g_alias[i] = g_alias[--g_nalias];
        return true;
    }
    return false;
}
