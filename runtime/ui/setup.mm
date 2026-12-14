// The installer (setup.h): shown at the first start, drawn by the menu (menu.mm calls setup_draw in setup mode, with
// its ImGui context, fonts and input) over the pixel-art backdrop (backdrop.mm). The player picks:
//   - the game: their own Captain Toad: Treasure Tracker 1.4.2, as an extracted folder (exefs + romfs, the update already
//     applied). Only that: no NSP / XCI files, no prod.keys, no separate update, no mods (the owner's decision);
//   - the DLC (Special Episode), if they have it: its extracted folder, beside the game's (runtime/dlc.h);
//   - the install folder (default: this program's folder; another one gets a copy of the program first).
// A thread then does the work: the code modules into the data root's extracted/exefs, the RomFS image
// (extracted/romfs.bin, the only copy of the game data, plus the videos as files), the game code recompiled on this
// PC (runtime/gamebuild.c), and every shader compiled ahead (nvn/vulkan/device.c vk_prepare_install, with the
// release's pipeline seed): later starts go straight to the game. An app update with new game code rebuilds only that.
#include <SDL3/SDL.h>
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <algorithm>
#include <atomic>
#include <string>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/statvfs.h>
#endif

#include "imgui.h"
#include "imgui_internal.h"  // (SetFocusID, NavCursorVisible: the start page's cursor)
#include "theme.h"
#include "option_rows.h"
#include "i18n.h"
#include "backdrop.h"

#ifdef __APPLE__
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#endif
#include "menu.h"
#include "setup.h"

#ifndef __APPLE__
#endif
extern "C" {
#include "../diagnostics.h"
#include "../dlc.h"
#include "../gamebuild.h"
#include "../gamelib.h"
#include "../paths.h"
#include "../platform.h"
#include "../romfs_build.h"
#include "../rt.h"
#include "../switch2.h"
#include "../settings.h"
#include "../version.h"
#ifdef __APPLE__
void *ui_metal_layer(void);
void *ui_metal_device(void);
#else
bool vk_frame_begin(const float clear[4]);
void vk_frame_end(const char *shot_path);
void *vk_frame_cmd(void);
int vk_prepare_install(void (*progress)(int phase, int done, int total), volatile int *cancel);
#endif
void ui_window_init(void);
SDL_Window *ui_window(void);
}

// ------------------------------------------------------------------ files
static bool file_exists(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0;
}
static bool is_dir(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}
static std::string lower(std::string s) {
    for (auto &c : s) c = (char)tolower((unsigned char)c);
    return s;
}
static std::string ext_of(const std::string &p) {
    size_t d = p.find_last_of('.'), s = p.find_last_of("/\\");
    return d == std::string::npos || (s != std::string::npos && d < s) ? "" : lower(p.substr(d));
}
static std::string dir_of(const std::string &p) {
    size_t s = p.find_last_of("/\\");
    return s == std::string::npos ? "." : p.substr(0, s);
}

static bool data_there(const std::string &root) {  // the RomFS image, or (a source checkout) the folder main.c makes it from
    return file_exists(root + "/romfs.bin") || is_dir(root + "/romfs/StageData");
}

bool setup_ready(const char *root) {
    std::string r = root;
    if (loader_peek_game((r + "/exefs/main").c_str()) == GAME_OTHER || !data_there(r)) return false;
    return gamelib_present(root);
}

// exefs: the folder with main and main.npdm; romfs: the folder with StageData and SystemData (the game's data root).
// Found in the picked folder or a few levels below it (dumping tools nest them differently).
static int g_scan_errno;  // the first folder that couldn't be read while looking
static void find_game(const std::string &dir, int depth, std::string &exefs, std::string &romfs, std::string &package) {
    if (depth > 4 || (!exefs.empty() && !romfs.empty())) return;
    if (exefs.empty() && file_exists(dir + "/main") && file_exists(dir + "/main.npdm")) exefs = dir;
    if (romfs.empty() && is_dir(dir + "/StageData") && is_dir(dir + "/SystemData")) romfs = dir;
    DIR *d = opendir(dir.c_str());
    if (!d) {
        if (!g_scan_errno) g_scan_errno = errno ? errno : EACCES;
        LOG("[setup] can't read %s: %s\n", dir.c_str(), strerror(errno));
        return;
    }
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n[0] == '.') continue;
        std::string ext = ext_of(n);
        if (package.empty() && (ext == ".xci" || ext == ".nsp")) package = dir + "/" + n;
        if (n != "StageData" && n != "ObjectData" && is_dir(dir + "/" + n)) sub.push_back(dir + "/" + n);
    }
    closedir(d);
    std::sort(sub.begin(), sub.end());
    for (auto &s : sub) find_game(s, depth + 1, exefs, romfs, package);
}

static double free_gb(const char *dir) {  // < 0: unknown
#ifdef _WIN32
    wchar_t w[1100];
    ULARGE_INTEGER avail;
    MultiByteToWideChar(CP_UTF8, 0, dir, -1, w, 1100);
    return GetDiskFreeSpaceExW(w, &avail, NULL, NULL) ? (double)avail.QuadPart / 1e9 : -1;
#else
    struct statvfs s;
    return statvfs(dir, &s) == 0 ? (double)s.f_bavail * (double)s.f_frsize / 1e9 : -1;
#endif
}

static std::string norm(std::string s) {  // (comparing folders: one separator, one case on Windows)
    for (auto &c : s) {
        if (c == '\\') c = '/';
#ifdef _WIN32
        c = (char)tolower((unsigned char)c);
#endif
    }
    while (s.size() > 1 && s.back() == '/') s.pop_back();
    return s;
}

// ------------------------------------------------------------------ the choices (main thread; dialogs answer on any)
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static std::string g_pick_game;      // the game's folder
static std::string g_pick_dlc;       // the DLC's folder as picked, and the one in it with its files
static std::string g_dlc_dir;
static double g_dlc_gb;
static std::string g_dest;      // the install folder ("" = here)
static std::string g_here;      // this program's data root
static std::string g_notice;    // a problem with a choice, shown under it
static int g_notice_row = -1;

enum { ROW_GAME, ROW_DEST };

// The chosen game folder, checked as soon as it is chosen (its own thread: a big folder takes a moment to look through),
// so a problem shows there and not after Install. The work checks it again: the folder can change meanwhile.
struct GameCheck {
    bool ok = false;
    std::string exefs, romfs, version;  // (version: of a copy that is known, right or wrong)
    std::string head, hint;             // not ok: what is wrong, what is needed
    double need_gb = 0;                 // free space the install needs
};
static GameCheck check_game(const std::string &src);
enum { CK_NONE, CK_BUSY, CK_BAD, CK_OK };
static std::atomic<int> g_ck{CK_NONE};
static GameCheck g_check;  // (g_lock)
static unsigned g_ck_seq;  // (g_lock) the newest choice: an older one's answer is dropped
static std::atomic<int> g_dlc_ck{CK_NONE};  // the same for the DLC's folder
static unsigned g_dlc_seq;
static std::atomic<bool> g_confirm{false};  // Continue pressed on the first step (owner 2026-12-10: the DLC is chosen there too)

static void check_done(const GameCheck &c, unsigned seq) {
    pthread_mutex_lock(&g_lock);
    if (seq == g_ck_seq) g_check = c, g_ck = c.ok ? CK_OK : CK_BAD;
    pthread_mutex_unlock(&g_lock);
    if (!c.ok) LOG("[setup] not usable: %s - %s\n", c.head.c_str(), c.hint.c_str());
}
struct CheckJob { std::string path; unsigned seq; };
static void *check_thread(void *a) {
    CheckJob *j = (CheckJob *)a;
    check_done(check_game(j->path), j->seq);
    delete j;
    return NULL;
}
static void choose_game(const std::string &p) {
    LOG("[setup] game: %s\n", p.c_str());
    g_confirm = false;
    pthread_mutex_lock(&g_lock);
    g_pick_game = p;
    g_notice.clear(), g_notice_row = -1;
    unsigned seq = ++g_ck_seq;
    g_check = GameCheck();
    g_ck = CK_BUSY;
    pthread_mutex_unlock(&g_lock);
    CheckJob *j = new CheckJob{p, seq};
    pthread_t th;
    if (pthread_create(&th, NULL, check_thread, j) == 0) pthread_detach(th);
    else check_thread(j);
}
static void *check_dlc_thread(void *a) {
    CheckJob *j = (CheckJob *)a;
    char dir[1200];
    bool ok = dlc_find(j->path.c_str(), dir, sizeof dir);
    double gb = ok ? (double)romfs_dir_bytes(dir) / 1e9 : 0;
    LOG("[setup] DLC: %s in %s\n", ok ? dir : "(none)", j->path.c_str());
    pthread_mutex_lock(&g_lock);
    if (j->seq == g_dlc_seq) g_dlc_dir = ok ? dir : "", g_dlc_gb = gb, g_dlc_ck = ok ? CK_OK : CK_BAD;
    pthread_mutex_unlock(&g_lock);
    delete j;
    return NULL;
}
static void choose_dlc(const std::string &p) {  // ("": without it)
    g_confirm = false;
    pthread_mutex_lock(&g_lock);
    g_pick_dlc = p, g_dlc_dir.clear(), g_dlc_gb = 0;
    unsigned seq = ++g_dlc_seq;
    g_dlc_ck = p.empty() ? CK_NONE : CK_BUSY;
    pthread_mutex_unlock(&g_lock);
    if (p.empty()) return;
    CheckJob *j = new CheckJob{p, seq};
    pthread_t th;
    if (pthread_create(&th, NULL, check_dlc_thread, j) == 0) pthread_detach(th);
    else check_dlc_thread(j);
}
static void forget_game(void) {  // (back to the first step)
    g_confirm = false;
    pthread_mutex_lock(&g_lock);
    g_pick_game.clear(), g_ck_seq++, g_ck = CK_NONE;
    g_notice.clear(), g_notice_row = -1;
    pthread_mutex_unlock(&g_lock);
}

static void SDLCALL picked_game(void *, const char *const *files, int) {
    if (files && files[0]) choose_game(files[0]);
}
static void SDLCALL picked_dlc(void *, const char *const *files, int) {
    if (files && files[0]) choose_dlc(files[0]);
}
static void SDLCALL picked_dest(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    g_dest = files[0];
    if (g_notice_row == ROW_DEST) g_notice.clear(), g_notice_row = -1;
    pthread_mutex_unlock(&g_lock);
}

// ------------------------------------------------------------------ the work (its own thread)
enum { ST_IDLE, ST_BUSY, ST_FAILED, ST_DONE };
static std::atomic<int> g_state{ST_IDLE};
static std::string g_root;                  // where the game files go (the data root's extracted/)
static std::string g_step, g_fail_head, g_fail_hint;
static std::atomic<float> g_frac{0};
static int g_phase, g_fail_phase;           // game data, game code, graphics: the one being done, the one that failed
static bool g_data_done;
static uint64_t g_t0;                       // when the work started (time left)
static bool g_code_only;                    // the files are there: only the game code (a new version of the app)
static bool g_prepared_here;                // a shader preparation finished in this process (restart_after_prep)
static volatile int g_cancel;
static std::string g_job_game, g_job_dlc;  // the choices the work runs with (the DLC: "" without)
static float g_files_end;                  // where the bar is when the game's own files are done (the DLC's come after)
static bool g_cli;                          // RecompLauncher's setup step (setup_prepare_cli): no shader pass

static void set_step(const char *s) {
    pthread_mutex_lock(&g_lock);
    g_step = s;
    pthread_mutex_unlock(&g_lock);
    LOG("[setup] %s\n", s);
}

static void fail(const char *head, const std::string &hint) {
    pthread_mutex_lock(&g_lock);
    g_fail_phase = g_phase;
    g_fail_head = head;
    g_fail_hint = hint;
    pthread_mutex_unlock(&g_lock);
    LOG("[setup] failed: %s - %s\n", head, hint.c_str());
    g_state = ST_FAILED;
}

