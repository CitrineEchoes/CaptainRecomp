// The DLC: see dlc.h.
#include "dlc.h"
#include <dirent.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#elif !defined(__APPLE__)
#include <spawn.h>
extern char **environ;
#endif
#include <SDL3/SDL.h>
#include "platform.h"
#include "romfs_build.h"
#include "rt.h"
#include "settings.h"

static bool is_file(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}
static bool is_folder(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

// The file the game itself looks for (Application::init): an older version of the DLC is without it, and 1.4.2 refuses that
static bool is_dlc(const char *dir) {
    char p[1400];
    snprintf(p, sizeof p, "%s/ObjectData/RisingDangerStep.szs", dir);
    if (!is_file(p)) return false;
    snprintf(p, sizeof p, "%s/StageData", dir);
    return is_folder(p);
}
bool dlc_is_folder(const char *dir) {
    char p[1300];
    snprintf(p, sizeof p, "%s/romfs", dir);
    return is_dlc(dir) || is_dlc(p);
}
static bool find_in(const char *dir, int depth, char *out, size_t n) {
    if (is_dlc(dir)) return (size_t)snprintf(out, n, "%s", dir) < n;
    if (depth >= 4) return false;
    DIR *d = opendir(dir);
    if (!d) return false;
    bool found = false;
    struct dirent *e;
    while (!found && (e = readdir(d))) {
        if (e->d_name[0] == '.' || !strcmp(e->d_name, "StageData") || !strcmp(e->d_name, "ObjectData")) continue;
        char p[1200];
        if ((size_t)snprintf(p, sizeof p, "%s/%s", dir, e->d_name) < sizeof p && is_folder(p)) found = find_in(p, depth + 1, out, n);
    }
    closedir(d);
    return found;
}
bool dlc_find(const char *dir, char *out, size_t n) { return find_in(dir, 0, out, n); }

bool dlc_installed(void) { return is_file(DLC_FILE); }

bool dlc_install(const char *dir, void (*progress)(uint64_t, uint64_t), char *why, size_t why_size) {
    static const char tmp[] = DLC_FILE ".new";
    mkdir("dlc", 0755);
    if (!romfs_build(dir, tmp, progress, why, why_size)) {
        LOG("[dlc] %s: %s\n", dir, why);
        return false;
    }
#ifdef _WIN32
    remove(DLC_FILE);  // (its rename doesn't replace)
#endif
    if (rename(tmp, DLC_FILE) != 0) {
        snprintf(why, why_size, "can't write %s", DLC_FILE);
        remove(tmp);
        return false;
    }
    LOG("[dlc] added from %s\n", dir);
    return true;
}

// ---- added from the menu
static atomic_int g_job = DLC_NONE;  // (what the last try came to: NONE, BUSY, BAD, FAILED)
static _Atomic float g_frac;
static atomic_bool g_added;  // in this run: the game, which looks for it when it starts, doesn't have it yet
static void job_progress(uint64_t done, uint64_t total) { if (total) g_frac = (float)((double)done / (double)total); }
static void *job(void *a) {
    char dir[1200], why[256] = "";
    int r = DLC_NONE;
    if (!dlc_find(a, dir, sizeof dir)) r = DLC_BAD, LOG("[dlc] not the DLC: %s\n", (char *)a);
    else if (!dlc_install(dir, job_progress, why, sizeof why)) r = DLC_FAILED;
    else g_added = true;
    free(a);
    g_job = r;
    return NULL;
}
void dlc_add(const char *dir) {
    int was = atomic_load(&g_job);
    if (was == DLC_BUSY || dlc_installed() || !atomic_compare_exchange_strong(&g_job, &was, DLC_BUSY)) return;
    g_frac = 0;
    pthread_t t;
    char *d = strdup(dir);
    if (pthread_create(&t, NULL, job, d) == 0) pthread_detach(t);
    else job(d);
}
int dlc_state(float *frac) {
    int s = atomic_load(&g_job);
    if (frac) *frac = g_frac;
    if (s == DLC_BUSY) return s;
    return !dlc_installed() ? s : atomic_load(&g_added) ? DLC_RESTART : DLC_ON;
}

// A new process of the same command, told to wait for this one to end (updater.c updater_startup); this one then closes
// as the menu's Quit does
void dlc_restart(void) {
    LOG("[dlc] the game starts again\n");
    settings_save();
#if defined(__APPLE__)
    plat_exec(NULL);
#elif defined(_WIN32)
    wchar_t pid[32];
    _snwprintf(pid, 32, L"%lu", GetCurrentProcessId());
    SetEnvironmentVariableW(L"CTOAD_WAIT_PID", pid);
    STARTUPINFOW si = {.cb = sizeof si};
    PROCESS_INFORMATION pi;
    wchar_t *cmd = _wcsdup(GetCommandLineW());
    BOOL ok = CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    SetEnvironmentVariableW(L"CTOAD_WAIT_PID", NULL);
    free(cmd);
    if (!ok) { LOG("[dlc] it didn't start\n"); return; }
    CloseHandle(pi.hThread), CloseHandle(pi.hProcess);
#else
    static char args[65536];
    char exe[4096], pid[32], *argv[256];
    FILE *f = fopen("/proc/self/cmdline", "rb");
    size_t n = f ? fread(args, 1, sizeof args - 1, f) : 0;
    if (f) fclose(f);
    int k = 0;
    for (size_t i = 0; i < n && k < 255; i += strlen(args + i) + 1) argv[k++] = args + i;
    argv[k] = NULL;
    if (!k || !plat_exe_path(exe, sizeof exe)) { LOG("[dlc] it didn't start\n"); return; }
    const char *ai = getenv("APPIMAGE");  // (the AppImage itself: its mounted folder goes away with this process)
    if (ai && *ai == '/') snprintf(exe, sizeof exe, "%s", ai), argv[0] = exe;
    snprintf(pid, sizeof pid, "%d", (int)getpid());
    setenv("CTOAD_WAIT_PID", pid, 1);
    pid_t child;
    int err = posix_spawn(&child, exe, NULL, NULL, argv, environ);
    unsetenv("CTOAD_WAIT_PID");
    if (err) { LOG("[dlc] it didn't start: %s\n", strerror(err)); return; }
#endif
    SDL_Event q = {0};
    q.type = SDL_EVENT_QUIT;
    SDL_PushEvent(&q);
}