// the bar's phases: game files, game code, shaders - their ends by the time each takes (2026-12-10, a 20-thread laptop: 7 s,
// 103 s, 295 s), so the time left shown is about right; at 0.25 / 0.55 it said 2 minutes with 5 to go
static const float kBarData = 0.05f, kBarCode = 0.28f;
static void data_progress(uint64_t done, uint64_t total) {
    if (total) g_frac = g_files_end * (float)((double)done / (double)total);
}
static void dlc_progress(uint64_t done, uint64_t total) {
    if (total) g_frac = g_files_end + (kBarData - g_files_end) * (float)((double)done / (double)total);
}
static void code_progress(double f, const char *step) {
    g_frac = (g_code_only ? 0 : kBarData) + (g_code_only ? 1.0f : kBarCode - kBarData) * (float)f;
    static const char *last;
    if (step != last) last = step, set_step(step);
}
static void shader_progress(int phase, int done, int total) {
    float f = total ? (float)done / (float)total : 0;
    // (0 translating, 1 compiling: nearly all of it, 2 the recorded pipelines: seconds without a release's seed)
    static const float ends[] = {kBarCode, 0.30f, 0.98f, 1};
    int p = phase < 0 ? 0 : phase > 2 ? 2 : phase;
    g_frac = fmaxf(g_frac.load(), ends[p] + (ends[p + 1] - ends[p]) * f);  // (never back)
    char s[96];
    snprintf(s, sizeof s, phase == 2 ? "Compiling pipelines  %d / %d" : "Compiling shaders  %d / %d", done, total);
    pthread_mutex_lock(&g_lock);
    g_step = s;
    pthread_mutex_unlock(&g_lock);
}

static bool copy_file_to(const std::string &src, const std::string &dst) {
    FILE *in = fopen(src.c_str(), "rb");
    if (!in) return false;
    FILE *out = fopen(dst.c_str(), "wb");
    if (!out) { fclose(in); return false; }
    std::vector<char> buf(1 << 20);
    size_t n;
    bool ok = true;
    while (ok && (n = fread(buf.data(), 1, buf.size(), in)) > 0) ok = fwrite(buf.data(), 1, n, out) == n;
    fclose(in);
    return fclose(out) == 0 && ok;
}

// Is this folder the player's game (exefs + romfs, the update applied)? Its messages say what was found and what is
// needed, never how to get it (the owner's decision, as the README's).
static GameCheck check_game(const std::string &src) {
    GameCheck c;
    auto no = [&](const std::string &head, const char *hint) { c.head = head, c.hint = hint; return c; };
    if (!is_dir(src)) return no("That isn't a folder", "Choose the folder that has exefs and romfs inside. NSP and XCI files can't be used.");
    std::string package;
    g_scan_errno = 0;
    find_game(src, 0, c.exefs, c.romfs, package);
    LOG("[setup] exefs: %s, romfs: %s\n", c.exefs.empty() ? "(none)" : c.exefs.c_str(), c.romfs.empty() ? "(none)" : c.romfs.c_str());
    if (c.exefs.empty() || c.romfs.empty()) {
        if (!package.empty()) return no("That folder has an NSP or XCI file", "Those can't be used. Choose a folder that has exefs and romfs inside.");
        if (g_scan_errno == EPERM || g_scan_errno == EACCES) return no("That folder can't be read", "Choose a folder you have access to.");
        if (!c.exefs.empty()) return no("The romfs folder is missing", "Choose a folder that has both exefs and romfs inside.");
        if (!c.romfs.empty()) return no("The exefs folder is missing", "Choose a folder that has both exefs and romfs inside.");
        return no("The game isn't in that folder", "Choose the folder that has exefs and romfs inside.");
    }
    std::string mine = norm(std::string(rt_data_root()) + "/" + g_root);
    if (!norm(c.exefs).compare(0, mine.size(), mine) || !norm(c.romfs).compare(0, mine.size(), mine))
        return no("That is CaptainRecomp's own folder", "Choose the folder with your own copy of the game.");
    if (const char *v = loader_peek_any_version((c.exefs + "/main").c_str())) c.version = !strcmp(v, "1.4") ? "1.4.0" : v;
    if (loader_peek_game((c.exefs + "/main").c_str()) == GAME_OTHER) {
        if (c.version.empty()) return no("This isn't version 1.4.2 of Captain Toad", "Choose a folder with version 1.4.2 of the game.");
        char h[96];
        snprintf(h, sizeof h, tr("This copy is version %s"), c.version.c_str());
        return no(h, "CaptainRecomp needs version 1.4.2 of the game.");
    }
    if (!file_exists(c.exefs + "/sdk")) return no("This copy is incomplete", "The sdk file is missing from exefs. Choose a folder with the complete game.");
    // (Odyssey's checks - a MovieData folder, a 5.5 GB romfs - are gone: Captain Toad 1.4's romfs has no videos and
    // holds ~1.6 GB. Which game and version it is was checked on main above.)
    c.need_gb = (double)romfs_dir_bytes(c.romfs.c_str()) / 1e9 + 6;
    c.ok = true;
    return c;
}

// The game files from the player's folder.
static bool files_from_folder(const std::string &root, const std::string &src) {
    set_step("Looking for the game files...");
    GameCheck c = check_game(src);
    if (!c.ok) { fail(c.head.c_str(), c.hint); return false; }
    const std::string &exefs = c.exefs, &romfs = c.romfs;
    if (!g_job_dlc.empty()) c.need_gb += (double)romfs_dir_bytes(g_job_dlc.c_str()) / 1e9;
    g_files_end = g_job_dlc.empty() ? kBarData : kBarData * 0.85f;
    double have = free_gb(rt_data_root());
    if (have >= 0 && have < c.need_gb) {
        char h[300];
        snprintf(h, sizeof h, "Installing needs about %.0f GB free on this drive. Free some space or choose another "
                              "install folder.", ceil(c.need_gb));
        fail("Not enough free space", h);
        return false;
    }
    rt_remove_game_files(root.c_str());
    mkdir(root.c_str(), 0755);
    set_step("Copying the game code...");
    if (!romfs_copy_tree(exefs.c_str(), (root + "/exefs").c_str(), NULL)) { fail("Setup didn't finish", "Copying the game code failed."); return false; }
    mkdir((root + "/romfs").c_str(), 0755);
    if (is_dir(romfs + "/MovieData") && !romfs_copy_tree((romfs + "/MovieData").c_str(), (root + "/romfs/MovieData").c_str(), NULL)) {
        fail("Setup didn't finish", "Copying the videos failed.");
        return false;
    }
    set_step("Writing the game data...");
    char why[256] = "";
    if (!romfs_build(romfs.c_str(), (root + "/romfs.bin").c_str(), data_progress, why, sizeof why)) {
        fail("Setup didn't finish", std::string("Writing the game data failed: ") + why);
        return false;
    }
    if (!g_job_dlc.empty()) {
        set_step("Copying the DLC...");
        if (!dlc_install(g_job_dlc.c_str(), dlc_progress, why, sizeof why)) {
            fail("The DLC couldn't be copied", "Make sure there's about 2 GB free and try again.");
            return false;
        }
    }
    g_frac = kBarData;
    return true;
}

static void *work(void *) {
    std::string root = g_root;
    g_frac = 0;
    g_t0 = plat_now_ns();
    g_cancel = 0;
    g_data_done = g_code_only, g_phase = 1;
    if (!gamebuild_available()) {
        fail("The game code builder is missing", "Download CaptainRecomp again and keep everything in its folder "
                                                 "together (the zig and ctoadgen folders).");
        return NULL;
    }
    if (!g_code_only) {
        g_phase = 0;
        if (!files_from_folder(root, g_job_game)) return NULL;
        g_data_done = true, g_phase = 1;
    }
    set_step("Recompiling the game code...");
    // (one thread left free, #186: with every one compiling, the PC froze until it was done; the shader preparation
    // keeps one free too - nvn/vulkan/exec.c vk_prepare_main)
    int cores = SDL_GetNumLogicalCPUCores() > 2 ? SDL_GetNumLogicalCPUCores() - 1 : 1, ram_gb = SDL_GetSystemRAM() / 1024;
    GameBuildOpts o = {code_progress, cores < ram_gb - 2 ? cores : ram_gb - 2 > 1 ? ram_gb - 2 : 1};
    char why[512] = "";
    if (!gamebuild_run(root.c_str(), &o, why, sizeof why)) {
        LOG("[setup] game code: %s\n", why);
        if (strstr(why, "(the zig folder) doesn't run"))  // (#121: a damaged zig.exe - gamebuild.c asks it first)
            fail("The game code builder can't run", "Its compiler (zig\\zig.exe) is probably damaged. Download the "
                 "release again, extract all of it, and check that your antivirus didn't change the zig folder.");
        else
            fail("The game code couldn't be converted", "Make sure there's about 2 GB free and try again.");
        return NULL;
    }
    if (!setup_ready(root.c_str())) { fail("Game files incomplete", "Choose your game again."); return NULL; }
#ifndef __APPLE__
    if (!g_code_only && !g_cli) {  // (the launcher's step has no window or GPU: the game prepares them at its first start)
        // (a release's pipeline seed, if it has one, is unpacked by vk_prepare_install: nvn/vulkan/device.c prep_seed)
        set_step("Compiling shaders...");
        g_frac = kBarCode;
        int code = vk_prepare_install(shader_progress, &g_cancel);
        if (code == -1) return NULL;  // (the window was closed)
        g_prepared_here = code == 0;
        // not fatal: the game prepares what's missing at its next start
        if (code != 0) LOG("[setup] shader preparation ended with %d; the game finishes it at its start\n", code);
    }
#endif
    LOG("[setup] done in %.0fs\n", (double)(plat_now_ns() - g_t0) / 1e9);
    g_frac = 1;
    g_state = ST_DONE;
    return NULL;
}

// ------------------------------------------------------------------ RecompLauncher's setup step
// main.c --prepare [--game <folder>]: what the installer does - the game files from the player's extracted folder, then
// the game code - without a window, as RecompLauncher's recomplauncher.json `prepare` runs it. Progress goes to stdout as
// "progress <0..1> <step>" lines, failures as their message and a non-zero exit. Without --game (the launcher rebuilding
// from what it kept: an update, or a game set up before the launcher ran this step) the files already here are used
// and only the game code is built, if it isn't current. The shaders are left to the game's first start (its own page).
// Done: a file in the launcher's data folder (recomplauncher.json prepare.done), wherever the game's data is.
static void cli_progress_print(float f, const std::string &step) {
    if (!g_code_only && f < 1) f /= kBarCode;  // (the installer's bar: files and code up to there, then shaders - not here)
    char line[600];
    snprintf(line, sizeof line, "progress %.2f %s", f < 0 ? 0 : f > 1 ? 1 : f, step.c_str());
    plat_parent_line(line);  // (the launcher's stdout, also when the log took ours)
}
static void *cli_progress_thread(void *) {  // (while the work runs: a line when the step or the bar moves)
    std::string last_step;
    float last = -1;
    while (g_state.load() == ST_BUSY) {
        pthread_mutex_lock(&g_lock);
        std::string step = g_step;
        pthread_mutex_unlock(&g_lock);
        float f = g_frac.load();
        if (step != last_step || f - last >= 0.01f) cli_progress_print(f, step), last_step = step, last = f;
        SDL_Delay(250);
    }
    return NULL;
}
extern "C" int setup_prepare_cli(const char *game) {
    g_cli = true;
    g_root = "extracted";  // (in the data root: rt_paths_init made it the working directory)
    bool files_here = loader_peek_game("extracted/exefs/main") != GAME_OTHER && data_there("extracted");
    LOG("[setup] RecompLauncher setup step: game %s, data %s, game files %s\n", game && *game ? game : "(none)",
        rt_data_root(), files_here ? "here" : "not here");
    if (!game || !*game) {
        if (!files_here) {
            plat_parent_line("No game files yet: choose your extracted game (the folder with exefs and romfs).");
            return 2;
        }
        g_code_only = true;
    } else {
        g_code_only = false;
        g_job_game = game;
    }
    if (g_code_only && setup_ready("extracted")) {
        cli_progress_print(1, "Ready to play");
    } else {
        g_state = ST_BUSY;
        pthread_t th;
        pthread_create(&th, NULL, cli_progress_thread, NULL);
        work(NULL);
        if (g_state.load() == ST_BUSY) g_state = ST_FAILED;  // (work returned without saying)
        pthread_join(th, NULL);
        if (g_state.load() != ST_DONE) {
            pthread_mutex_lock(&g_lock);
            std::string head = g_fail_head, hint = g_fail_hint;
            pthread_mutex_unlock(&g_lock);
            plat_parent_line(((head.empty() ? std::string("Setup didn't finish") : head) + ": " + hint).c_str());
            return 1;
        }
        cli_progress_print(1, "Ready to play");
    }
    const char *rl = getenv("RECOMPLAUNCHER_DATA");
    if (rl && *rl) {
        std::string done = std::string(rl) + "/setup-done.txt";
        FILE *f = fopen(done.c_str(), "w");
        if (f) fprintf(f, "%s\n", rt_data_root()), fclose(f);
    }
    return 0;
}

// A shader preparation finished in this process (the setup's last step or the start page's): the game starts in a new
// one, without the start page. The driver reads its own shader cache when the GPU is opened - here before the
// preparation filled it - so ~24,800 programs found only there (exec.c pc_worker) were compiled again while playing:
// ~1,800-2,000 libraries in the owner's new-user tests (2026-11-19), against 5 over 3 ms from a new process.
// Windows: the new process is waited for (plat_exec), so a launcher waiting on this one still works.
// CTOAD_PREP_NO_RESTART=1: played on here, the prepared pipeline cache file taken in.
#ifndef __APPLE__
extern "C" void vk_prepare_take_cache(void);
#endif
static void restart_after_prep(void) {
#ifndef __APPLE__
    if (!g_prepared_here) return;
    g_prepared_here = false;
    if (!getenv("CTOAD_PREP_NO_RESTART")) {
        LOG("[setup] shaders prepared: the game starts again in a new process, straight into the game\n");
        if (SDL_Window *w = ui_window()) SDL_HideWindow(w);
#ifdef _WIN32
        _putenv_s("CTOAD_NO_CONFIG", "1");
        _putenv_s("CTOAD_PREP_PAGE_TEST", "");  // (a test's switch: the page again)
#else
        setenv("CTOAD_NO_CONFIG", "1", 1);
        unsetenv("CTOAD_PREP_PAGE_TEST");
#endif
        plat_exec(NULL);
        LOG("[setup] the new process didn't start: playing on in this one\n");
        if (SDL_Window *w = ui_window()) SDL_ShowWindow(w);
    }
    vk_prepare_take_cache();
#endif
}

static void start_work(void) {
    g_state = ST_BUSY;
    pthread_t th;
    if (pthread_create(&th, NULL, work, NULL) == 0) pthread_detach(th);
    else fail("Setup didn't start", "Try again.");
}

// ------------------------------------------------------------------ the page (render thread, menu.mm)
enum { DLG_NONE, DLG_GAME_FOLDER, DLG_DLC_FOLDER, DLG_DEST };
static std::atomic<int> g_want_dialog{DLG_NONE};  // (dialogs open on the main thread)
static std::atomic<bool> g_want_install{false}, g_want_play{false}, g_want_retry{false}, g_want_folder{false};

// The primary button (0.4.1): filled red, white text; size.x > 0: that width. The controller / keyboard cursor on it:
// a white outline (red on red wouldn't show).
static bool accent_button(const char *label, float scale, bool enabled = true, ImVec2 size = ImVec2(0, 0)) {
    ImGui::BeginDisabled(!enabled);
    ImGui::PushStyleColor(ImGuiCol_Button, kAccentV);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kAccentHotV);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, kAccentDeepV);
    ImGui::PushStyleColor(ImGuiCol_NavCursor, kTextV);
    ImGui::PushStyleColor(ImGuiCol_Text, g_ov ? ImVec4(0.04f, 0.04f, 0.04f, 1) : kTextV);  // (the menu's gold takes dark ink)
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(34 * scale, 14 * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, (g_ov ? 3 : 10) * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0);
    bool r = ImGui::Button(tr(label), size);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(5);
    ImGui::EndDisabled();
    return r && enabled;
}
// The secondary button: dark grey, light text (in the menu's look; it was the course book's cream, unreadable there)
static bool plain_button(const char *label, float scale, ImVec2 size = ImVec2(0, 0)) {
    ImGui::PushStyleColor(ImGuiCol_Button, g_ov ? ImVec4(1, 1, 1, 0.10f) : kSurfaceV);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, g_ov ? ImVec4(1, 1, 1, 0.17f) : kSurfaceHoverV);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, g_ov ? ImVec4(1, 1, 1, 0.24f) : kAccentDeepV);
    ImGui::PushStyleColor(ImGuiCol_Text, g_ov ? ImVec4(0.9f, 0.9f, 0.9f, 1) : kTextV);
    ImGui::PushStyleColor(ImGuiCol_NavCursor, kAccentV);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(34 * scale, 14 * scale));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, (g_ov ? 3 : 10) * scale);
    bool r = ImGui::Button(tr(label), size);
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(5);
    return r;
}

// a path that fits in w: its end, with "..." in front (Windows: its own separators)
static std::string fit(std::string s, float w) {
#ifdef _WIN32
    std::replace(s.begin(), s.end(), '/', '\\');
#endif
    if (ImGui::CalcTextSize(s.c_str()).x <= w) return s;
    for (size_t cut = 1; cut < s.size(); cut++) {
        std::string t = "..." + s.substr(cut);
        if (ImGui::CalcTextSize(t.c_str()).x <= w) return t;
    }
    return "...";
}

// ------------------------------------------------------------------ the configuration page (before the game boots)
// Until 2026-12-09 every start showed a page first (Play, Settings, Exit). The owner removed it: the menu in play has
// every setting, so a start goes straight into the game. What is left here shows only when there is something to ask or
// say: the shaders need compiling, or the last session crashed. --configure (the configuration program) uses it too.
static std::atomic<bool> g_config{false};
static std::atomic<int> g_config_result{0};  // 1: the game, 2: exit
bool setup_config_shown(void) { return g_config.load(); }
void menu_tabs_draw(float scale, ImFont *font, ImFont *font_big, bool, void (*prelaunch)(float));


// ---- the start pages in the in-game menu's look (theme.h g_ov): the name and the version in a header over a hairline,
// the content as the menu's own two panes (option_rows.h: rows on the left, the description of the one the cursor is on
// on the right), the key hints at the bottom. The install page (below) and the shader preparation use them.
void menu_hint_bar(float scale, int mode);
float menu_hint_bar_height(float scale);
static const char *const k_app_name = "CaptainRecomp";
static void page_header(float w, const char *game_version) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImFont *f = ImGui::GetFont();
    float u = ov_unit(), fs = 19 * u, ln = ov_line(u);
    ImVec2 p = ImGui::GetCursorScreenPos();
    // the project's icon (docs/icon, runtime/ui/prompts/captain_recomp.png: black, so it sits on the page's black), then the name
    float x0 = p.x, ih = fs * 1.9f, iw;
    p.x -= 0.113f * ih;  // (the picture's empty edge: the cap itself starts at the margin)
    iw = menu_prompt_png(dl, ImVec2(p.x, p.y + fs * 0.5f - ih * 0.5f), ih, "captain_recomp");
    p.x = iw > 0 ? p.x + iw + 8 * u : x0;
    ov_text(dl, f, fs, p, ov_col(OV_ACCENT), k_app_name, 0.02f, true);
    float fs2 = 12 * u, y = p.y + (fs - fs2) * 0.5f + 1 * u;  // (the versions at the far right)
    char sub[160];
    snprintf(sub, sizeof sub, "%s %s", tr("Version"), APP_VERSION);
    if (game_version && *game_version) snprintf(sub + strlen(sub), sizeof sub - strlen(sub), "   %s %s", tr("Game"), game_version);
    ov_text(dl, f, fs2, ImVec2(x0 + w - ov_text_w(f, fs2, sub, 0), y), ov_col(154, 156, 161), sub);
    float ly = ImGui::GetCursorScreenPos().y + fs + 12 * u;
    dl->AddRectFilled(ImVec2(ImGui::GetCursorScreenPos().x, ly), ImVec2(ImGui::GetCursorScreenPos().x + w, ly + ln), ov_col(255, 255, 255, 0.18f));
    ImGui::Dummy(ImVec2(w, fs + 12 * u + ln));
}
// the key hints at the bottom (mode 2: as the start page's)
// the cursor goes to the page's first row when the page changes (a state of its own: asking, compiling, done...)
static void focus_on_change(int *last, int now) {
    if (now != *last) opt_focus_first(true), *last = now;
}
static void page_hints(float scale, int mode = 3) {  // (4: with Back)
    ImGuiIO &io = ImGui::GetIO();
    float pad = 28 * scale;
    ImGui::SetCursorScreenPos(ImVec2(pad, io.DisplaySize.y - menu_hint_bar_height(scale) - pad * 0.6f));
    ImGui::BeginGroup();
    ImGui::PushItemWidth(io.DisplaySize.x - 2 * pad);
    menu_hint_bar(scale, mode);  // (centred, as the menu's)
    ImGui::PopItemWidth();
    ImGui::EndGroup();
}
// the page's area under the header, to just above the key hints (a line of room for `note`)
static ImVec2 page_area(float scale, float u, float top, float pad_x, bool note) {
    ImGuiIO &io = ImGui::GetIO();
    float bottom = io.DisplaySize.y - menu_hint_bar_height(scale) - 28 * scale * 0.6f - (note ? 26 * u : 8 * u);
    return ImVec2(io.DisplaySize.x - 2 * pad_x, fmaxf(60 * u, bottom - top));
}
// a progress: the title, a thin gold bar, a line under it; on the right the long note
static void progress_block(float w, const char *title, float f, const char *line, const char *note) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImFont *fo = ImGui::GetFont();
    float u = ov_unit();
    ImVec2 p = ImGui::GetCursorScreenPos();
    float colw = fminf(w, fmaxf(w * 0.51f, 420 * u)), bh = 6 * u;
    ov_text(dl, fo, 22 * u, ImVec2(p.x, p.y + 4 * u), ov_col(229, 229, 229), title, 0, true);
    float y = p.y + 4 * u + 22 * u + 18 * u;
    dl->AddRectFilled(ImVec2(p.x, y), ImVec2(p.x + colw, y + bh), ov_col(255, 255, 255, 0.12f));
    dl->AddRectFilled(ImVec2(p.x, y), ImVec2(p.x + colw * fminf(fmaxf(f, 0), 1), y + bh), ov_col(OV_ACCENT));
    y += bh + 12 * u;
    ov_text(dl, fo, 13.5f * u, ImVec2(p.x, y), ov_col(216, 216, 216), line);
    if (note && *note) {
        ImGui::SetCursorScreenPos(ImVec2(p.x + colw + 46 * u, p.y + 6 * u));
        ImGui::PushTextWrapPos(p.x + w);
        ImGui::PushStyleColor(ImGuiCol_Text, ov_col(216, 216, 216));
        ImGui::TextUnformatted(note);
        ImGui::PopStyleColor();
        ImGui::PopTextWrapPos();
    }
    ImGui::SetCursorScreenPos(ImVec2(p.x, y + 13.5f * u * 1.55f + 18 * u));
    ImGui::Dummy(ImVec2(w, 0));
}

// ---- the frame of the installer's pages and the crash notice (owner 2026-12-10): the header and the key hints at the full
// width, each with a hairline; the steps and the content in a narrower column in the middle. The page is always 489 units
// high (menu.mm: the scale follows the height), so these places hold at any size; only the width changes.
static const float kFrameTop = 26, kFrameSteps = 74, kFrameBody = 146, kFrameFoot = 441;
static void pg_column(float *x, float *w) {  // (a squarer window: narrower margins, with room for the end steps' names)
    float u = ov_unit(), sw = ImGui::GetIO().DisplaySize.x;
    *w = fminf(sw - 2 * 26 * u, 669 * u), *x = (sw - *w) * 0.5f;
}
static void pg_header(float padx, const char *game_version) {
    ImGui::SetCursorPos(ImVec2(padx, kFrameTop * ov_unit()));
    ImGui::BeginGroup();
    page_header(ImGui::GetIO().DisplaySize.x - 2 * padx, game_version);
    ImGui::EndGroup();
}
// mode: menu_hint_bar's; note: this line instead of the keys
static void pg_footer(float scale, float padx, int mode, const char *note = NULL) {
    float u = ov_unit(), sw = ImGui::GetIO().DisplaySize.x, y = kFrameFoot * u;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(padx, y), ImVec2(sw - padx, y + ov_line(u)), ov_col(255, 255, 255, 0.18f));
    if (note) {
        ImFont *f = ImGui::GetFont();
        float fs = 13 * u;
        dl->AddText(f, fs, ImVec2((sw - f->CalcTextSizeA(fs, FLT_MAX, 0, note).x) * 0.5f, y + 15 * u), ov_col(154, 156, 161), note);
        return;
    }
    ImGui::SetCursorScreenPos(ImVec2(padx, y + 2 * u));
    ImGui::BeginGroup();
    ImGui::PushItemWidth(sw - 2 * padx);
    menu_hint_bar(scale, mode);
    ImGui::PopItemWidth();
    ImGui::EndGroup();
}

// ---- the installer's parts (owner 2026-12-09, from overlay-menu/installer-mockups.html: one thing at a time, the steps
// on top). Sizes are the mockup's, in ov_unit()s.
enum { IC_FOLDER, IC_CHECK, IC_CROSS, IC_PLUS, IC_RUN, IC_DOT };
static const ImU32 kGoldCol = ov_col(OV_ACCENT), kBadCol = ov_col(255, 153, 140), kInkCol = ov_col(10, 10, 10);
static const ImU32 kWhiteCol = ov_col(255, 255, 255), kBodyCol = ov_col(180, 183, 190), kDimCol = ov_col(154, 156, 161);
static void pg_icon(ImDrawList *dl, int kind, ImVec2 c, float size, ImU32 col) {  // centred at c; drawn on a 24 grid
    float k = size / 24, th = fmaxf(1, 2.2f * k);
    auto at = [&](float x, float y) { return ImVec2(c.x + (x - 12) * k, c.y + (y - 12) * k); };
    if (kind == IC_FOLDER) {
        ImVec2 p[] = {at(2.5f, 5), at(9.5f, 5), at(11.5f, 8), at(21.5f, 8), at(21.5f, 19), at(2.5f, 19)};
        dl->AddPolyline(p, 6, col, ImDrawFlags_Closed, th);
    } else if (kind == IC_CHECK) {
        ImVec2 p[] = {at(4, 12.5f), at(9.5f, 18), at(20, 7)};
        dl->AddPolyline(p, 3, col, 0, th);
    } else if (kind == IC_CROSS) {
        dl->AddLine(at(5.5f, 5.5f), at(18.5f, 18.5f), col, th), dl->AddLine(at(18.5f, 5.5f), at(5.5f, 18.5f), col, th);
    } else if (kind == IC_PLUS) {
        dl->AddLine(at(12, 4), at(12, 20), col, th), dl->AddLine(at(4, 12), at(20, 12), col, th);
    } else if (kind == IC_RUN) {
        dl->AddTriangleFilled(at(7, 4.5f), at(19, 12), at(7, 19.5f), col);
    } else {
        dl->AddCircleFilled(c, 3 * k, col);
    }
}
static float pg_w(float fs, const char *s) { return ImGui::GetFont()->CalcTextSizeA(fs, FLT_MAX, 0, s).x; }
static void pg_center(ImDrawList *dl, float cx, float y, float fs, ImU32 col, const char *s) {
    dl->AddText(ImGui::GetFont(), fs, ImVec2(cx - pg_w(fs, s) * 0.5f, y), col, s);
}
// wrapped text with the mockup's line height (1.5); returns its height. dl NULL: measured only
static float pg_wrap(ImDrawList *dl, ImVec2 at, float w, float fs, ImU32 col, const char *s, bool center = false) {
    ImFont *f = ImGui::GetFont();
    float y = 0, lh = fs * 1.5f;
    for (const char *end = s + strlen(s); s < end;) {
        const char *e = f->CalcWordWrapPositionA(fs / f->FontSize, s, end, w);
        if (e < end && e > s && e[-1] == '.' && *e != ' ')  // (ImGui breaks after a full stop, also inside "1.4.2": back to the space)
            for (const char *b = e; b > s; b--) if (*b == ' ') { e = b; break; }
        if (e == s) e++;
        if (dl) {
            float x = center ? (w - f->CalcTextSizeA(fs, FLT_MAX, 0, s, e).x) * 0.5f : 0;
            dl->AddText(f, fs, ImVec2(at.x + x, at.y + y + (lh - fs) * 0.5f), col, s, e);
        }
        y += lh;
        for (s = e; s < end && (*s == ' ' || *s == '\n'); s++) {}
    }
    return y;
}
// An item of the page: its place, whether the cursor is on it, true when activated. The mouse moves the same cursor, so
// only one item is ever lit. main: the one that gets the cursor when the page changes.
static int g_pg_focus = 4;  // frames left of that: ImGui answers the old page's lost cursor a frame later, with the first item
static bool pg_item(const char *id, ImVec2 at, ImVec2 size, bool enabled, bool main, bool *lit) {
    ImGuiContext *g = ImGui::GetCurrentContext();
    ImGui::SetCursorScreenPos(at);
    ImGui::BeginDisabled(!enabled);
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));  // (drawn by the item itself)
    bool r = ImGui::InvisibleButton(id, size, ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    ImGui::EndDisabled();
    ImGuiID iid = ImGui::GetItemID();
    ImVec2 md = ImGui::GetIO().MouseDelta;
    bool over = enabled && ImGui::IsItemHovered() && (md.x || md.y);
    if (enabled && ((main && (g_pg_focus || !g->NavId)) || (over && g->NavId != iid))) {
        ImGui::SetFocusID(iid, ImGui::GetCurrentWindow());
        if (over) g_pg_focus = 0;
    }
    if (g->NavId == iid) ImGui::SetNavCursorVisible(true);
    *lit = enabled && g->NavId == iid;
    return r && enabled;
}
static bool pg_button(const char *label, ImVec2 at, float w, bool enabled, bool main = true) {
    float u = ov_unit(), h = 36 * u, fs = 14 * u;
    bool lit;
    bool r = pg_item(label, at, ImVec2(w, h), enabled, main, &lit);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 b(at.x + w, at.y + h);
    dl->AddRectFilled(at, b, lit ? kWhiteCol : enabled ? ov_col(OV_ACCENT, 0.16f) : ov_col(255, 255, 255, 0.06f), 2 * u);
    if (lit) {  // (the cursor: a white line, then a black one, inside the button's own edge - in line with the rest)
        float o = 1.1f * u, o2 = 2.6f * u;
        dl->AddRectFilled(ImVec2(at.x + o, at.y + o), ImVec2(b.x - o, b.y - o), kInkCol, 1.5f * u);
        dl->AddRectFilled(ImVec2(at.x + o2, at.y + o2), ImVec2(b.x - o2, b.y - o2), kGoldCol, 1 * u);
    }
    pg_center(dl, at.x + w * 0.5f, at.y + (h - fs) * 0.5f, fs, lit ? kInkCol : enabled ? ov_col(245, 215, 127) : ov_col(125, 128, 135), tr(label));
    return r;
}
// A wide card: an icon, a title and a line under it, what selecting it does on the right
static const float kCardH = 68;
static bool pg_card(const char *id, ImVec2 at, float w, int icon, ImU32 icol, const char *title, const char *line, const char *action,
                    bool enabled = true, bool main = false) {
    float u = ov_unit(), h = kCardH * u, ln = ov_line(u);
    bool lit;
    bool r = pg_item(id, at, ImVec2(w, h), enabled, main, &lit);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 b(at.x + w, at.y + h);
    dl->AddRectFilled(at, b, lit ? ov_col(OV_ACCENT, 0.09f) : ov_col(255, 255, 255, 0.03f));
    dl->AddRect(at, b, lit ? kGoldCol : ov_col(255, 255, 255, 0.16f), 0, 0, ln);
    pg_icon(dl, icon, ImVec2(at.x + 33 * u, at.y + h * 0.5f), 30 * u, icol);
    float aw = action ? pg_w(13 * u, action) : 0, tx = at.x + 64 * u, tw = b.x - 18 * u - aw - 20 * u - tx;
    dl->PushClipRect(ImVec2(tx, at.y), ImVec2(tx + tw, b.y), true);
    dl->AddText(ImGui::GetFont(), 13 * u, ImVec2(tx, at.y + h * 0.5f - 15.5f * u), ov_col(229, 229, 229), title);
    dl->AddText(ImGui::GetFont(), 12 * u, ImVec2(tx, at.y + h * 0.5f + 3 * u), icol == kBadCol ? kBadCol : kDimCol, line);
    dl->PopClipRect();
    if (action) dl->AddText(ImGui::GetFont(), 13 * u, ImVec2(b.x - 18 * u - aw, at.y + (h - 13 * u) * 0.5f), ov_col(229, 229, 229), action);
    return r;
}
// The steps, as wide as the content (the first circle at its left edge, the last at its right): four with a number, and two
// without - what went wrong - always there: small, grey and nameless until it happens, then red with its name (owner 2026-12-10)
enum { ERR_NONE, ERR_GAME, ERR_INSTALL };
static void pg_steps(ImVec2 at, float w, int now, int err) {
    static const struct { const char *name; int n, err; } st[] = {  // (n: its number, or the step it follows)
        {"Your game", 0, 0}, {"Invalid game", 0, ERR_GAME}, {"Confirm", 1, 0}, {"Install", 2, 0}, {"Install error", 2, ERR_INSTALL}, {"Play", 3, 0}};
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const int N = IM_ARRAYSIZE(st);
    float u = ov_unit(), R = 11 * u, cy = at.y + R, th = 1.5f * u, px = 0, pr = 0;
    for (int i = 0; i < N; i++) {
        bool opt = st[i].err, hit = opt && st[i].err == err, done = !opt && (st[i].n < now || now == 3);
        float cx = at.x + R + (w - 2 * R) * i / (N - 1), r = opt && !hit ? 8 * u : R;
        if (i) {  // the line from the one before
            float a = px + pr, b = cx - r;
            if (hit) for (float x = a; x < b; x += 8 * u) dl->AddRectFilled(ImVec2(x, cy - th * 0.5f), ImVec2(fminf(x + 4 * u, b), cy + th * 0.5f), kBadCol);
            else dl->AddRectFilled(ImVec2(a, cy - th * 0.5f), ImVec2(b, cy + th * 0.5f), (opt ? st[i].n < now : st[i].n <= now) ? kGoldCol : ov_col(58, 60, 65));
        }
        px = cx, pr = r;
        ImVec2 c(cx, cy);
        ImU32 name = ov_col(125, 128, 135);
        char n[4];
        snprintf(n, sizeof n, "%d", st[i].n + 1);
        if (hit) {
            dl->AddCircleFilled(c, r, kBadCol, 48);
            pg_center(dl, cx, cy - 7 * u, 14 * u, kInkCol, "!");
            name = kBadCol;
        } else if (opt) {
            ImU32 dim = ov_col(99, 102, 108);
            for (int k = 0; k < 10; k++) {
                float a0 = k * 6.2832f / 10;
                dl->PathArcTo(c, r - 0.5f * u, a0, a0 + 0.36f, 6);
                dl->PathStroke(dim, 0, ov_line(u));
            }
            pg_center(dl, cx, cy - 5.25f * u, 10.5f * u, dim, "!");
        } else if (done) {
            dl->AddCircleFilled(c, r, ov_col(OV_ACCENT, 0.14f), 48);
            dl->AddCircle(c, r - th * 0.5f, kGoldCol, 48, th);
            pg_icon(dl, IC_CHECK, c, 13 * u, kGoldCol);
            name = ov_col(201, 203, 208);
        } else if (st[i].n == now && !err) {
            dl->AddCircleFilled(c, r, kGoldCol, 48);
            pg_center(dl, cx, cy - 6 * u, 12 * u, kInkCol, n);
            name = kWhiteCol;
        } else {  // (the one an error stopped: gold, not done; the rest to come)
            bool here = st[i].n == now;
            dl->AddCircle(c, r - th * 0.5f, here ? kGoldCol : ov_col(84, 87, 93), 48, th);
            pg_center(dl, cx, cy - 6 * u, 12 * u, here ? kGoldCol : ov_col(125, 128, 135), n);
            if (here) name = ov_col(201, 203, 208);
        }
        if (!opt || hit) pg_center(dl, cx, at.y + 2 * R + 5 * u, 12.5f * u, name, tr(st[i].name));
    }
}
// A message about what went wrong: its place (at), as high as its text; returns the height
static float pg_message(ImVec2 at, float w, const char *head, const char *hint) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float u = ov_unit(), cx = at.x + w * 0.5f, tw = w - 120 * u;
    float h = 80 * u + pg_wrap(NULL, ImVec2(0, 0), tw, 13 * u, 0, hint) + 14 * u;
    dl->AddRectFilled(at, ImVec2(at.x + w, at.y + h), ov_col(255, 120, 100, 0.07f));
    dl->AddRect(at, ImVec2(at.x + w, at.y + h), kBadCol, 0, 0, ov_line(u));
    pg_icon(dl, IC_CROSS, ImVec2(cx, at.y + 29 * u), 30 * u, kBadCol);
    pg_center(dl, cx, at.y + 52 * u, 20 * u, kWhiteCol, head);
    pg_wrap(dl, ImVec2(cx - tw * 0.5f, at.y + 79 * u), tw, 13 * u, kBodyCol, hint, true);
    return h;
}
// Three columns: a title and a few lines each, hairlines between (state: an icon and a word under it, kind -1: none)
struct PgCol { const char *title, *text; std::string state; int icon; bool dim; };
static void pg_columns(ImVec2 at, float w, const PgCol *c, float hmax = 0) {  // (hmax: at least this high)
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float u = ov_unit(), cw = w / 3;
    for (int i = 0; i < 3; i++) {
        float x = at.x + cw * i + (i ? 20 * u : 0), tw = cw - (i ? 40 : 20) * u, a = c[i].dim ? 0.5f : 1;
        dl->AddText(ImGui::GetFont(), 14 * u, ImVec2(x, at.y), ov_col(255, 255, 255, a), tr(c[i].title));
        float h = 21 * u;
        h += pg_wrap(dl, ImVec2(x, at.y + h), tw, 12.5f * u, ov_col(167, 169, 173, a), c[i].text);
        if (!c[i].state.empty()) {
            float fs = 12.5f * u, sw = pg_w(fs, c[i].state.c_str());
            dl->AddText(ImGui::GetFont(), fs, ImVec2(x, at.y + h + 3 * u), ov_col(229, 229, 229, a), c[i].state.c_str());
            pg_icon(dl, c[i].icon, ImVec2(x + sw + 12 * u, at.y + h + 3 * u + fs * 0.55f), 12 * u, c[i].dim ? ov_col(125, 128, 135) : kGoldCol);
            h += fs * 1.5f + 3 * u;
        }
        hmax = fmaxf(hmax, h);
    }
    for (int i = 1; i < 3; i++)
        dl->AddRectFilled(ImVec2(at.x + cw * i, at.y), ImVec2(at.x + cw * i + ov_line(u), at.y + hmax), ov_col(255, 255, 255, 0.16f));
}
// A dashed frame (the place to drop a folder)
static void pg_dashed(ImDrawList *dl, ImVec2 a, ImVec2 b, ImU32 col, float th, float dash) {
    for (float x = a.x; x < b.x; x += 2 * dash) {
        float e = fminf(x + dash, b.x);
        dl->AddRectFilled(ImVec2(x, a.y), ImVec2(e, a.y + th), col), dl->AddRectFilled(ImVec2(x, b.y - th), ImVec2(e, b.y), col);
    }
    for (float y = a.y; y < b.y; y += 2 * dash) {
        float e = fminf(y + dash, b.y);
        dl->AddRectFilled(ImVec2(a.x, y), ImVec2(a.x + th, e), col), dl->AddRectFilled(ImVec2(b.x - th, y), ImVec2(b.x, e), col);
    }
}
// The first step's places for a folder: empty (a dashed frame), with one that is right, or with one that isn't
enum { ZONE_EMPTY, ZONE_SET, ZONE_BAD };
static const float kZoneH = 124;  // (the mockup's 132 left no room for four lines of text under it)
static bool pg_zone(const char *id, ImVec2 at, float w, int state, int icon, const char *title, const char *line, const char *small_,
                    bool enabled, bool main) {
    float u = ov_unit(), h = kZoneH * u, cx = at.x + w * 0.5f, tw = w - 22 * u;
    bool lit;
    bool r = pg_item(id, at, ImVec2(w, h), enabled, main, &lit);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 b(at.x + w, at.y + h);
    dl->AddRectFilled(at, b, state == ZONE_BAD ? ov_col(255, 120, 100, lit ? 0.13f : 0.07f) : lit ? ov_col(OV_ACCENT, 0.09f) :
                             state == ZONE_SET ? ov_col(255, 255, 255, 0.03f) : ov_col(OV_ACCENT, 0));
    if (state == ZONE_SET) dl->AddRect(at, b, lit ? kGoldCol : ov_col(255, 255, 255, 0.2f), 0, 0, ov_line(u));
    else pg_dashed(dl, at, b, state == ZONE_BAD ? kBadCol : lit ? kGoldCol : ov_col(255, 255, 255, 0.3f), 1.5f * u, 4 * u);
    float fs = 17 * u, tl = pg_w(fs, title);
    if (tl > tw) fs *= tw / tl;  // (a long name in some language: smaller, never cut)
    float lh = pg_wrap(NULL, ImVec2(0, 0), tw, 13 * u, 0, line), all = 32 * u + 10 * u + 23 * u + lh + (small_ ? 18 * u : 0);
    float y = at.y + (h - all) * 0.5f;
    pg_icon(dl, icon, ImVec2(cx, y + 16 * u), 32 * u, state == ZONE_BAD ? kBadCol : kGoldCol);
    y += 42 * u;
    pg_center(dl, cx, y, fs, kWhiteCol, title);
    y += 23 * u;
    pg_wrap(dl, ImVec2(cx - tw * 0.5f, y), tw, 13 * u, kBodyCol, line, true);
    if (small_) pg_center(dl, cx, y + lh + 1 * u, 12 * u, kDimCol, small_);
    return r;
}
static void pg_page_changed(int *last, int now) {
    if (now != *last) *last = now, g_pg_focus = 4;
    else if (g_pg_focus > 0) g_pg_focus--;
}

// ---- the shader preparation on this page (no window of its own): asked for at the start when a full
// preparation is due (a fresh install, Compile shaders in the menu, a new translation), then run here with a progress
// bar. Later: the game starts, and the next start asks again.
#ifndef __APPLE__
extern "C" bool vk_prepare_due(void);
extern "C" bool vk_prepare_variants_only(void);  // (device.c: only the settings' shader variants are due)
extern "C" void vk_prepare_skip_this_start(void);
enum { PREP_NONE, PREP_ASK, PREP_RUN, PREP_DONE };
static std::atomic<int> g_prep{PREP_NONE}, g_prep_phase{0}, g_prep_done{0}, g_prep_total{0}, g_prep_code{0};
static volatile int g_prep_cancel;
static uint64_t g_prep_t0, g_prep_phase_t0;
static int g_prep_last_phase = -1;
static void prep_page_progress(int phase, int done, int total) {
    g_prep_phase = phase, g_prep_done = done, g_prep_total = total;
}
static void *prep_page_work(void *) {
    int code = vk_prepare_install(prep_page_progress, &g_prep_cancel);
    g_prep_code = code;
    if (code == 0) g_prepared_here = true;
    if (code != 0) vk_prepare_skip_this_start();  // (cancelled or failed: what is done stays; the game starts)
    g_prep = PREP_DONE;
    return NULL;
}
static void prep_start(void) {
    g_prep_cancel = 0;
    g_prep_t0 = g_prep_phase_t0 = SDL_GetTicksNS();
    g_prep_last_phase = -1;
    g_prep_phase = 0, g_prep_done = 0, g_prep_total = 0;
    g_prep = PREP_RUN;
    pthread_t t;
    if (pthread_create(&t, NULL, prep_page_work, NULL) == 0) pthread_detach(t);
    else { vk_prepare_skip_this_start(); g_prep = PREP_DONE; }
}
static void prep_card(float scale) {
    ImGuiIO &io = ImGui::GetIO();
    float u = ov_unit(), padx = 28 * scale;  // (the header's margin: config_page)
    ImVec2 area = page_area(scale, u, ImGui::GetCursorPosY() + 14 * u, padx, false);
    ImGui::SetCursorPos(ImVec2(padx, ImGui::GetCursorPosY() + 14 * u));
    ImGui::BeginChild("##prep", area, ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NavFlattened | ImGuiWindowFlags_NoScrollbar);
    static const char *const why = "The game's shaders are turned into ones your GPU runs, once, before playing. Without it they "
                                   "are made the first time each one is needed, which shows as short stutters for a while. "
                                   "It takes a few minutes and is only needed again after an update "
                                   "that changes them, or when you ask for it in the menu.";
    static int shown = -1;
    focus_on_change(&shown, g_prep.load());
    if (g_prep.load() == PREP_ASK) {
        opt_begin("##prep-ask", scale);
        opt_section("Compile the shaders now?");
        if (opt_button("Compile now", why)) prep_start();
        if (opt_button("Later", "Starts without compiling. The shaders are made while you play, which shows as short stutters, and you are asked again at the next start.")) {
            vk_prepare_skip_this_start(); g_prep = PREP_DONE;
        }
        opt_end();
    } else {
        int ph = g_prep_phase.load(), d = g_prep_done.load(), n = g_prep_total.load();
        uint64_t now = SDL_GetTicksNS();
        if (ph != g_prep_last_phase) g_prep_last_phase = ph, g_prep_phase_t0 = now;
        static const char *const steps[] = {"Step 1 of 3: translating the game's shaders", "Step 2 of 3: compiling them for your GPU",
                                            "Step 3 of 3: compiling the recorded pipelines"};
        float f = n > 0 ? (float)d / (float)n : 0;
        double el = (now - g_prep_t0) / 1e9, pel = (now - g_prep_phase_t0) / 1e9;
        char count[64], t[160], line[360];
        if (n > 0) snprintf(count, sizeof count, "%d / %d", d, n);
        else snprintf(count, sizeof count, "%s", tr("finding the game's shaders..."));
        if (f > 0.02f && pel > 3) {
            double left = pel / f - pel;
            snprintf(t, sizeof t, tr("%d:%02d so far, about %d:%02d left in this step"), (int)el / 60, (int)el % 60, (int)left / 60, (int)left % 60);
        } else snprintf(t, sizeof t, tr("%d:%02d so far"), (int)el / 60, (int)el % 60);
        snprintf(line, sizeof line, "%s   %s   %s", tr(steps[ph >= 0 && ph <= 2 ? ph : 1]), count, t);
        progress_block(area.x, tr("Compiling the shaders"), f, line, NULL);
        opt_begin("##prep-run", scale);  // (Stop as a row: its description - what stays - on the right)
        if (opt_button("Stop and play", "What is compiled so far is kept; the rest is made while you play."))
            g_prep_cancel = 1;
        opt_end();
    }
    ImGui::EndChild();
    page_hints(scale);
    (void)io;
}
#endif

bool menu_sidebar_focused(void);
void menu_focus_sidebar(void);
void menu_hint_bar(float scale, int mode);
float menu_hint_bar_height(float scale);
// The last session's crash (2026-11-19), at the next start, once: its reason, and the report's text copied or its
// file shown for a bug report (on Linux the crash's own box can't have buttons, so this is where they are)
static char g_crash_path[1200], g_crash_reason[256];
static bool g_crash_notice;
static int g_crash_action;  // 1 copied (see diagnostics_copy_status), 2 shown, 3 not shown
static void crash_page(float scale) {
    static int shown = -1;
    pg_page_changed(&shown, 1);
    float u = ov_unit(), padx, w;
    pg_column(&padx, &w);
    float cx = padx + w * 0.5f, y = 98 * u;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    pg_center(dl, cx, y, 26 * u, kWhiteCol, tr("The game closed unexpectedly last time"));
    y += 40 * u;
    y += pg_wrap(dl, ImVec2(padx + w * 0.1f, y), w * 0.8f, 13 * u, kBodyCol, tr(g_crash_reason), true) + 20 * u;
    if (pg_button("Continue to the game", ImVec2(padx, y), w, true)) g_config_result = 1;
    y += 36 * u + 26 * u;
    const char *a = strrchr(g_crash_path, '/'), *b = strrchr(g_crash_path, '\\');
    const char *name = a > b ? a + 1 : b ? b + 1 : g_crash_path;
    int copy = diagnostics_copy_status();
    const char *cs = g_crash_action == 1 ? (copy > 0 ? "Copied: paste it into the bug report (Ctrl+V)." : copy == 0 ? "Copying..." : "Could not copy it. Attach the file instead.")
                   : g_crash_action == -1 ? "Could not copy it. Attach the file instead." : "To report it: paste its text into the bug report.";
    if (pg_card("copy", ImVec2(padx, y), w, g_crash_action == 1 && copy > 0 ? IC_CHECK : IC_PLUS, kGoldCol, tr("Copy the crash report"), tr(cs), tr("Copy")))
        g_crash_action = diagnostics_copy_report(g_crash_path) ? 1 : -1;
    y += (kCardH + 9) * u;
    if (pg_card("show", ImVec2(padx, y), w, IC_FOLDER, kGoldCol, tr("Show the report file"), g_crash_action == 3 ? g_crash_path : name, tr("Open")))
        g_crash_action = diagnostics_show_report(g_crash_path) ? 2 : 3;
    pg_footer(scale, 28 * scale, 3);
}

// The configuration program (--configure: Captain Toad Configuration.exe): the menu's settings alone, no game
static bool g_configure;
// Restore defaults (#173): a confirmation, then settings.c settings_restore_switch (the old file kept as a backup)
static int g_restore_dialog;     // 0 none, 1 asking
static bool g_restore_auto;      // (tests: Restore pressed)
static char g_restore_note[640];  // the line after a reset, under the buttons
static void restore_dialog(float scale) {
    if (!g_restore_dialog) return;
    const char *title = "Restore defaults?###restore-defaults";
    if (!ImGui::IsPopupOpen(title)) ImGui::OpenPopup(title);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(ImGui::GetIO().DisplaySize.x * 0.9f, 900 * scale), 0), ImGuiCond_Always);
    if (!ImGui::BeginPopupModal(title, NULL, ImGuiWindowFlags_AlwaysAutoResize)) return;
    ImGui::TextWrapped("%s", tr("Every setting goes back to the default: the game looks and runs as on the Switch, fullscreen at "
                                "your display's resolution."));
    ImGui::Spacing();
    ImGui::TextWrapped("%s", tr("Kept: your controls, languages, graphics card and volume. Your current settings are saved "
                                "as a backup file next to settings.ini."));
    ImGui::Spacing();
    static bool focused;
    if (!focused) { ImGui::SetKeyboardFocusHere(); ImGui::SetNavCursorVisible(true); focused = true; }
    if (ImGui::Button(tr("Cancel")) || ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight)) {
        g_restore_dialog = 0, focused = false;
        ImGui::CloseCurrentPopup();
    }
    ImGui::SameLine();
    if (ImGui::Button(tr("Restore defaults")) || g_restore_auto) {
        g_restore_auto = false;
        char backup[600];
        bool ok = settings_restore_switch(backup, sizeof backup);
        const char *base = backup + strlen(backup);
        while (base > backup && base[-1] != '/' && base[-1] != 92) base--;  // (92: a backslash)
        if (!ok) snprintf(g_restore_note, sizeof g_restore_note, "%s", tr("The backup couldn't be written: nothing was changed."));
        else if (*base) snprintf(g_restore_note, sizeof g_restore_note, tr_fmt("Defaults restored. Your old settings: %s"), base);
        else snprintf(g_restore_note, sizeof g_restore_note, "%s", tr("Defaults restored."));
        g_restore_dialog = 0, focused = false;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

static void config_page(float scale, ImFont *font, ImFont *big) {
    ImGuiIO &io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::Begin("##config", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                       ImGuiWindowFlags_NoBackground);
    ImGui::PushFont(font);
    float pad = 28 * scale;
    float cardw = io.DisplaySize.x, cardh = io.DisplaySize.y;
    ImVec2 c0(0, 0);
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, theme_u32(kPanelV));
    // the header: the name and the version (the game installed); in Settings, "Settings" after it
    static const char *ver = loader_peek_version("extracted/exefs/main");  // (which game is installed: runtime/loader.c)
    bool crash = !g_configure;
#ifndef __APPLE__
    if (g_prep.load() == PREP_ASK || g_prep.load() == PREP_RUN) crash = false;
#endif
    if (crash) pg_header(pad, ver);
    else {
        ImGui::SetCursorPos(ImVec2(c0.x + pad, c0.y + pad * 0.8f));
        ImGui::BeginGroup();
        page_header(cardw - 2 * pad, ver);
        ImGui::EndGroup();
    }
#ifndef __APPLE__
    if (g_prep.load() == PREP_ASK || g_prep.load() == PREP_RUN) {  // (the shader preparation: this card only)
        prep_card(scale);
        ImGui::PopFont();
        ImGui::End();
        return;
    }
#endif
    if (!g_configure) {
        crash_page(scale);
    } else {  // (the configuration program: the settings, saved and closed; no game)
        bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);
        float footer = ImGui::GetFontSize() + 2 * 14 * scale + menu_hint_bar_height(scale) + 30 * scale +
                       (g_restore_note[0] ? ImGui::GetFontSize() + 8 * scale : 0);
        float top = ImGui::GetCursorPosY() + 10 * scale;
        ImGui::SetCursorPos(ImVec2(c0.x + pad, top));
        ImGui::BeginChild("##cfgtabs", ImVec2(cardw - 2 * pad, c0.y + cardh - top - footer), ImGuiChildFlags_None,
                          ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NavFlattened);
        menu_tabs_draw(scale, font, big, false, NULL);
        ImGui::EndChild();
        // the footer: its buttons, then the hint bar
        ImGui::SetCursorPos(ImVec2(c0.x + pad, c0.y + cardh - footer + 8 * scale));
        if (accent_button("Save and close", scale)) g_config_result = 2;
        ImGui::SameLine(0, 14 * scale);
        if (plain_button("Restore defaults", scale)) g_restore_dialog = 1, g_restore_note[0] = 0;
        restore_dialog(scale);
        if (g_restore_note[0]) {
            ImGui::SetCursorPosX(c0.x + pad);
            ImGui::TextColored(kTextDimV, "%s", g_restore_note);
        }
        ImGui::SetCursorPosX(c0.x + pad);
        ImGui::BeginGroup();
        menu_hint_bar(scale, 1);
        ImGui::EndGroup();
        // B / Esc: in a page, back to the sidebar
        if (!any_popup && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
            if (!menu_sidebar_focused() && ImGui::GetCurrentContext()->NavCursorVisible) menu_focus_sidebar();
    }
    ImGui::PopFont();
    ImGui::End();
}

// (main thread) the window's frame with the page drawn; shot: a test's picture of it
static void page_frame(SDL_Window *w, const char *shot) {
#ifdef __APPLE__
    @autoreleasepool {
        (void)shot;
        CAMetalLayer *layer = (__bridge CAMetalLayer *)ui_metal_layer();
        id<MTLDevice> dev = (__bridge id<MTLDevice>)ui_metal_device();
        static id<MTLCommandQueue> queue;
        if (!queue) queue = [dev newCommandQueue];
        id<CAMetalDrawable> d = layer ? [layer nextDrawable] : nil;
        if (d) {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            menu_render(dev, cb, d.texture);
            [cb presentDrawable:d];
            [cb commit];
        } else {
            SDL_Delay(16);
        }
    }
#else
    static const float bgc[4] = {0, 0, 0, 1};
    if (vk_frame_begin(bgc)) {
        int pw, ph;
        SDL_GetWindowSizeInPixels(w, &pw, &ph);
        menu_render(vk_frame_cmd(), (uint32_t)pw, (uint32_t)ph);
        vk_frame_end(shot);
    } else {
        SDL_Delay(16);
    }
#endif
}

// SDL sends a controller's buttons only once it is opened: the game's input (input.c) opens them later, so these pages do
// (owner 2026-11-16: they answered only mouse and keyboard). input.c finds them open and takes them over.
static void pads_open(void) {
    SDL_InitSubSystem(SDL_INIT_GAMEPAD);
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n; i++) SDL_OpenGamepad(ids[i]);
    SDL_free(ids);
}
static void pad_added(const SDL_Event &e) {
    if (e.type == SDL_EVENT_GAMEPAD_ADDED && !SDL_GetGamepadFromID(e.gdevice.which)) SDL_OpenGamepad(e.gdevice.which);
}

bool config_run(void) {
    // (test runs and --play: straight into the game)
    const char *skip_vars[] = {"CTOAD_NO_CONFIG", "CTOAD_INPUT", "CTOAD_HOST_INPUT", "CTOAD_WARP", "CTOAD_HIDDEN",
                               "CTOAD_EXIT_AFTER_SHOT", "CTOAD_SETUP_EXIT_WHEN_DONE", "CTOAD_BIND_TEST"};
    // --play (RecompLauncher starts the game so, and Steam launch options): no settings - but a full shader preparation
    // that is due runs here, on the page's progress card, then the game starts. It had a small window of its own
    // (vk_prepare_before_start), stuck at "0 / 0" while the shaders were read, which players took for an old version.
    bool play_prep = false;
#ifndef __APPLE__
    if (getenv("CTOAD_PLAY")) {
        bool test = false;
        for (size_t i = 1; i < sizeof skip_vars / sizeof *skip_vars; i++) test |= getenv(skip_vars[i]) && *getenv(skip_vars[i]);
        if (!test) { settings_load(); play_prep = vk_prepare_due(); }
        if (play_prep) LOG("[config] --play with a shader preparation due: it runs on the page, then the game\n");
    }
#endif
    for (const char *v : skip_vars)
        if (const char *e = getenv(v); e && *e && !(v == skip_vars[0] && !strcmp(e, "0")) && !getenv("CTOAD_PREP_PAGE_TEST") &&
                                       !(v == skip_vars[0] && play_prep)) {
            LOG("[config] page skipped: %s is set%s\n", v, v == skip_vars[0] ? " (or --play)" : "");
            return true;
        }
    settings_load();
#ifndef __APPLE__
    bool prep_due = vk_prepare_due() || getenv("CTOAD_PREP_PAGE_TEST");  // (no window of its own: asked here)
#else
    bool prep_due = false;
#endif
    {   // the last session crashed (its notice not shown yet): shown once
        bool seen = true;
        g_crash_notice = diagnostics_last_crash_info(g_crash_path, sizeof g_crash_path, g_crash_reason, sizeof g_crash_reason,
                                                     &seen) && !seen;
        if (g_crash_notice) {
            LOG("[config] the last session crashed: %s (%s)\n", g_crash_reason, g_crash_path);
            diagnostics_last_crash_seen();
        }
    }
    if (!prep_due && !g_crash_notice) {
        LOG("[config] nothing to ask: straight into the game\n");
        return true;
    }
    ui_window_init();
#ifndef __APPLE__
    // --play, or only the settings' shader variants due (a few seconds, device.c VARIANTS_MARK): no question, made right
    // away, then the game
    bool prep_now = play_prep || (prep_due && vk_prepare_variants_only());
    auto prep_begin = [&] { if (prep_now) prep_start(); else g_prep = PREP_ASK; };
    if (prep_due && !g_crash_notice) prep_begin();
#endif
    SDL_Window *w = ui_window();
    LOG("[config] a page before the game: %s%s\n", g_crash_notice ? "the last crash " : "", prep_due ? "the shaders" : "");
    g_config_result = 0;
    g_config = true;
    menu_setup_mode(true);
    static const char *shot = getenv("CTOAD_CONFIG_SHOT");  // (test) <frame>: the page as build/config.png, then the game
    long frame = 0;
    int result = 0;
    pads_open();
    switch2_start();  // (Switch 2 controllers over Bluetooth: runtime/switch2.h)
    while (!result) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_QUIT) result = 2;
            else {
                pad_added(e);
                menu_handle_event(&e);
            }
        }
        menu_apply_window_requests(w);
        {   // the display's refresh for Frame rate: Match display (the game's renderer keeps it current later)
            SDL_DisplayID d = SDL_GetDisplayForWindow(w);
            const SDL_DisplayMode *m = d ? SDL_GetCurrentDisplayMode(d) : NULL;
            if (m && m->refresh_rate > 0) g_display_hz = (int)(m->refresh_rate + 0.5f);
        }
        {   // (60 frames a second: the page is static, and a mailbox swapchain would otherwise draw it flat out)
            static uint64_t next;
            uint64_t now = SDL_GetTicksNS();
            if (next > now && next - now < 100000000ull) SDL_DelayNS(next - now);  // (a sleep, no spinning: a page, not the game)
            next = (next > now && next - now < 100000000ull ? next : now) + 16666667ull;
        }
        frame++;
        bool s = shot && frame == atol(shot);
#ifndef __APPLE__
        // CTOAD_PREP_PAGE_TEST=1 (tests): the question at frame 60 (build/prep_ask.png), Compile now at 90, the progress
        // at 900 (build/prep_run.png), then stopped. =play: Compile now at 90, left to finish, then the game (a new
        // player's path: tools' stutter census)
        static const char *pt = getenv("CTOAD_PREP_PAGE_TEST");
        const char *pshot = NULL;
        if (pt && !strcmp(pt, "play")) {
            if (frame == 90 && g_prep.load() == PREP_ASK) prep_start();
        } else if (pt) {
            if (frame == 60) pshot = "build/prep_ask.png";
            if (frame == 90 && g_prep.load() == PREP_ASK) prep_start();
            if (frame == 900) pshot = "build/prep_run.png";
            if (frame == 901) g_prep_cancel = 1;
        }
        if (pshot) { page_frame(w, pshot); continue; }
#endif
        page_frame(w, s ? "build/config.png" : NULL);
        if (s) result = 1;
        if (!result) result = g_config_result.exchange(0);
#ifndef __APPLE__
        // on from the crash notice with a preparation due: that first (the shot test: straight on)
        if (result == 1 && !s && g_prep.load() == PREP_NONE && prep_due) { prep_begin(); result = 0; }
        static bool quit_after;  // (closed while compiling: it stops first, then the program exits)
        if (g_prep.load() == PREP_RUN && result == 2) { g_prep_cancel = 1; quit_after = true; result = 0; }
        if (g_prep.load() == PREP_DONE && !result) result = quit_after ? 2 : 1;
#endif
    }
#ifndef __APPLE__
    while (g_prep.load() == PREP_RUN) SDL_Delay(20);  // (stopped: its process ends)
#endif
    g_config = false;
    menu_setup_mode(false);
    settings_save();
    LOG("[config] %s\n", result == 1 ? "play" : "exit");
    if (result == 1) restart_after_prep();
    return result == 1;
}

// ---- the installer's steps (the folder, the confirmation, the work, done), each drawn from y over the width w
ImFont *menu_font_digits(void);  // (menu.mm: the big percentage's)
static void step_game(float x, float y, float w, int ck, const GameCheck &c, const std::string &game, int dck, const std::string &dlc) {
    float u = ov_unit(), cx = x + w * 0.5f;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (ck == CK_BAD) {  // (a folder dropped on this page is checked at once too)
        y += pg_message(ImVec2(x, y), w, tr(c.head.c_str()), tr(c.hint.c_str())) + 16 * u;
        if (pg_button("Choose another folder", ImVec2(x, y), w, true)) forget_game();
        char found[600];
        if (!c.version.empty()) snprintf(found, sizeof found, "Captain Toad: Treasure Tracker, %s %s.", tr("version"), c.version.c_str());
        else snprintf(found, sizeof found, tr("No usable game in %s"), fit(game, w * 0.28f).c_str());
        const PgCol err[3] = {{"What we found", found, "", 0, false},
                              {"What is needed", tr("Your own copy of the game, version 1.4.2, in a folder with exefs and romfs."), "", 0, false},
                              {"Your files", tr("Nothing was changed. You can choose another folder at any time."), "", 0, false}};
        pg_columns(ImVec2(x, y + (36 + 20) * u), w, err);
        return;
    }
    // the game, and beside it the DLC, if the player has it; then Continue (owner 2026-12-10: both on this step)
    float gap = 10 * u, w1 = (w - gap) * 0.6f, w2 = w - gap - w1;
    bool busy = ck == CK_BUSY, ok = ck == CK_OK, go = ok && dck != CK_BUSY;
    char t[64];
    snprintf(t, sizeof t, "Captain Toad %s", c.version.c_str());
    if (ok ? pg_zone("game", ImVec2(x, y), w1, ZONE_SET, IC_CHECK, t, fit(game, w1 - 24 * u).c_str(), tr("Select to change it"), true, false)
           : pg_zone("game", ImVec2(x, y), w1, ZONE_EMPTY, IC_FOLDER, tr(busy ? "Checking your game..." : "Drop your game's folder here"),
                     tr(busy ? "This takes a moment" : "or select to browse for it"), NULL, !busy, true))
        g_want_dialog = DLG_GAME_FOLDER;
    ImVec2 p2(x + w1 + gap, y);
    if (dck == CK_OK) {
        if (pg_zone("dlc", p2, w2, ZONE_SET, IC_CHECK, tr("DLC: Special Episode"), fit(dlc, w2 - 24 * u).c_str(), tr("Select to remove it"), true, false))
            choose_dlc("");
    } else if (dck == CK_BAD ? pg_zone("dlc", p2, w2, ZONE_BAD, IC_CROSS, tr("That folder isn't the DLC"), tr("Choose another one or go on without it"), NULL, true, false)
                             : pg_zone("dlc", p2, w2, ZONE_EMPTY, IC_PLUS, tr("DLC: Special Episode"),
                                       tr(dck == CK_BUSY ? "This takes a moment" : "Optional: if you have it, choose its folder"), NULL, dck != CK_BUSY, false))
        g_want_dialog = DLG_DLC_FOLDER;
    y += kZoneH * u + gap;
    if (pg_button(ok ? "Continue" : "Choose your game first", ImVec2(x, y), w, go, go)) g_confirm = true;
    const PgCol info[3] = {{"Which folders", tr("The ones with your own copy: the game, version 1.4.2, with exefs and romfs, and the DLC if you have it."), "", 0, false},
                           {"What happens", tr("The game is checked, copied and prepared for your PC. Only once, and it takes several minutes."), "", 0, false},
                           {"Your files", tr("They are only read on this PC. Nothing is changed or uploaded."), "", 0, false}};
    pg_columns(ImVec2(x, y + (36 + 18) * u), w, info);
}
static void step_confirm(float x, float y, float w, const GameCheck &c, const std::string &game, double dlc_gb, const std::string &dest, const std::string &notice) {
    float u = ov_unit(), cx = x + w * 0.5f, textw = w - 200 * u;
    char t[200], line[400];
    snprintf(t, sizeof t, "Captain Toad: Treasure Tracker %s%s%s", c.version.c_str(), dlc_gb > 0 ? " + " : "", dlc_gb > 0 ? tr("DLC Special Episode") : "");
    if (pg_card("game", ImVec2(x, y), w, IC_CHECK, kGoldCol, t, fit(game, textw).c_str(), tr("Change"))) g_confirm = false;  // (the first step, both folders kept)
    y += (kCardH + 9) * u;
    double have = free_gb(dest.c_str());
    double need = c.need_gb + dlc_gb;
    bool room = have < 0 || have >= need;
    if (!notice.empty()) snprintf(line, sizeof line, "%s", tr(notice.c_str()));
    else if (have < 0) snprintf(line, sizeof line, tr("Needs %.0f GB. Your saves are kept here too."), ceil(need));
    else if (!room) snprintf(line, sizeof line, tr("Needs %.0f GB and only %.0f GB are free. Choose a folder on another drive."), ceil(need), floor(have));
    else snprintf(line, sizeof line, tr("Needs %.0f GB, %.0f GB are free. Your saves are kept here too."), ceil(need), floor(have));
    bool bad = !room || !notice.empty();
    std::string where = std::string(tr("Installs to")) + " " + fit(dest, textw - 90 * u);
    if (pg_card("dest", ImVec2(x, y), w, bad ? IC_CROSS : IC_FOLDER, bad ? kBadCol : kGoldCol, where.c_str(), line, tr("Change"), true, !room)) g_want_dialog = DLG_DEST;
    y += (kCardH + 22) * u;
    if (pg_button("Install", ImVec2(x, y), w, room, room)) g_want_install = true;
    y += (36 + 14) * u;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    pg_center(dl, cx, y, 13 * u, kDimCol, tr("It takes several minutes and is done only once."));
    pg_center(dl, cx, y + 19.5f * u, 13 * u, kDimCol, tr("You can keep using your PC."));
}
static void step_busy(float x, float y, float w) {
    float u = ov_unit(), cx = x + w * 0.5f, f = fminf(1, g_frac.load()), secs = (float)((plat_now_ns() - g_t0) / 1e9);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    char pct[16], line[200];
    snprintf(pct, sizeof pct, "%.0f%%", f * 100);
    ImFont *big = menu_font_digits();
    float fs = 64 * u;
    dl->AddText(big, fs, ImVec2(cx - big->CalcTextSizeA(fs, FLT_MAX, 0, pct).x * 0.5f, y + 10 * u), kGoldCol, pct);
    y += 10 * u + fs + 10 * u;
    int left = f > 0.04f ? (int)ceil(secs * (1 - f) / f / 60) : 0;
    if (g_code_only) snprintf(line, sizeof line, "%s", tr("Getting the game ready for this version. A few minutes, only once."));
    else if (left > 0) snprintf(line, sizeof line, tr("About %d min left. You can keep using your PC."), left);
    else snprintf(line, sizeof line, "%s", tr("You can keep using your PC."));
    pg_center(dl, cx, y, 13 * u, kBodyCol, line);
    y += (13 + 18) * u;
    dl->AddRectFilled(ImVec2(x, y), ImVec2(x + w, y + 6 * u), ov_col(255, 255, 255, 0.12f));
    dl->AddRectFilled(ImVec2(x, y), ImVec2(x + w * f, y + 6 * u), kGoldCol);
    y += (6 + 20) * u;
    if (g_code_only) return;  // (one phase: the game code)
    static const float end[] = {kBarData, kBarCode, 1};  // (the bar's phases: data_progress, code_progress, shader_progress)
    static const char *const names[] = {"Game data", "Game code", "Graphics"};
    static const char *const what[] = {"Copying the levels, music and textures", "Converting it for your PC",
                                       "Preparing them for your graphics card, so the game doesn't stutter"};
    PgCol c[3];
    for (int i = 0; i < 3; i++) {
        float from = i ? end[i - 1] : 0;
        int st = f >= end[i] ? 2 : f >= from ? 1 : 0;
        char n[16];
        snprintf(n, sizeof n, "%.0f%%", (f - from) / (end[i] - from) * 100);
        c[i] = {names[i], tr(what[i]), st == 2 ? tr("Done") : st ? n : tr("Waiting"), st == 2 ? IC_CHECK : st ? IC_RUN : IC_DOT, !st};
    }
    pg_columns(ImVec2(x, y), w, c);
}
static void step_failed(float x, float y, float w, const std::string &head, const std::string &hint) {
    float u = ov_unit();
    y += pg_message(ImVec2(x, y), w, tr(head.c_str()), tr(hint.c_str())) + 16 * u;
    float gap = 8 * u, lw = (w - gap) / 3;
    if (pg_button("Choose another folder", ImVec2(x, y), lw, true, false)) g_code_only = false, forget_game(), g_state = ST_IDLE;
    if (pg_button("Try again", ImVec2(x + lw + gap, y), w - lw - gap, true)) g_want_retry = true;
    y += (36 + 20) * u;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    const PgCol c[3] = {{"How far it got", "", "", 0, false},
                        {"If it happens again", tr("Report the problem with CaptainToadRecomp.log, from the install folder."), "", 0, false},
                        {"Your files", tr("Your copy of the game was not changed."), "", 0, false}};
    pg_columns(ImVec2(x, y), w, c, 21 * u + 3 * 18.75f * u);
    static const char *const names[] = {"Game data", "Game code", "Graphics"};
    for (int i = 0; i < 3; i++) {  // (the phases, as the progress page names them)
        int st = i == g_fail_phase ? 0 : i < g_fail_phase && (i > 0 || g_data_done) ? 1 : 2;
        char t[120];
        snprintf(t, sizeof t, "%s: %s", tr(names[i]), tr(st == 0 ? "failed" : st == 1 ? "done" : "not started"));
        float fs = 12.5f * u, ly = y + 21 * u + i * 18.75f * u + 3 * u;
        dl->AddText(ImGui::GetFont(), fs, ImVec2(x, ly), ov_col(167, 169, 173), t);
        pg_icon(dl, st == 0 ? IC_CROSS : st == 1 ? IC_CHECK : IC_DOT, ImVec2(x + pg_w(fs, t) + 12 * u, ly + fs * 0.55f), 12 * u,
                st == 0 ? kBadCol : st == 1 ? kGoldCol : ov_col(125, 128, 135));
    }
}
static void step_done(float x, float y, float w) {
    float u = ov_unit(), cx = x + w * 0.5f;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    pg_center(dl, cx, y + 14 * u, 30 * u, kWhiteCol, tr("Ready to play"));
    pg_center(dl, cx, y + 54 * u, 13 * u, kDimCol, tr("In the game, Esc opens the menu. On a controller, press its two middle buttons together."));
    y += 88 * u;
    if (pg_button("Play", ImVec2(x, y), w, true)) g_want_play = true;
    y += (36 + 22) * u;
    if (pg_card("folder", ImVec2(x, y), w, IC_FOLDER, kGoldCol, tr("Open the game's folder"), fit(rt_data_root(), w - 200 * u).c_str(), tr("Open")))
        g_want_folder = true;
}

void setup_draw(float scale, void *font_v, void *font_big_v) {
    ImFont *font = (ImFont *)font_v, *big = (ImFont *)font_big_v;
    if (g_config.load()) { config_page(scale, font, big); return; }
    ImGuiIO &io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::Begin("##setup", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PushFont(font);
    // the install page, in the in-game menu's look (owner 2026-12-09): black, the name over a hairline, the steps, then
    // one thing at a time
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, theme_u32(kPanelV));
    float u = ov_unit(), padx = 28 * scale, x, w;  // (padx: the header's and the footer's margin, the menu's)
    pg_column(&x, &w);
    pg_header(padx, NULL);

    std::string head, hint, game, dlc, dest, notice;
    GameCheck c;
    pthread_mutex_lock(&g_lock);
    head = g_fail_head, hint = g_fail_hint;
    game = g_pick_game, dest = g_dest.empty() ? g_here : g_dest;
    if (g_notice_row == ROW_DEST) notice = g_notice;
    c = g_check;
    dlc = g_pick_dlc;
    double dlc_gb = g_dlc_gb;
    int ck = g_ck.load(), dck = g_dlc_ck.load();
    pthread_mutex_unlock(&g_lock);
    int st = g_state.load();
    static int shown = -1;
    bool confirm = ck == CK_OK && g_confirm.load();
    pg_page_changed(&shown, st * 100 + (st == ST_IDLE ? ck * 10 + (confirm ? 9 : dck) : 0));

    float y = kFrameBody * u;
    int step = st == ST_DONE ? 3 : st == ST_BUSY || st == ST_FAILED ? 2 : confirm ? 1 : 0;
    if (!g_code_only) pg_steps(ImVec2(x, kFrameSteps * u), w, step, st == ST_FAILED ? ERR_INSTALL : st == ST_IDLE && ck == CK_BAD ? ERR_GAME : ERR_NONE);
    if (st == ST_BUSY) step_busy(x, y, w);
    else if (st == ST_FAILED) step_failed(x, y, w, head, hint);
    else if (st == ST_DONE) { if (!g_code_only) step_done(x, y, w); }
    else if (confirm) step_confirm(x, y, w, c, game, dlc_gb, dest, notice);
    else step_game(x, y, w, ck, c, game, dck, dlc);
    bool back = st == ST_IDLE && confirm;
    if (back && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))) g_confirm = false;
    pg_footer(scale, padx, back ? 4 : st == ST_FAILED ? 5 : 3, st == ST_BUSY ? tr("If you close this window, the installation stops.") : NULL);
    ImGui::PopFont();
    ImGui::End();
}

// ------------------------------------------------------------------ the loop (main thread)
bool setup_run(const char *root) {
    g_root = root;
    g_here = rt_data_root();
    ui_window_init();
    SDL_Window *w = ui_window();
    std::string r = root;
    LOG("[setup] data root %s, game files %s\n", rt_data_root(), root);
    if (loader_peek_game((r + "/exefs/main").c_str()) != GAME_OTHER && data_there(r)) {
        g_code_only = true;  // a new version of the app: the files are there, its game code isn't
        start_work();
    }
    menu_setup_mode(true);
    pads_open();
    // (tests) the choices as given
    if (const char *p = getenv("CTOAD_SETUP_PICK"); p && *p) choose_game(p);
    if (const char *p = getenv("CTOAD_SETUP_DLC"); p && *p) choose_dlc(p);
    bool test_confirm = getenv("CTOAD_SETUP_CONFIRM") != NULL;  // (Continue pressed as soon as it can be)
    if (const char *d = getenv("CTOAD_SETUP_DEST"); d && *d) g_dest = d;
    if (const char *s = getenv("CTOAD_SETUP_START"); s && atoi(s) && !g_pick_game.empty() && g_state.load() == ST_IDLE)
        g_want_install = true;
    static const char *shot = getenv("CTOAD_SETUP_SHOT");  // (test) <frame>: the page as build/setup.png
    long frame = 0;
    for (;;) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_QUIT) {  // (a build running: its helpers end with this process)
                LOG("window closed during setup\n");
                g_cancel = 1;
                menu_setup_mode(false);
                return false;
            }
            pad_added(e);
            if (e.type == SDL_EVENT_DROP_FILE && e.drop.data && g_state.load() == ST_IDLE) {  // (a folder dropped on the window: the DLC's or the game's)
                if (dlc_is_folder(e.drop.data)) choose_dlc(e.drop.data);
                else choose_game(e.drop.data);
            }
            menu_handle_event(&e);
        }
        menu_apply_window_requests(w);
        if (test_confirm && g_ck.load() == CK_OK && g_dlc_ck.load() != CK_BUSY) g_confirm = true, test_confirm = false;
        bool busy = g_state.load() == ST_BUSY;
        {   // (the bar against the clock, in the log: are its phases' shares right?)
            static int tenth;
            int t = (int)(g_frac.load() * 10);
            if (busy && t > tenth) LOG("[setup] %d%% after %.0fs\n", t * 10, (double)(plat_now_ns() - g_t0) / 1e9);
            tenth = t;
        }
        switch (busy ? (int)DLG_NONE : g_want_dialog.exchange(DLG_NONE)) {
        case DLG_GAME_FOLDER: SDL_ShowOpenFolderDialog(picked_game, NULL, w, NULL, false); break;
        case DLG_DLC_FOLDER: SDL_ShowOpenFolderDialog(picked_dlc, NULL, w, NULL, false); break;
        case DLG_DEST: SDL_ShowOpenFolderDialog(picked_dest, NULL, w, g_here.c_str(), false); break;
        default: break;
        }
        if (g_want_folder.exchange(false)) diagnostics_show_report((std::string(rt_data_root()) + "/extracted").c_str());
        if (g_want_retry.exchange(false) && !busy) {
            if (g_code_only) start_work();
            else g_want_install = true;
        }
        if (!busy && g_dlc_ck.load() != CK_BUSY && g_want_install.exchange(false)) {  // (the DLC's folder still being looked at: after that)
            pthread_mutex_lock(&g_lock);
            std::string game = g_pick_game, dlc = g_dlc_dir, dest = g_dest;
            // another folder for the game: the data root moves there (paths.c rt_set_data_root, remembered next to the
            // exe); the program itself stays where it is
            bool ok = true;
            if (!dest.empty() && norm(dest) != norm(g_here)) {
                ok = rt_set_data_root(dest.c_str());
                if (ok) g_here = rt_data_root(), g_dest.clear(), g_notice.clear(), g_notice_row = -1;
                else g_notice = "That folder can't be used. Choose one you own, in Documents or on another drive.", g_notice_row = ROW_DEST;
            }
            pthread_mutex_unlock(&g_lock);
            if (ok) {
                g_job_game = game, g_job_dlc = dlc, g_code_only = false;
                start_work();
            }
        }
        if (g_state.load() == ST_DONE && getenv("CTOAD_SETUP_EXIT_WHEN_DONE")) {  // (test) end here, the game not started
            LOG("[setup] done; exiting (CTOAD_SETUP_EXIT_WHEN_DONE)\n");
            menu_setup_mode(false);
            return false;
        }
        if (!g_code_only && shot && getenv("CTOAD_SETUP_STATE") && frame == 0) {  // (test) a page without the work: busy, failed, done
            const char *t = getenv("CTOAD_SETUP_STATE");
            g_t0 = plat_now_ns() - 180000000000ull, g_frac = 0.16f;
            if (!strcmp(t, "failed")) g_data_done = true, g_phase = 1, fail("The game code couldn't be converted", "Make sure there's about 2 GB free and try again.");
            else g_state = !strcmp(t, "busy") ? ST_BUSY : ST_DONE;
        }
        if (g_state.load() == ST_DONE && (g_code_only || g_want_play.exchange(false))) {
            if (!g_code_only && !getenv("CTOAD_WINDOW")) {  // a new install plays in fullscreen (the menu can change it)
                g_settings.window_mode = BORDERLESS;
                settings_save();
                menu_request_window_apply();
                menu_apply_window_requests(w);
            }
            if (!g_code_only) restart_after_prep();
            break;
        }
#ifdef __APPLE__
        @autoreleasepool {  // the window's Metal layer: the page drawn over the whole drawable, then presented
            CAMetalLayer *layer = (__bridge CAMetalLayer *)ui_metal_layer();
            id<MTLDevice> dev = (__bridge id<MTLDevice>)ui_metal_device();
            static id<MTLCommandQueue> queue;
            if (!queue) queue = [dev newCommandQueue];
            id<CAMetalDrawable> d = layer ? [layer nextDrawable] : nil;
            if (d) {
                id<MTLCommandBuffer> cb = [queue commandBuffer];
                menu_render(dev, cb, d.texture);
                [cb presentDrawable:d];
                [cb commit];
            } else {
                SDL_Delay(16);
            }
        }
#else
        static const float bgc[4] = {92 / 255.0f, 148 / 255.0f, 238 / 255.0f, 1};
        if (vk_frame_begin(bgc)) {
            int pw, ph;
            SDL_GetWindowSizeInPixels(w, &pw, &ph);
            menu_render(vk_frame_cmd(), (uint32_t)pw, (uint32_t)ph);
            frame++;
            bool s = shot && frame == atol(shot);
            vk_frame_end(s ? "build/setup.png" : NULL);
        } else {
            SDL_Delay(16);
        }
#endif
        // 60 pictures a second, also while it works (owner 2026-11-18: at the ~15 a second it had while installing, the
        // page and its progress bar looked stuck). The cost is small now that it is paced: on a handheld PC the page at
        // 60 took 9.5% of one core, a fifth of that in the precise delay's spinning - a plain sleep here. (Unpaced, on
        // a mailbox swapchain, it was drawn thousands of times a second and took most of a core from the compile.)
        (void)busy;
        {
            static uint64_t next;
            uint64_t now = SDL_GetTicksNS();
            if (next > now && next - now < 100000000ull) SDL_DelayNS(next - now);
            next = (next > now && next - now < 100000000ull ? next : now) + 16666667ull;
        }
    }
    menu_setup_mode(false);
    return true;
}

// --configure (runtime/main.c): the configuration program - Captain Toad Configuration.exe on Windows, the AppImage's
// and the Mac app's "Configure" action. The menu's settings alone in a 1280 x 800 window of its own: the
// same settings and settings.ini, no game (no live picture behind it), saved when closed. Tests:
// CTOAD_CONFIGURE_SHOT=<frame> build/configure.png, then closed; CTOAD_CONFIGURE_RESET_TEST=<frame> the Restore
// defaults question at that frame (build/configure_reset.png 30 frames on), answered Restore 10 later, the page after it
// (build/configure_after.png 30 on), then closed.
extern int g_tab_request_ext;  // (menu.mm: tests open a tab)
extern void menu_tabs_focus(bool first_tab);
extern "C" void configure_run(void) {
    g_configure = true;
    settings_load();
    LOG("[configure] the configuration program (%s)\n", settings_current_file());
    ui_window_init();
    SDL_Window *w = ui_window();
    SDL_SetWindowTitle(w, "Captain Toad Configuration");
    g_config_result = 0;
    g_config = true;
    menu_setup_mode(true);
    if (getenv("CTOAD_MENU_TAB")) g_tab_request_ext = atoi(getenv("CTOAD_MENU_TAB"));
    pads_open();
    menu_tabs_focus(false);
    const char *shot_env = getenv("CTOAD_CONFIGURE_SHOT"), *reset_env = getenv("CTOAD_CONFIGURE_RESET_TEST");
    long shot = shot_env ? atol(shot_env) : -1, reset = reset_env ? atol(reset_env) : -1, frame = 0;
    int result = 0;
    while (!result) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_QUIT) result = 2;
            else {
                pad_added(e);
                menu_handle_event(&e);
            }
        }
        {   // the display's refresh for Frame rate: Match display
            SDL_DisplayID d = SDL_GetDisplayForWindow(w);
            const SDL_DisplayMode *m = d ? SDL_GetCurrentDisplayMode(d) : NULL;
            if (m && m->refresh_rate > 0) g_display_hz = (int)(m->refresh_rate + 0.5f);
        }
        {   // (60 a second, sleeping between: a page)
            static uint64_t next;
            uint64_t now = SDL_GetTicksNS();
            if (next > now && next - now < 100000000ull) SDL_DelayNS(next - now);
            next = (next > now && next - now < 100000000ull ? next : now) + 16666667ull;
        }
        frame++;
        const char *pic = NULL;
        if (frame == shot) pic = "build/configure.png", result = 2;
        if (reset >= 0) {
            if (frame == reset) g_restore_dialog = 1;
            if (frame == reset + 30) pic = "build/configure_reset.png";
            if (frame == reset + 40) g_restore_auto = true;
            if (frame == reset + 70) pic = "build/configure_after.png", result = 2;
        }
        page_frame(w, pic);
        if (!result) result = g_config_result.exchange(0);
    }
    g_config = false;
    menu_setup_mode(false);
    settings_save();
    LOG("[configure] saved and closed\n");
    SDL_HideWindow(w);
}
