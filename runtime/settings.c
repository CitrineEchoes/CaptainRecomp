#include "settings.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <SDL3/SDL.h>

#include "hle.h"
#include "input_bind.h"
#include "platform.h"

#define SETTINGS_FILE settings_file()

// The settings file: settings.ini in the data root (before 0.4.1: powermoon.ini, renamed at the first start - the
// name came from the project's first name). CTOAD_SETTINGS=<path>: another file (test runs never touch the player's).
static const char *settings_file(void) {
    const char *e = getenv("CTOAD_SETTINGS");
    if (e && *e) return e;
    static bool moved;
    if (!moved) {
        moved = true;
        FILE *now = fopen("settings.ini", "rb"), *old = now ? NULL : fopen("powermoon.ini", "rb");
        if (now) fclose(now);
        if (old) {
            fclose(old);
            if (rename("powermoon.ini", "settings.ini") == 0) LOG("[settings] powermoon.ini renamed to settings.ini\n");
            else LOG("[settings] couldn't rename powermoon.ini to settings.ini: reading and saving powermoon.ini\n");
        }
    }
    FILE *f = fopen("settings.ini", "rb");
    if (f) { fclose(f); return "settings.ini"; }
    f = fopen("powermoon.ini", "rb");  // (the rename failed: a read-only folder, the file in use)
    if (f) { fclose(f); return "powermoon.ini"; }
    return "settings.ini";
}
const char *settings_current_file(void) { return settings_file(); }

Settings g_settings = {
    .window_mode = BORDERLESS,  // (owner 2026-11-16: the first-start defaults, the same on Windows and Linux)
    .volume = 1.0f,
    .reverb = true,
    .discord_presence = false,  // (off until the player turns it on - owner 2026-11-17)
    .online = false,            // (vanilla: no network)
    .show_fps = false,
    .overlay_size = 1, .overlay_opacity = 80,
    .overlay_corner = OVERLAY_BOTTOM_LEFT,  // (owner 2026-11-20: the performance overlay bottom left by default)
    .overlay_gpu = true, .overlay_cpu = true, .overlay_ram = true, .overlay_graph = true, .overlay_hardware = true,
    .overlay_render = true,
#ifdef __APPLE__
    .upscaler = UPSCALE_METALFX,
#else
    .upscaler = UPSCALE_BILINEAR,
#endif
    .dlss_sharpness = 20,
    .dlss_rcas_sharpness = 20,
    .temporal_off = true,
    .fsr3_mode = DLSS_QUALITY,
    .fsr3_sharpness = 20,
    .fsr3_cas_sharpness = 20,
    .fsr4_mode = DLSS_QUALITY, .fsr4_sharpness = 20, .fsr4_cas_sharpness = 20,
    .xess_mode = DLSS_QUALITY, .xess_sharpness = 20, .xess_cas_sharpness = 20,
    .fsr1_sharpness = 90,
    .deband = true,
    .motion_blur = true,  // (as the Switch)
    .hud_quality = 0,  // (Switch: as the game draws it. The 0.4.4 sharpening, hud_sharpen, made the art look aliased - owner 2026-11-21)
    .antialias = AA_OFF,  // (owner 2026-11-20: the defaults for everyone - Off)
    .rumble = true,
    .rumble_strength = 100,
    .motion = true,
    .motion_shake_pad = -1,
    .motion_shake_key = 514,  // (BIND_MOUSE_MIDDLE: the middle mouse button - nothing else uses it by default)
    .up_pad = -1, .up_key = 0,
    .down_pad = -1, .down_key = 0,      // (no key by default)
    .spin_pad = -1, .spin_key = 21,   // (SDL_SCANCODE_R: free in the default keyboard layout)
    .shot_pad = -1, .shot_key = 69,   // (SDL_SCANCODE_F12)
    .mouse_menus = true,
    .adaptive_triggers = true,
    .pad_speaker = true,
    .pad_speaker_volume = 60,
    .touchpad_cursor = true,
    .cursor_aim = 0,  // (owner 2026-12-07: one way at a time, chosen in Accessibility; the gyro first)
    .fov = 100,
    // First start (owner, 2026-11-16): the Switch's docked setup (always docked: owner 2026-12-05), its dynamic resolution off
    // (always the full resolution) and VSync On (owner 2026-12-13, for 1.1.0: Off before - with Off, vi.c's timer isn't kept in step
    // with the display and a Steam Deck's Gaming Mode showed images twice, a stutter most seen when turning the camera).
    .game_dynres = false,
    .vsync = VSYNC_ON,
    .res_mode = RES_DISPLAY,  // (100%: the display's resolution - owner 2026-11-20)
    .memory = MEMORY_NORMAL,  // (owner 2026-11-20; Auto picked Low under 12 GB of RAM)
    .low_gpu_memory = false,  // (owner 2026-11-20: opt-in, not chosen by the GPU memory's size)
    .hdr_peak = 1000,
    .hdr_game_white = 203,
    .hdr_ui_white = 203,
    .hdr_eotf22 = true,
    .hdr_tonemap = 1,
    .grade_exposure = 100,
    .grade_highlights = 50,
    .grade_shadows = 50,
    .grade_contrast = 50,
    .grade_saturation = 50,
    .grade_highlight_sat = 50,
    .grade_bloom = 50,
    .mouse_sensitivity = 100,
    .mouse_sensitivity_y = 100,
    .aniso = ANISO_GAME,  // (the game's own level, as on the Switch - owner 2026-11-16: the defaults look as the original)
    .frame_rate = FPS_60,
    .shader_preload = false,  // (it costs a lot of memory: nvn/vulkan/exec.c preload_room)
    // (Faster kingdom arrival off by default since 2026-11-20 - owner; its four parts stay on, used once it is turned on)
    .fast_arrival = false, .arrival_mip_views = true, .arrival_barriers = true, .arrival_precreate = true, .arrival_submit = true,
    .early_fences = 1,   // (on: nvn/objects.c nvnSyncWait; owner 2026-11-16: the speed-ups on by default, every platform)
    .record_thread = 0,  // (Off for everyone - owner 2026-11-20; -1 Auto: on with an NVIDIA GPU, nvn/vulkan/exec.c dq_enabled)
    // (the Switch's controllers apply their own; 0 let a worn stick drift the map pointer, #22, #37, #106. 5% as Switch
    // emulators; it was 10%, then the owner asked for 5 with finer control, 2026-11-19)
    .stick_deadzone_l = 5, .stick_deadzone_r = 5,
    .stick_range_l = 100, .stick_range_r = 100,
    .motion_gyro_sens = 100,
    .motion_shake_threshold = 0,
    .p2_cursor_aim = 0,
    .p2_motion_gyro_sens = 100, .p2_rumble = true, .p2_rumble_strength = 100,
    .p2_device = "auto",
    .dsu = 0, .dsu_host = "127.0.0.1", .dsu_port = 26760, .dsu_slot = 0,
    .warmup = WARMUP_AUTO,  // (Long - every recorded pipeline ready before play - where the PC has the memory for it)
    .check_updates = true,
};

volatile bool g_app_unfocused;

bool settings_game_dynres(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("CTOAD_GAME_DYNRES");
        v = e && *e ? atoi(e) != 0 : g_settings.game_dynres;
    }
    return v;
}
// The console's network - the setting, or CTOAD_ONLINE=0 / 1 for one run (read once).
// Vanilla is off: nn::nifm says the network is unavailable, so the game's online features carry on offline
// (hle/nifm.c). bsd:u, bsd:s and sfdnsres are the socket and resolver services themselves and serve whatever the game asks
// them for, as on the console.
bool settings_online(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("CTOAD_ONLINE");
        v = e && *e ? atoi(e) != 0 : g_settings.online;
    }
    return v;
}
// Cut: the first k bytes of s, a character whole at the end and nothing after it (its UTF-8 sequence: a lead byte and
// its continuation bytes), k <= cap. Copies them to out (cap + 1 bytes) and returns k.
static size_t utf8_cut(const char *s, char *out, size_t cap) {
    size_t i = 0, cut = 0;
    while (s[i]) {
        unsigned char c = (unsigned char)s[i];
        // (each mask in parentheses: a leading byte's length from its high bits - 1, 2, 3 or 4 bytes)
        size_t len = (c & 0x80) == 0 ? 1 : (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : (c & 0xf8) == 0xf0 ? 4 : 1;
        size_t k = 1;
        for (; k < len; k++)
            if (((unsigned char)s[i + k] & 0xc0) != 0x80) break;  // (not UTF-8 there: its first byte alone)
        bool whole = k == len;  // (the string's end in the middle of a sequence: its bytes left out)
        len = whole ? len : 1;
        if (i + len > cap) break;
        i += len;
        if (whole) cut = i;
    }
    memcpy(out, s, cut);
    out[cut] = 0;
    return cut;
}
// The account nickname (services/acc.c): CTOAD_PLAYER_NAME, else the setting, else "Link" - the vanilla Switch's -
// cut to what a server is shown (the Switch's account nickname: 32 bytes of UTF-8, never a character split). Read once,
// as the game asks for it at boot: a change applies at the next start. Cut from the source: a snprintf
// into a buffer first leaves a longer name's character's first byte at its end.
static char g_player_name[33];
static bool g_player_name_read;  // (file scope: tests/settings_player_name_test.c starts over)
const char *settings_player_name(void) {
    if (!g_player_name_read) {
        g_player_name_read = true;
        const char *e = getenv("CTOAD_PLAYER_NAME");
        utf8_cut(e && *e ? e : g_settings.player_name[0] ? g_settings.player_name : "Link", g_player_name, sizeof g_player_name - 1);
    }
    return g_player_name;
}
static const char *const warmups[WARMUP_COUNT] = {"auto", "normal", "long"};

void settings_warmup_budget(unsigned *ms, unsigned *mb) {
    int ram_mb = SDL_GetSystemRAM();
    // (Until 2026-11-17 Auto was Long with 32 GB or more. Each pipeline prepared ahead keeps ~1 MB of NVIDIA driver memory: Long's 7,650 cost
    // ~6 GB more in RAM than Normal's ~1,700 - on a 16 GB PC that meant swapping, #75 / #61; 2026-11-16)
    // (Auto since 2026-11-17: 1 GB on every PC - the first-scene pipelines and the most recent ones. 120 FPS routes through
    // six kingdoms, this PC: Long 8,925 pipelines and 14.7 GB in RAM at the start, Normal 1,883 and 11.3 GB, 1 GB 304
    // and 10.8 GB - FPS, hitches in play and at arrivals the same; none at all: more hitches. #94: Long took 32 GB PCs
    // to 10 GB in RAM at the start.)
    if (g_settings.warmup == WARMUP_AUTO) {
        *ms = 15000;
        *mb = 1024;
        return;
    }
    int w = g_settings.warmup;
    (void)ram_mb;
    if (w == WARMUP_LONG) {  // (what the 120 FPS launcher used: 30 s, up to 12 GB - at most half of this PC's memory)
        *ms = 30000;
        *mb = ram_mb > 0 && ram_mb / 2 < 12288 ? (unsigned)(ram_mb / 2) : 12288;
    } else {
        *ms = 15000;
        *mb = 3072;
    }
}

static const char *const dlss_modes[DLSS_MODE_COUNT] = {"off", "dlaa", "quality", "balanced", "performance"};
static const char *const dlss_presets[DLSS_PRESET_COUNT] = {"default", "k", "l", "m"};
static const char *const temporal_backends[TEMPORAL_BACKEND_COUNT] = {"dlss", "fsr3", "fsr4", "xess", "fsr2"};
static const char *const fsr3_modes[DLSS_MODE_COUNT] = {"off", "native", "quality", "balanced", "performance"};
static const char *const window_modes[WINDOW_MODE_COUNT] = {"windowed", "borderless", "exclusive"};
static const char *const display_modes[DISPLAY_MODE_COUNT] = {"auto", "1080p", "1440p", "2160p"};

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static int named_option(const char *value, const char *const *options, int count) {
    for (int i = 0; i < count; i++) if (!strcmp(value, options[i])) return i;
    return 0;
}

static int g_aniso_start = -1;
int settings_aniso_at_start(void) {
    if (g_aniso_start < 0) {
        const char *e = getenv("CTOAD_ANISO");  // (tests: CTOAD_ANISO=0 / 2 / 4 / 8 / 16)
        g_aniso_start = e ? atoi(e) : g_settings.aniso;
        if (g_aniso_start != 2 && g_aniso_start != 4 && g_aniso_start != 8 && g_aniso_start != 16) g_aniso_start = 0;
    }
    return g_aniso_start;
}

// The languages of the menu and the game (Captain Toad: below). Codes as the Switch reports them.
const char *const g_language_codes[N_LANGUAGES] = {"auto", "ja", "en-US", "es", "fr", "de", "it", "nl", "ru", "ko",
                                                   "zh-CN", "zh-TW", "pt-BR", "en-GB", "fr-CA", "es-419"};
const char *const g_language_names[N_LANGUAGES] = {"Auto", "Japanese", "English", "Spanish", "French", "German",
                                                   "Italian", "Dutch", "Russian", "Korean", "Chinese (Simplified)",
                                                   "Chinese (Traditional)", "Portugu\xc3\xaas (Brasil)",
                                                   "English (UK)", "French (Canada)", "Spanish (Latin America)"};
// The game's own text languages, all of them and no other (owner 2026-12-10): its RomFS's LocalizedData folders. The
// game picks one from the system language it reads back (runtime/services/am.c), exactly as it does on the console
// (sead::RegionLanguageMgr: en-US, es-419, fr-CA the Americas' files; en-GB, es, fr... Europe's; ja Japan's).
const GameLanguage g_game_languages[N_GAME_LANGUAGES] = {
    {2, "English (US)"},               // USen
    {13, "English (UK)"},              // EUen
    {15, "Spanish (Latin America)"},   // USes
    {3, "Spanish (Spain)"},            // EUes
    {14, "French (Canada)"},           // USfr
    {4, "French (France)"},            // EUfr
    {5, "German"},                     // EUde
    {6, "Italian"},                    // EUit
    {7, "Dutch"},                      // EUnl
    {1, "Japanese"},                   // JPja
};
static bool game_has_language(const char *code) {
    for (int i = 0; i < N_GAME_LANGUAGES; i++)
        if (!strcmp(code, g_language_codes[g_game_languages[i].id])) return true;
    return false;
}

// LANG_AUTO: the host's own language (LANG=es_ES.UTF-8 -> es, es_MX -> es-419), en-US when it is none of the list's.
// Linux only: macOS / Windows apps get no locale variables from the system, so Auto is English there (pick one in
// settings).
const char *settings_host_language(void) {
#ifndef __linux__
    return "en-US";
#endif
    const char *e = getenv("LC_ALL");
    if (!e || !*e) e = getenv("LC_MESSAGES");
    if (!e || !*e) e = getenv("LANG");
    if (!e || !*e || !strcmp(e, "C") || !strcmp(e, "POSIX")) return "en-US";
    char l[8] = {0}, where[8] = {0};  // (the language, the country)
    size_t n = 0, k = 0;
    for (const char *p = e; *p && *p != '.' && *p != '@' && *p != '_' && n < sizeof l - 1; p++) l[n++] = *p;
    if (e[n] == '_')
        for (const char *p = e + n + 1; *p && *p != '.' && *p != '@' && k < sizeof where - 1; p++) where[k++] = *p;
    if (!strcmp(l, "es")) return !k || !strcmp(where, "ES") ? "es" : "es-419";
    if (!strcmp(l, "fr")) return !strcmp(where, "CA") ? "fr-CA" : "fr";
    if (!strcmp(l, "en"))
        return !strcmp(where, "GB") || !strcmp(where, "IE") || !strcmp(where, "AU") || !strcmp(where, "NZ") ? "en-GB" : "en-US";
    static const char *const same[] = {"ja", "ko", "ru", "nl", "de", "it"};
    for (size_t i = 0; i < sizeof same / sizeof *same; i++)
        if (!strcmp(l, same[i])) return same[i];
    if (!strcmp(l, "zh")) return where[0] == 'T' ? "zh-TW" : "zh-CN";
    if (!strcmp(l, "pt")) return "pt-BR";  // (not one of the game's: the menu's translation, i18n.mm)
    return "en-US";
}

const char *settings_language(void) {
    int i = g_settings.language;
    const char *c = i > LANG_AUTO && i < N_LANGUAGES ? g_language_codes[i] : settings_host_language();
    return game_has_language(c) ? c : "en-US";
}


static bool g_settings_loaded;  // (file scope: tests/settings_player_name_test.c starts over)
void settings_load(void) {
    if (g_settings_loaded) return;
    g_settings_loaded = true;
    FILE *f = fopen(SETTINGS_FILE, "r");
    if (!f && !getenv("CTOAD_SETTINGS")) f = fopen("larecomp.ini", "r");
    if (!f) return;
    char line[700];
    bool mouse_vertical_set = false;
    while (fgets(line, sizeof line, f)) {
        char key[64];
        char val[600];  // (a mod's folder can be long)
        if (sscanf(line, " %63[^= ] = %599[^\n]", key, val) < 2) continue;
        for (size_t n = strlen(val); n && (val[n - 1] == ' ' || val[n - 1] == '\r'); n--) val[n - 1] = 0;
        if (!strcmp(key, "fullscreen")) g_settings.window_mode = atoi(val) ? BORDERLESS : WINDOWED;
        else if (!strcmp(key, "window_mode")) g_settings.window_mode = named_option(val, window_modes, WINDOW_MODE_COUNT);
        else if (!strcmp(key, "display_resolution")) {
            g_settings.display_resolution = named_option(val, display_modes, DISPLAY_MODE_COUNT);
            if (!g_settings.display_w && settings_display_height(g_settings.display_resolution))  // (the old choices)
                g_settings.display_h = settings_display_height(g_settings.display_resolution),
                g_settings.display_w = g_settings.display_h * 16 / 9;
        }
        else if (!strcmp(key, "display_size")) {
            int w = 0, h = 0;
            if (sscanf(val, "%dx%d", &w, &h) == 2 && w >= 320 && h >= 200 && w <= 16384 && h <= 16384)
                g_settings.display_w = w, g_settings.display_h = h;
            else g_settings.display_w = g_settings.display_h = 0;
        }
        else if (!strcmp(key, "refresh_rate")) { int r = atoi(val); g_settings.refresh_rate = r >= 0 && r <= 1000 ? r : 0; }
        else if (!strcmp(key, "vsync")) {  // (before 2026-11-16: "on" was mailbox - now Fast - and "strict" FIFO - now On)
            static const char *const v[VSYNC_COUNT] = {"on", "off", "strict", "adaptive"};
            g_settings.vsync = VSYNC_OFF;
            for (int i = 0; i < VSYNC_COUNT; i++) if (!strcmp(val, v[i])) g_settings.vsync = i;
        }
        else if (!strcmp(key, "vsync_mode")) {
            static const char *const v[VSYNC_COUNT] = {"fast", "off", "on", "adaptive"};
            g_settings.vsync = VSYNC_OFF;
            for (int i = 0; i < VSYNC_COUNT; i++) if (!strcmp(val, v[i])) g_settings.vsync = i;
        }
        else if (!strcmp(key, "monitor")) { int m = atoi(val); g_settings.monitor = m >= 0 && m <= 64 ? m : 0; }
        else if (!strcmp(key, "volume")) g_settings.volume = (float)atof(val);
        else if (!strcmp(key, "reverb")) g_settings.reverb = atoi(val) != 0;
        else if (!strcmp(key, "audio_output"))
            g_settings.audio_output = !strcmp(val, "stereo") ? AUDIO_OUT_STEREO : !strcmp(val, "5.1") ? AUDIO_OUT_SURROUND : AUDIO_OUT_AUTO;
        else if (!strcmp(key, "show_fps")) g_settings.show_fps = atoi(val) != 0;
        else if (!strcmp(key, "adaptive_frame_rate")) g_settings.adaptive_fps = atoi(val) != 0;
        else if (!strcmp(key, "performance_overlay")) g_settings.performance_overlay = atoi(val) != 0;
        else if (!strcmp(key, "overlay_corner")) { int v = atoi(val); g_settings.overlay_corner = v >= 0 && v < OVERLAY_CORNER_COUNT ? v : 0; }
        else if (!strcmp(key, "overlay_size")) { int v = atoi(val); g_settings.overlay_size = v >= 0 && v <= 2 ? v : 1; }
        else if (!strcmp(key, "overlay_opacity")) { int v = atoi(val); g_settings.overlay_opacity = v < 0 ? 0 : v > 100 ? 100 : v; }
        else if (!strcmp(key, "overlay_gpu")) g_settings.overlay_gpu = atoi(val) != 0;
        else if (!strcmp(key, "overlay_cpu")) g_settings.overlay_cpu = atoi(val) != 0;
        else if (!strcmp(key, "overlay_ram")) g_settings.overlay_ram = atoi(val) != 0;
        else if (!strcmp(key, "overlay_graph")) g_settings.overlay_graph = atoi(val) != 0;
        else if (!strcmp(key, "overlay_hardware")) g_settings.overlay_hardware = atoi(val) != 0;
        else if (!strcmp(key, "overlay_render")) g_settings.overlay_render = atoi(val) != 0;
        else if (!strcmp(key, "vibration")) g_settings.rumble = atoi(val) != 0;
        else if (!strcmp(key, "vibration_strength")) { int v = atoi(val); g_settings.rumble_strength = v >= 25 && v <= 100 ? v : 100; }
        else if (!strcmp(key, "switch2")) { int v = atoi(val); g_settings.switch2 = v >= 0 && v <= 2 ? v : 0; }
        else if (!strcmp(key, "motion")) g_settings.motion = atoi(val) != 0;
        else if (!strcmp(key, "motion_invert_x")) g_settings.motion_invert_x = atoi(val) != 0;
        else if (!strcmp(key, "motion_invert_y")) g_settings.motion_invert_y = atoi(val) != 0;
        else if (!strcmp(key, "motion_gyro_bias")) {
            float b[3];
            if (sscanf(val, "%f %f %f", &b[0], &b[1], &b[2]) == 3 && fabsf(b[0]) < 0.1f && fabsf(b[1]) < 0.1f && fabsf(b[2]) < 0.1f)
                memcpy(g_settings.motion_gyro_bias, b, sizeof b);
        }
        else if (!strcmp(key, "motion_shake_pad")) { int v = atoi(val); g_settings.motion_shake_pad = v >= -1 && v < 64 ? v : -1; }
        else if (!strcmp(key, "dsu")) g_settings.dsu = atoi(val) != 0;
        else if (!strcmp(key, "dsu_host")) snprintf(g_settings.dsu_host, sizeof g_settings.dsu_host, "%s", *val ? val : "127.0.0.1");
        else if (!strcmp(key, "dsu_port")) { int v = atoi(val); g_settings.dsu_port = v > 0 && v < 65536 ? v : 26760; }
        else if (!strcmp(key, "dsu_slot")) { int v = atoi(val); g_settings.dsu_slot = v >= 0 && v < 4 ? v : 0; }
        else if (!strcmp(key, "motion_shake_key")) { int v = atoi(val); g_settings.motion_shake_key = v >= 0 && v < 1024 ? v : 0; }
        else if (!strcmp(key, "stick_deadzone")) {  // (before 0.4.11: one for both sticks. 0 and 10 were the defaults
            // written by older versions - 0 is what let the map pointer drift (#106) - so they become the new default)
            int v = atoi(val) < 0 ? 0 : atoi(val) > 50 ? 50 : atoi(val);
            if (v == 0 || v == 10) v = 5;
            g_settings.stick_deadzone_l = g_settings.stick_deadzone_r = v;
        }
        else if (!strcmp(key, "stick_deadzone_left")) g_settings.stick_deadzone_l = atoi(val) < 0 ? 0 : atoi(val) > 50 ? 50 : atoi(val);
        else if (!strcmp(key, "stick_deadzone_right")) g_settings.stick_deadzone_r = atoi(val) < 0 ? 0 : atoi(val) > 50 ? 50 : atoi(val);
        else if (!strcmp(key, "stick_range_left")) g_settings.stick_range_l = atoi(val) < 50 ? 50 : atoi(val) > 150 ? 150 : atoi(val);
        else if (!strcmp(key, "stick_range_right")) g_settings.stick_range_r = atoi(val) < 50 ? 50 : atoi(val) > 150 ? 150 : atoi(val);
        else if (!strcmp(key, "motion_gyro_sensitivity")) g_settings.motion_gyro_sens = atoi(val) < 25 ? 25 : atoi(val) > 400 ? 400 : atoi(val);
        else if (!strcmp(key, "down_pad")) { int v = atoi(val); g_settings.down_pad = v >= -1 && v < 64 ? v : -1; }
        else if (!strcmp(key, "down_key")) { int v = atoi(val); g_settings.down_key = v >= 0 && v < 1024 ? v : 0; }
        else if (!strcmp(key, "up_pad")) { int v = atoi(val); g_settings.up_pad = v >= -1 && v < 64 ? v : -1; }
        else if (!strcmp(key, "up_key")) { int v = atoi(val); g_settings.up_key = v >= 0 && v < 1024 ? v : 0; }
        else if (!strcmp(key, "spin_pad")) { int v = atoi(val); g_settings.spin_pad = v >= -1 && v < 64 ? v : -1; }
        else if (!strcmp(key, "spin_key")) { int v = atoi(val); g_settings.spin_key = v >= 0 && v < 1024 ? v : 0; }
        else if (!strcmp(key, "shot_pad")) { int v = atoi(val); g_settings.shot_pad = v >= -1 && v < 64 ? v : -1; }
        else if (!strcmp(key, "shot_key")) { int v = atoi(val); g_settings.shot_key = v >= 0 && v < 1024 ? v : 0; }
        else if (!strcmp(key, "amiibo")) g_settings.amiibo = atoi(val) < 0 ? 0 : atoi(val);
        else if (!strcmp(key, "mouse_smoothing")) g_settings.mouse_smoothing = atoi(val) < 0 ? 0 : atoi(val) > 90 ? 90 : atoi(val);
        else if (!strcmp(key, "motion_shake_threshold")) g_settings.motion_shake_threshold = atoi(val) < 0 ? 0 : atoi(val) > 20 ? 20 : atoi(val);
        else if (!strcmp(key, "resolution")) {
            int n = atoi(val);
            g_settings.res_mode = !strcmp(val, "dynamic") ? RES_DYNAMIC : !strcmp(val, "75%") ? RES_Q75 :
                                  !strcmp(val, "50%") ? RES_Q50 : !strcmp(val, "25%") ? RES_Q25 : !strcmp(val, "1440p") ? RES_1440 : !strcmp(val, "100%") ? RES_DISPLAY :
                                  (n >= 1 && n <= 4) ? n : n > 4 ? 4 : RES_MATCH;
        }
        else if (!strcmp(key, "upscaler")) g_settings.upscaler = !strcmp(val, "bilinear") ? UPSCALE_BILINEAR :
#ifndef __APPLE__
            !strcmp(val, "mitchell") ? UPSCALE_MITCHELL :
#endif
            UPSCALE_SHARP;  // (metalfx / fsr1: this OS's)
        else if (!strcmp(key, "antialias")) g_settings.antialias = !strcmp(val, "off") ? AA_OFF : !strcmp(val, "fxaa") ? AA_FXAA : AA_SMAA;
        else if (!strcmp(key, "dlss_mode")) g_settings.dlss_mode = named_option(val, dlss_modes, DLSS_MODE_COUNT);
        else if (!strcmp(key, "dlss_preset")) g_settings.dlss_preset = named_option(val, dlss_presets, DLSS_PRESET_COUNT);
        else if (!strcmp(key, "temporal_backend")) g_settings.temporal_backend = named_option(val, temporal_backends, TEMPORAL_BACKEND_COUNT);
        else if (!strcmp(key, "upscale_method")) g_settings.temporal_off = !strcmp(val, "off");
        else if (!strcmp(key, "frame_generation")) g_settings.frame_gen = atoi(val) ? FG_FSR : FG_OFF;  // (0.2.12 dev)
        else if (!strcmp(key, "frame_gen")) g_settings.frame_gen = !strcmp(val, "fsr") ? FG_FSR : !strcmp(val, "dlss") ? FG_DLSS : FG_OFF;
        else if (!strcmp(key, "hud_position")) g_settings.hud_edges = strcmp(val, "centered") != 0;
        else if (!strcmp(key, "low_latency")) { int v = atoi(val); g_settings.low_latency = v >= 0 && v <= 2 ? v : 0; }
        else if (!strcmp(key, "fsr3_mode")) g_settings.fsr3_mode = named_option(val, fsr3_modes, DLSS_MODE_COUNT);
        else if (!strcmp(key, "fsr4_mode")) g_settings.fsr4_mode = named_option(val, fsr3_modes, DLSS_MODE_COUNT);
        else if (!strcmp(key, "xess_mode")) g_settings.xess_mode = named_option(val, fsr3_modes, DLSS_MODE_COUNT);
        else if (!strcmp(key, "fsr4_cas")) g_settings.fsr4_cas = atoi(val) != 0;
        else if (!strcmp(key, "xess_cas")) g_settings.xess_cas = atoi(val) != 0;
        else if (!strcmp(key, "fsr4_sharpness") || !strcmp(key, "fsr4_cas_sharpness") ||
                 !strcmp(key, "xess_sharpness") || !strcmp(key, "xess_cas_sharpness")) {
            int n = atoi(val); n = n < 0 ? 0 : n > 100 ? 100 : n;
            if (!strcmp(key, "fsr4_sharpness")) g_settings.fsr4_sharpness = n;
            else if (!strcmp(key, "fsr4_cas_sharpness")) g_settings.fsr4_cas_sharpness = n;
            else if (!strcmp(key, "xess_sharpness")) g_settings.xess_sharpness = n;
            else g_settings.xess_cas_sharpness = n;
        }
        else if (!strcmp(key, "fsr3_cas")) g_settings.fsr3_cas = atoi(val) != 0;
        else if (!strcmp(key, "fsr3_sharpness") || !strcmp(key, "fsr3_cas_sharpness")) {
            int n = atoi(val); n = n < 0 ? 0 : n > 100 ? 100 : n;
            if (!strcmp(key, "fsr3_sharpness")) g_settings.fsr3_sharpness = n;
            else g_settings.fsr3_cas_sharpness = n;
        }
        else if (!strcmp(key, "dlss_cas")) g_settings.dlss_cas = atoi(val) != 0;
        else if (!strcmp(key, "dlss_sharpness")) {
            int n = atoi(val);
            g_settings.dlss_sharpness = n < 0 ? 0 : n > 100 ? 100 : n;
        }
        else if (!strcmp(key, "fsr1_sharpness")) {
            int n = atoi(val);
            g_settings.fsr1_sharpness = n < 0 ? 0 : n > 100 ? 100 : n;
        }
        else if (!strcmp(key, "dlss_rcas_sharpness")) {
            int n = atoi(val);
            g_settings.dlss_rcas_sharpness = n < 0 ? 0 : n > 100 ? 100 : n;
        }
        else if (!strcmp(key, "deband")) g_settings.deband = atoi(val) != 0;
        else if (!strcmp(key, "motion_blur")) g_settings.motion_blur = atoi(val) != 0;
        else if (!strcmp(key, "fov")) g_settings.fov = atoi(val) < 70 ? 70 : atoi(val) > 150 ? 150 : atoi(val);
        else if (!strcmp(key, "shadow_soft")) g_settings.shadow_soft = atoi(val) != 0;
        else if (!strcmp(key, "snapshot_full_rate")) g_settings.snapshot_full_rate = atoi(val) != 0;
        else if (!strcmp(key, "hud_quality")) g_settings.hud_quality = !strcmp(val, "high") || atoi(val) > 0;
        else if (!strcmp(key, "hud_sharpen")) {}  // (0.4.4 - 0.5.4: the sharpening HUD quality replaced; not carried over)
        else if (!strcmp(key, "aspect")) {
            g_settings.aspect = ASPECT_16_9;
            for (int i = 0; i < ASPECT_COUNT; i++) if (!strcmp(val, ASPECT_NAMES[i])) g_settings.aspect = i;
        }
        else if (!strcmp(key, "game_dynres")) g_settings.game_dynres = atoi(val) != 0;
        else if (!strcmp(key, "frame_interp")) {}  // (120 FPS interpolation: removed 2026-11-16 - it crashed; an old "1" is ignored)
        else if (!strcmp(key, "aniso")) {
            int n = atoi(val);
            g_settings.aniso = n == 2 || n == 4 || n == 8 || n == 16 ? n : ANISO_GAME;  // ("game")
        }
        else if (!strcmp(key, "shader_preload")) g_settings.shader_preload = atoi(val) != 0;
        else if (!strcmp(key, "shader_known_only")) g_settings.shader_known_only = atoi(val) != 0;
        else if (!strcmp(key, "shadow_quality")) g_settings.shadow_quality = atoi(val) < 0 ? 0 : atoi(val) > 2 ? 2 : atoi(val);
        else if (!strcmp(key, "bloom_quality"))  // (switch / high / off)
            g_settings.bloom_quality = !strcmp(val, "off") ? 2 : !strcmp(val, "high") || atoi(val) == 1 ? 1 : 0;
        else if (!strcmp(key, "ambient_occlusion"))  // (off / medium / high; 0.7.0's "on" was today's High)
            g_settings.ambient_occlusion = !strcmp(val, "medium") ? 1 : !strcmp(val, "high") || !strcmp(val, "on") ? 2 : 0;
        else if (!strcmp(key, "draw_distance")) g_settings.draw_distance = atoi(val) < 0 ? 0 : atoi(val) > 2 ? 2 : atoi(val);
        // (on / off; "auto" and the older 0 / 1 were the earlier defaults - now on, as the default is)
        else if (!strcmp(key, "early_fences")) g_settings.early_fences = strcmp(val, "off") != 0;
        else if (!strcmp(key, "record_thread")) g_settings.record_thread = !strcmp(val, "on") ? 1 : !strcmp(val, "off") ? 0 : -1;
        else if (!strcmp(key, "texture_detail")) g_settings.texture_detail = atoi(val) < 0 ? 0 : atoi(val) > 2 ? 2 : atoi(val);
        else if (!strcmp(key, "low_gpu_memory")) g_settings.low_gpu_memory = atoi(val) != 0;
        else if (!strcmp(key, "gpu")) snprintf(g_settings.gpu, sizeof g_settings.gpu, "%s", strcmp(val, "auto") ? val : "");
        // (the nickname as typed: spaces inside it stay, only the line's ending was trimmed. 32 bytes at most - a
        // character cut there is dropped where it is used, settings_player_name)
        else if (!strcmp(key, "player_name")) snprintf(g_settings.player_name, sizeof g_settings.player_name, "%s", val);
        else if (!strcmp(key, "hdr")) g_settings.hdr = atoi(val) != 0;
        else if (!strcmp(key, "hdr_peak")) g_settings.hdr_peak = clampi(atoi(val), 400, 10000);
        else if (!strcmp(key, "hdr_game_white")) g_settings.hdr_game_white = clampi(atoi(val), 80, 500);
        else if (!strcmp(key, "hdr_ui_white")) g_settings.hdr_ui_white = clampi(atoi(val), 80, 500);
        else if (!strcmp(key, "hdr_calibrated")) g_settings.hdr_calibrated = atoi(val) != 0;
        else if (!strcmp(key, "hdr_eotf22")) g_settings.hdr_eotf22 = atoi(val) != 0;
        else if (!strcmp(key, "hdr_tonemap")) g_settings.hdr_tonemap = !strcmp(val, "vanilla") ? 0 : 1;
        else if (!strcmp(key, "grade_exposure")) g_settings.grade_exposure = clampi(atoi(val), 0, 200);
        else if (!strcmp(key, "grade_highlights")) g_settings.grade_highlights = clampi(atoi(val), 0, 100);
        else if (!strcmp(key, "grade_shadows")) g_settings.grade_shadows = clampi(atoi(val), 0, 100);
        else if (!strcmp(key, "grade_contrast")) g_settings.grade_contrast = clampi(atoi(val), 0, 100);
        else if (!strcmp(key, "grade_saturation")) g_settings.grade_saturation = clampi(atoi(val), 0, 100);
        else if (!strcmp(key, "grade_highlight_saturation")) g_settings.grade_highlight_sat = clampi(atoi(val), 0, 100);
        else if (!strcmp(key, "grade_blowout")) g_settings.grade_blowout = clampi(atoi(val), 0, 100);
        else if (!strcmp(key, "grade_flare")) g_settings.grade_flare = clampi(atoi(val), 0, 100);
        else if (!strcmp(key, "grade_bloom")) g_settings.grade_bloom = clampi(atoi(val), 0, 100);
        else if (!strcmp(key, "memory"))
            g_settings.memory = !strcmp(val, "normal") ? MEMORY_NORMAL : !strcmp(val, "low") ? MEMORY_LOW : MEMORY_AUTO;
        else if (!strcmp(key, "shader_wait")) g_settings.shader_wait = atoi(val) != 0;
        else if (!strcmp(key, "fast_arrival")) g_settings.fast_arrival = atoi(val) != 0;
        else if (!strcmp(key, "arrival_mip_views")) g_settings.arrival_mip_views = atoi(val) != 0;
        else if (!strcmp(key, "arrival_barriers")) g_settings.arrival_barriers = atoi(val) != 0;
        else if (!strcmp(key, "arrival_precreate")) g_settings.arrival_precreate = atoi(val) != 0;
        else if (!strcmp(key, "arrival_submit")) g_settings.arrival_submit = atoi(val) != 0;
        else if (!strcmp(key, "frame_rate")) {  // (frames per second; another number: the nearest offered)
            int want = atoi(val), best = FPS_60;
            if (!strcmp(val, "display")) want = -1, best = FPS_AUTO;
            for (int i = 0; i < FPS_AUTO && want >= 0; i++)
                if (settings_fps_hz(i) <= 120 && abs(settings_fps_hz(i) - want) < abs(settings_fps_hz(best) - want)) best = i;
            g_settings.frame_rate = best;
        }
        else if (!strcmp(key, "warmup")) g_settings.warmup = named_option(val, warmups, WARMUP_COUNT);
        else if (!strcmp(key, "mute_unfocused")) g_settings.mute_unfocused = atoi(val) != 0;
        else if (!strcmp(key, "discord_presence")) g_settings.discord_presence = atoi(val) != 0;
        else if (!strcmp(key, "online")) g_settings.online = atoi(val) != 0;
        else if (!strcmp(key, "check_updates")) g_settings.check_updates = atoi(val) != 0;
        else if (!strcmp(key, "mouse_menus")) g_settings.mouse_menus = atoi(val) != 0;
        else if (!strcmp(key, "adaptive_triggers")) g_settings.adaptive_triggers = atoi(val) != 0;
        else if (!strcmp(key, "controller_speaker")) g_settings.pad_speaker = atoi(val) != 0;
        else if (!strcmp(key, "controller_speaker_volume")) { int v = atoi(val); g_settings.pad_speaker_volume = v >= 0 && v <= 100 ? v : 60; }
        else if (!strcmp(key, "touchpad_cursor")) g_settings.touchpad_cursor = atoi(val) != 0;
        else if (!strcmp(key, "cursor_aim")) { int v = atoi(val); g_settings.cursor_aim = v >= 0 && v <= 2 ? v : 0; }
        else if (!strcmp(key, "mouse_sensitivity")) {
            g_settings.mouse_sensitivity = atoi(val) < 25 ? 25 : atoi(val) > 400 ? 400 : atoi(val);
            if (!mouse_vertical_set) g_settings.mouse_sensitivity_y = g_settings.mouse_sensitivity;
        }
        else if (!strcmp(key, "mouse_sensitivity_y")) {
            g_settings.mouse_sensitivity_y = atoi(val) < 25 ? 25 : atoi(val) > 400 ? 400 : atoi(val);
            mouse_vertical_set = true;
        }
        else if (!strcmp(key, "p2_cursor_aim")) { int v = atoi(val); g_settings.p2_cursor_aim = v >= 0 && v <= 2 ? v : 0; }
        else if (!strcmp(key, "p2_camera_invert_x")) g_settings.p2_camera_invert_x = atoi(val) != 0;
        else if (!strcmp(key, "p2_camera_invert_y")) g_settings.p2_camera_invert_y = atoi(val) != 0;
        else if (!strcmp(key, "p2_motion_invert_x")) g_settings.p2_motion_invert_x = atoi(val) != 0;
        else if (!strcmp(key, "p2_motion_invert_y")) g_settings.p2_motion_invert_y = atoi(val) != 0;
        else if (!strcmp(key, "p2_motion_gyro_sensitivity")) { int v = atoi(val); g_settings.p2_motion_gyro_sens = v < 25 ? 25 : v > 400 ? 400 : v; }
        else if (!strcmp(key, "p2_vibration")) g_settings.p2_rumble = atoi(val) != 0;
        else if (!strcmp(key, "p2_vibration_strength")) { int v = atoi(val); g_settings.p2_rumble_strength = v >= 25 && v <= 100 ? v : 100; }
        else if (!strcmp(key, "p2_device")) snprintf(g_settings.p2_device, sizeof g_settings.p2_device, "%s", *val ? val : "auto");
        else if (!strcmp(key, "camera_invert_x")) g_settings.camera_invert_x = atoi(val) != 0;
        else if (!strcmp(key, "camera_invert_y")) g_settings.camera_invert_y = atoi(val) != 0;
        else if (!strcmp(key, "camera_invert_first_y")) g_settings.camera_invert_first_y = atoi(val) != 0;
        else if (!strcmp(key, "camera_invert_set")) g_settings.camera_invert_set = atoi(val) != 0;
        else if (!strcmp(key, "mouse_invert_x")) g_settings.mouse_invert_x = atoi(val) != 0;
        else if (!strcmp(key, "mouse_invert_y")) g_settings.mouse_invert_y = atoi(val) != 0;
        else if (!strcmp(key, "button_icons"))  // (not "button_prompts": Captain Toad saved "switch" there, forced, before it could be chosen)
            g_settings.prompts = !strcmp(val, "keyboard") ? PROMPTS_KEYBOARD :  // ("controller", the old choice: Auto)
                                 !strcmp(val, "switch") ? PROMPTS_SWITCH : !strcmp(val, "xbox") ? PROMPTS_XBOX :
                                 !strcmp(val, "playstation") ? PROMPTS_PLAYSTATION : PROMPTS_AUTO;
        else if (!strcmp(key, "touch_screen"))
            g_settings.touch_screen = !strcmp(val, "touch") ? 1 : !strcmp(val, "mouse") ? 2 : 0;
        else if (!strcmp(key, "language")) {  // ("auto" or one of the game's languages' codes; anything else: auto)
            g_settings.language = LANG_AUTO;
            for (int i = 1; i < N_LANGUAGES; i++)
                if (!strcmp(val, g_language_codes[i]) && game_has_language(val)) g_settings.language = i;
        }
        else if (!strcmp(key, "menu_language"))
        {
            g_settings.menu_language = MENU_LANG_AUTO;
            const char *code = !strcmp(val, "en") ? "en-US" : val;  // (the earlier values: "en", "ko")
            for (int i = 1; i < N_LANGUAGES; i++)
                if (!strcmp(code, g_language_codes[i])) g_settings.menu_language = i;
        }
        else bind_settings_load(key, val);  // bind_pad_* / bind_key_*: runtime/hle/bindings.c (others: ignored)
    }
    fclose(f);
    if (g_settings.volume < 0) g_settings.volume = 0;
    if (g_settings.volume > 2) g_settings.volume = 2;
    settings_aniso_at_start();  // (latched now: the menu's changes apply at the next start)
    LOG("[settings] loaded %s\n", SETTINGS_FILE);
}

void settings_save(void) {
    FILE *f = fopen(SETTINGS_FILE, "w");
    if (!f) { LOG("[settings] cannot write %s\n", SETTINGS_FILE); return; }
    fprintf(f, "# CaptainRecomp settings (edited from the in-game menu: F1, Esc, or the controller's Create + Options / View + Menu)\n");
    fprintf(f, "window_mode = %s\n", window_modes[g_settings.window_mode]);
    fprintf(f, "display_resolution = %s\n", display_modes[g_settings.display_resolution]);
    if (g_settings.display_w) fprintf(f, "display_size = %dx%d\n", g_settings.display_w, g_settings.display_h);
    else fprintf(f, "display_size = auto\n");
    fprintf(f, "refresh_rate = %d\n", g_settings.refresh_rate);
    {
        static const char *const v[VSYNC_COUNT] = {"fast", "off", "on", "adaptive"};
        fprintf(f, "vsync_mode = %s\n", v[g_settings.vsync >= 0 && g_settings.vsync < VSYNC_COUNT ? g_settings.vsync : VSYNC_OFF]);
    }
    fprintf(f, "monitor = %d\n", g_settings.monitor);
    fprintf(f, "volume = %.2f\n", g_settings.volume);
    fprintf(f, "reverb = %d\n", g_settings.reverb);
    fprintf(f, "audio_output = %s\n", g_settings.audio_output == AUDIO_OUT_STEREO ? "stereo" :
                                      g_settings.audio_output == AUDIO_OUT_SURROUND ? "5.1" : "auto");
    fprintf(f, "show_fps = %d\n", g_settings.show_fps);
    fprintf(f, "adaptive_frame_rate = %d\n", g_settings.adaptive_fps);
    fprintf(f, "performance_overlay = %d\n", g_settings.performance_overlay);
    fprintf(f, "overlay_corner = %d\noverlay_size = %d\noverlay_opacity = %d\n", g_settings.overlay_corner,
            g_settings.overlay_size, g_settings.overlay_opacity);
    fprintf(f, "overlay_gpu = %d\noverlay_cpu = %d\noverlay_ram = %d\noverlay_graph = %d\n", g_settings.overlay_gpu,
            g_settings.overlay_cpu, g_settings.overlay_ram, g_settings.overlay_graph);
    fprintf(f, "overlay_hardware = %d\noverlay_render = %d\n", g_settings.overlay_hardware, g_settings.overlay_render);
    fprintf(f, "vibration = %d\n", g_settings.rumble);
    fprintf(f, "vibration_strength = %d\n", g_settings.rumble_strength);
    fprintf(f, "switch2 = %d\n", g_settings.switch2);
    fprintf(f, "motion = %d\n", g_settings.motion);
    fprintf(f, "motion_invert_x = %d\n", g_settings.motion_invert_x);
    fprintf(f, "motion_invert_y = %d\n", g_settings.motion_invert_y);
    fprintf(f, "motion_gyro_bias = %.5f %.5f %.5f\n", g_settings.motion_gyro_bias[0], g_settings.motion_gyro_bias[1],
            g_settings.motion_gyro_bias[2]);
    fprintf(f, "motion_shake_pad = %d\n", g_settings.motion_shake_pad);
    fprintf(f, "motion_shake_key = %d\n", g_settings.motion_shake_key);
    fprintf(f, "dsu = %d\ndsu_host = %s\ndsu_port = %d\ndsu_slot = %d\n", g_settings.dsu, g_settings.dsu_host, g_settings.dsu_port,
            g_settings.dsu_slot);
    fprintf(f, "spin_pad = %d\nspin_key = %d\nshot_pad = %d\nshot_key = %d\n", g_settings.spin_pad, g_settings.spin_key,
            g_settings.shot_pad, g_settings.shot_key);
    fprintf(f, "up_pad = %d\nup_key = %d\n", g_settings.up_pad, g_settings.up_key);
    fprintf(f, "down_pad = %d\ndown_key = %d\n", g_settings.down_pad, g_settings.down_key);
    fprintf(f, "mouse_smoothing = %d\n", g_settings.mouse_smoothing);
    fprintf(f, "amiibo = %d\n", g_settings.amiibo);
    fprintf(f, "motion_blur = %d\n", g_settings.motion_blur);
    fprintf(f, "snapshot_full_rate = %d\n", g_settings.snapshot_full_rate);
    fprintf(f, "fov = %d\n", g_settings.fov);
    fprintf(f, "shadow_soft = %d\n", g_settings.shadow_soft);
    fprintf(f, "stick_deadzone_left = %d\n", g_settings.stick_deadzone_l);
    fprintf(f, "stick_deadzone_right = %d\n", g_settings.stick_deadzone_r);
    fprintf(f, "stick_range_left = %d\n", g_settings.stick_range_l);
    fprintf(f, "stick_range_right = %d\n", g_settings.stick_range_r);
    fprintf(f, "motion_gyro_sensitivity = %d\n", g_settings.motion_gyro_sens);
    fprintf(f, "motion_shake_threshold = %d\n", g_settings.motion_shake_threshold);
    fprintf(f, "upscaler = %s\n", g_settings.upscaler == UPSCALE_METALFX ? "metalfx" : g_settings.upscaler == UPSCALE_FSR1 ? "fsr1" :
            g_settings.upscaler == UPSCALE_MITCHELL ? "mitchell" : "bilinear");
    fprintf(f, "antialias = %s\n", g_settings.antialias == AA_SMAA ? "smaa" : g_settings.antialias == AA_FXAA ? "fxaa" : "off");
    fprintf(f, "dlss_mode = %s\n", dlss_modes[g_settings.dlss_mode]);
    fprintf(f, "dlss_preset = %s\n", dlss_presets[g_settings.dlss_preset]);
    fprintf(f, "upscale_method = %s\n", g_settings.temporal_off ? "off" : temporal_backends[g_settings.temporal_backend]);
    fprintf(f, "frame_gen = %s\n", g_settings.frame_gen == FG_FSR ? "fsr" : g_settings.frame_gen == FG_DLSS ? "dlss" : "off");
    fprintf(f, "low_latency = %d\n", g_settings.low_latency);
    fprintf(f, "hud_position = %s\n", g_settings.hud_edges ? "edges" : "centered");
    fprintf(f, "temporal_backend = %s\n", temporal_backends[g_settings.temporal_backend]);
    fprintf(f, "fsr3_mode = %s\n", fsr3_modes[g_settings.fsr3_mode]);
    fprintf(f, "fsr3_sharpness = %d\n", g_settings.fsr3_sharpness);
    fprintf(f, "fsr3_cas = %d\n", g_settings.fsr3_cas);
    fprintf(f, "fsr3_cas_sharpness = %d\n", g_settings.fsr3_cas_sharpness);
    fprintf(f, "fsr4_mode = %s\nfsr4_sharpness = %d\nfsr4_cas = %d\nfsr4_cas_sharpness = %d\n",
        fsr3_modes[g_settings.fsr4_mode], g_settings.fsr4_sharpness, g_settings.fsr4_cas, g_settings.fsr4_cas_sharpness);
    fprintf(f, "xess_mode = %s\nxess_sharpness = %d\nxess_cas = %d\nxess_cas_sharpness = %d\n",
        fsr3_modes[g_settings.xess_mode], g_settings.xess_sharpness, g_settings.xess_cas, g_settings.xess_cas_sharpness);
    fprintf(f, "dlss_cas = %d\n", g_settings.dlss_cas);
    fprintf(f, "dlss_sharpness = %d\n", g_settings.dlss_sharpness);
    fprintf(f, "dlss_rcas_sharpness = %d\n", g_settings.dlss_rcas_sharpness);
    fprintf(f, "fsr1_sharpness = %d\n", g_settings.fsr1_sharpness);
    fprintf(f, "deband = %d\n", g_settings.deband);
    fprintf(f, "hud_quality = %s\n", g_settings.hud_quality ? "high" : "switch");
    fprintf(f, "aspect = %s\n", ASPECT_NAMES[g_settings.aspect >= 0 && g_settings.aspect < ASPECT_COUNT ? g_settings.aspect : 0]);
    fprintf(f, "game_dynres = %d\n", g_settings.game_dynres);
    if (g_settings.aniso) fprintf(f, "aniso = %d\n", g_settings.aniso);
    else fprintf(f, "aniso = game\n");
    if (g_settings.frame_rate == FPS_AUTO) fprintf(f, "frame_rate = display\n");
    else fprintf(f, "frame_rate = %d\n", settings_fps_hz(g_settings.frame_rate));
    fprintf(f, "shader_preload = %d\n", g_settings.shader_preload);
    fprintf(f, "shader_known_only = %d\n", g_settings.shader_known_only);
    fprintf(f, "shadow_quality = %d\n", g_settings.shadow_quality);
    fprintf(f, "bloom_quality = %s\n", g_settings.bloom_quality == 2 ? "off" : g_settings.bloom_quality ? "high" : "switch");
    fprintf(f, "ambient_occlusion = %s\n", g_settings.ambient_occlusion == 2 ? "high" : g_settings.ambient_occlusion ? "medium" : "off");
    fprintf(f, "draw_distance = %d\n", g_settings.draw_distance);
    fprintf(f, "texture_detail = %d\n", g_settings.texture_detail);
    fprintf(f, "early_fences = %s\n", g_settings.early_fences ? "on" : "off");
    fprintf(f, "record_thread = %s\n", g_settings.record_thread > 0 ? "on" : g_settings.record_thread == 0 ? "off" : "auto");
    fprintf(f, "memory = %s\n", g_settings.memory == MEMORY_NORMAL ? "normal" : g_settings.memory == MEMORY_LOW ? "low" : "auto");
    fprintf(f, "low_gpu_memory = %d\n", g_settings.low_gpu_memory);
    fprintf(f, "gpu = %s\n", g_settings.gpu[0] ? g_settings.gpu : "auto");
    fprintf(f, "player_name = %s\n", g_settings.player_name);
    fprintf(f, "hdr = %d\n", g_settings.hdr);
    fprintf(f, "hdr_peak = %d\n", g_settings.hdr_peak);
    fprintf(f, "hdr_game_white = %d\n", g_settings.hdr_game_white);
    fprintf(f, "hdr_ui_white = %d\n", g_settings.hdr_ui_white);
    fprintf(f, "hdr_calibrated = %d\n", g_settings.hdr_calibrated);
    fprintf(f, "hdr_eotf22 = %d\n", g_settings.hdr_eotf22);
    fprintf(f, "hdr_tonemap = %s\n", g_settings.hdr_tonemap ? "hdr" : "vanilla");
    fprintf(f, "grade_exposure = %d\n", g_settings.grade_exposure);
    fprintf(f, "grade_highlights = %d\n", g_settings.grade_highlights);
    fprintf(f, "grade_shadows = %d\n", g_settings.grade_shadows);
    fprintf(f, "grade_contrast = %d\n", g_settings.grade_contrast);
    fprintf(f, "grade_saturation = %d\n", g_settings.grade_saturation);
    fprintf(f, "grade_highlight_saturation = %d\n", g_settings.grade_highlight_sat);
    fprintf(f, "grade_blowout = %d\n", g_settings.grade_blowout);
    fprintf(f, "grade_flare = %d\n", g_settings.grade_flare);
    fprintf(f, "grade_bloom = %d\n", g_settings.grade_bloom);
    fprintf(f, "shader_wait = %d\n", g_settings.shader_wait);
    fprintf(f, "fast_arrival = %d\n", g_settings.fast_arrival);
    fprintf(f, "arrival_mip_views = %d\n", g_settings.arrival_mip_views);
    fprintf(f, "arrival_barriers = %d\n", g_settings.arrival_barriers);
    fprintf(f, "arrival_precreate = %d\n", g_settings.arrival_precreate);
    fprintf(f, "arrival_submit = %d\n", g_settings.arrival_submit);
    fprintf(f, "warmup = %s\n", warmups[g_settings.warmup >= 0 && g_settings.warmup < WARMUP_COUNT ? g_settings.warmup : 0]);
    fprintf(f, "mute_unfocused = %d\n", g_settings.mute_unfocused);
    fprintf(f, "discord_presence = %d\n", g_settings.discord_presence);
    fprintf(f, "online = %d\n", g_settings.online);
    fprintf(f, "check_updates = %d\n", g_settings.check_updates);
    fprintf(f, "mouse_menus = %d\n", g_settings.mouse_menus);
    fprintf(f, "adaptive_triggers = %d\n", g_settings.adaptive_triggers);
    fprintf(f, "controller_speaker = %d\n", g_settings.pad_speaker);
    fprintf(f, "controller_speaker_volume = %d\n", g_settings.pad_speaker_volume);
    fprintf(f, "touchpad_cursor = %d\n", g_settings.touchpad_cursor);
    fprintf(f, "cursor_aim = %d\n", g_settings.cursor_aim);
    fprintf(f, "mouse_sensitivity = %d\n", g_settings.mouse_sensitivity);
    fprintf(f, "mouse_sensitivity_y = %d\n", g_settings.mouse_sensitivity_y);
    fprintf(f, "p2_cursor_aim = %d\n", g_settings.p2_cursor_aim);
    fprintf(f, "p2_camera_invert_x = %d\n", g_settings.p2_camera_invert_x);
    fprintf(f, "p2_camera_invert_y = %d\n", g_settings.p2_camera_invert_y);
    fprintf(f, "p2_motion_invert_x = %d\n", g_settings.p2_motion_invert_x);
    fprintf(f, "p2_motion_invert_y = %d\n", g_settings.p2_motion_invert_y);
    fprintf(f, "p2_motion_gyro_sensitivity = %d\n", g_settings.p2_motion_gyro_sens);
    fprintf(f, "p2_vibration = %d\n", g_settings.p2_rumble);
    fprintf(f, "p2_vibration_strength = %d\n", g_settings.p2_rumble_strength);
    fprintf(f, "p2_device = %s\n", g_settings.p2_device);
    if (g_settings.camera_invert_set) {  // (else still the save's)
        fprintf(f, "camera_invert_x = %d\n", g_settings.camera_invert_x);
        fprintf(f, "camera_invert_y = %d\n", g_settings.camera_invert_y);
        fprintf(f, "camera_invert_first_y = %d\n", g_settings.camera_invert_first_y);
        fprintf(f, "camera_invert_set = 1\n");
    }
    fprintf(f, "mouse_invert_x = %d\n", g_settings.mouse_invert_x);
    fprintf(f, "mouse_invert_y = %d\n", g_settings.mouse_invert_y);
    fprintf(f, "button_icons = %s\n", g_settings.prompts == PROMPTS_KEYBOARD ? "keyboard" :
                                        g_settings.prompts == PROMPTS_SWITCH ? "switch" :
                                        g_settings.prompts == PROMPTS_XBOX ? "xbox" :
                                        g_settings.prompts == PROMPTS_PLAYSTATION ? "playstation" : "auto");
    fprintf(f, "touch_screen = %s\n", g_settings.touch_screen == 1 ? "touch" : g_settings.touch_screen == 2 ? "mouse" : "auto");
    if (g_settings.res_mode == RES_DYNAMIC) fprintf(f, "resolution = dynamic\n");
    else if (g_settings.res_mode == RES_Q75) fprintf(f, "resolution = 75%%\n");
    else if (g_settings.res_mode == RES_Q25) fprintf(f, "resolution = 25%%\n");
    else if (g_settings.res_mode == RES_Q50) fprintf(f, "resolution = 50%%\n");
    else if (g_settings.res_mode == RES_1440) fprintf(f, "resolution = 1440p\n");
    else if (g_settings.res_mode == RES_DISPLAY) fprintf(f, "resolution = 100%%\n");
    else if (g_settings.res_mode >= 1 && g_settings.res_mode <= 8) fprintf(f, "resolution = %dx\n", g_settings.res_mode);
    else fprintf(f, "resolution = match\n");
    fprintf(f, "language = %s\n", g_language_codes[g_settings.language > LANG_AUTO && g_settings.language < N_LANGUAGES
                                                     ? g_settings.language : LANG_AUTO]);
    fprintf(f, "menu_language = %s\n", g_settings.menu_language > 0 && g_settings.menu_language < N_LANGUAGES ? g_language_codes[g_settings.menu_language] : "auto");
    bind_settings_save(f);
    fclose(f);
}

// Low memory: chosen, or Auto on a PC with less than 12 GB of RAM (an 8 GB laptop - its integrated GPU's memory is that
// RAM too). CTOAD_LOW_MEMORY=1 / 0 decides for tests.
bool settings_low_memory(void) {
    const char *e = getenv("CTOAD_LOW_MEMORY");
    if (e && *e) return atoi(e) != 0;
    if (g_settings.memory != MEMORY_AUTO) return g_settings.memory == MEMORY_LOW;
    static int low = -1;
    if (low < 0) {
        extern uint64_t plat_total_ram(void);
        uint64_t ram = plat_total_ram();
        low = ram && ram < (12ull << 30);
        LOG("[settings] %llu MB of RAM: %s memory use\n", (unsigned long long)(ram >> 20), low ? "low" : "normal");
    }
    return low;
}

volatile int g_display_hz;
// Match display (FPS_AUTO): the highest rate up to 120 the display's refresh is a whole multiple of - every frame on
// screen equally long, at a rate PCs hold (144 Hz -> 72, 240 -> 120, 180 -> 90, 120 -> 120, 60 -> 60); none: the
// refresh itself when it is one of the rates (165), else 60. Measured 2026-11-16, RTX 4090, 144 Hz, borderless: 60 FPS
// alternates 2 and 3 refreshes (p99 19 ms); 72: 2 refreshes each (p99 16 ms, 0-2 held per 10 s); 144: busy stretches
// at ~113 FPS (235 held per 10 s).
int settings_fps_hz(int frame_rate) {
    static const int hz[FPS_AUTO] = {60, 90, 120, 72, 100, 144, 165, 180, 240, 80};
    if (frame_rate == FPS_AUTO) {
        int d = g_display_hz, best = 0;
        for (int i = 0; i < FPS_AUTO; i++)
            if (d > 0 && hz[i] <= 120 && d % hz[i] == 0 && hz[i] > best) best = hz[i];
        for (int i = 0; !best && i < FPS_AUTO; i++) if (hz[i] == d) best = d;
        return best ? best : 60;
    }
    return frame_rate >= 0 && frame_rate < FPS_AUTO ? hz[frame_rate] : 60;
}
// (a fixed shape within 3% of the window's is the window's: 21:9 is 64:27 = 2.37, a 3840 x 1600 screen 2.40 - 3793 wide with
// bars at the sides)
double settings_aspect_shape(double dw, double dh) {
    int a = g_settings.aspect >= 0 && g_settings.aspect < ASPECT_COUNT ? g_settings.aspect : ASPECT_16_9;
    double win = dw > 0 && dh > 0 ? (dw / dh) / (16.0 / 9.0) : 1.0;
    double k = a == ASPECT_FILL || fabs(ASPECT_K[a] / win - 1.0) < 0.03 ? win : ASPECT_K[a];
    return fabs(k - 1.0) > 0.005 ? k : 1.0;
}
int settings_game_hz(void) { return settings_fps_hz(g_settings.frame_rate); }

// "Restore defaults" (#173; the configuration program): every setting back to the first-start one,
// with the picture and the timing as the Switch's - only the window stays fullscreen at the display's resolution (the
// first-start window already is). The two first-start extras the Switch doesn't have go off here: smooth gradients
// (deband) and the early frame hand-off (early_fences). The shader warm-up
// stays: it only prepares shaders before play, which the Switch's precompiled ones never need. Kept, as the player's own
// and not the picture's: the controls (and the bindings, a file section of their own), the languages, the chosen
// graphics card and display, the volume, update checks and Discord. The old file is kept beside it as
// settings.backup-<date>.ini (the reset undone by renaming it back).
static Settings g_first_start;
__attribute__((constructor)) static void keep_first_start(void) { g_first_start = g_settings; }

// "Restore control defaults" (Controls page): the controller, motion, stick and mouse settings back to the first-start
// ones - what Restore defaults keeps as the player's own. Not the button bindings (their table has its own resets), the
// languages or anything else.
void settings_restore_controls(void) {
    const Settings *d = &g_first_start;
#define DEF(f) g_settings.f = d->f
    DEF(motion); DEF(adaptive_triggers); DEF(pad_speaker); DEF(pad_speaker_volume); DEF(touchpad_cursor); DEF(cursor_aim); DEF(motion_invert_x); DEF(motion_invert_y); DEF(motion_gyro_sens); DEF(motion_shake_threshold);
    DEF(dsu); DEF(rumble); DEF(rumble_strength); DEF(switch2);
    DEF(stick_deadzone_l); DEF(stick_deadzone_r); DEF(stick_range_l); DEF(stick_range_r);
    DEF(amiibo);
    DEF(mouse_menus); DEF(mouse_sensitivity); DEF(mouse_sensitivity_y); DEF(mouse_smoothing);
    memcpy(g_settings.p2_device, d->p2_device, sizeof d->p2_device);
    DEF(p2_cursor_aim); DEF(p2_camera_invert_x); DEF(p2_camera_invert_y); DEF(p2_motion_invert_x); DEF(p2_motion_invert_y);
    DEF(p2_motion_gyro_sens); DEF(p2_rumble); DEF(p2_rumble_strength);
    DEF(camera_invert_x); DEF(camera_invert_y); DEF(camera_invert_first_y); g_settings.camera_invert_set = true;
    DEF(mouse_invert_x); DEF(mouse_invert_y); DEF(prompts); DEF(touch_screen);
#undef DEF
    settings_save();
    LOG("[settings] restored the control defaults\n");
}

bool settings_restore_switch(char *backup, size_t backup_size) {
    if (backup && backup_size) backup[0] = 0;
    const char *file = SETTINGS_FILE;
    FILE *in = fopen(file, "rb");
    if (in) {  // (the copy first: no reset without its backup)
        char name[600];
        const char *slash = strrchr(file, '/'), *bs = strrchr(file, 92);  // (92: a backslash)
        if (bs && (!slash || bs > slash)) slash = bs;
        time_t now = time(NULL);
        struct tm tm;
#ifdef _WIN32
        localtime_s(&tm, &now);
#else
        localtime_r(&now, &tm);
#endif
        snprintf(name, sizeof name, "%.*ssettings.backup-%04d%02d%02d-%02d%02d%02d.ini", slash ? (int)(slash - file + 1) : 0, file,
                 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
        FILE *out = fopen(name, "wb");
        bool ok = out != NULL;
        char buf[8192];
        size_t n;
        while (ok && (n = fread(buf, 1, sizeof buf, in)) > 0) ok = fwrite(buf, 1, n, out) == n;
        fclose(in);
        if (out && fclose(out) != 0) ok = false;
        if (!ok) { LOG("[settings] restore defaults: the backup %s could not be written; nothing changed\n", name); return false; }
        if (backup && backup_size) snprintf(backup, backup_size, "%s", name);
    }
    Settings keep = g_settings;
    g_settings = g_first_start;
    g_settings.deband = false;
    g_settings.early_fences = 0;
    // the player's own
#define KEEP(f) g_settings.f = keep.f
    KEEP(motion); KEEP(adaptive_triggers); KEEP(pad_speaker); KEEP(pad_speaker_volume); KEEP(touchpad_cursor); KEEP(cursor_aim); KEEP(motion_shake_pad); KEEP(motion_invert_x); KEEP(motion_invert_y); KEEP(motion_shake_key);
    memcpy(g_settings.motion_gyro_bias, keep.motion_gyro_bias, sizeof keep.motion_gyro_bias);
    KEEP(spin_pad); KEEP(spin_key); KEEP(shot_pad); KEEP(shot_key); KEEP(amiibo);
    KEEP(up_pad); KEEP(up_key); KEEP(down_pad); KEEP(down_key);
    KEEP(mouse_smoothing); KEEP(rumble); KEEP(rumble_strength); KEEP(switch2);
    KEEP(stick_deadzone_l); KEEP(stick_deadzone_r); KEEP(stick_range_l); KEEP(stick_range_r); KEEP(motion_gyro_sens);
    KEEP(dsu); KEEP(dsu_port); KEEP(dsu_slot);
    memcpy(g_settings.dsu_host, keep.dsu_host, sizeof keep.dsu_host);
    KEEP(motion_shake_threshold); KEEP(mouse_menus); KEEP(mouse_sensitivity);
    KEEP(mouse_sensitivity_y); KEEP(mouse_invert_x); KEEP(mouse_invert_y);
    memcpy(g_settings.p2_device, keep.p2_device, sizeof keep.p2_device);
    KEEP(p2_cursor_aim); KEEP(p2_camera_invert_x); KEEP(p2_camera_invert_y); KEEP(p2_motion_invert_x); KEEP(p2_motion_invert_y);
    KEEP(p2_motion_gyro_sens); KEEP(p2_rumble); KEEP(p2_rumble_strength);
    KEEP(camera_invert_x); KEEP(camera_invert_y); KEEP(camera_invert_first_y); KEEP(camera_invert_set);
    KEEP(prompts); KEEP(touch_screen); KEEP(language); KEEP(menu_language);
    KEEP(monitor); KEEP(volume); KEEP(mute_unfocused); KEEP(check_updates); KEEP(discord_presence);
    KEEP(online);
#undef KEEP
    memcpy(g_settings.gpu, keep.gpu, sizeof keep.gpu);
    memcpy(g_settings.player_name, keep.player_name, sizeof keep.player_name);
    settings_save();
    LOG("[settings] restored the defaults (as the Switch)%s%s\n", backup && backup[0] ? "; the old settings kept as " : "",
        backup && backup[0] ? backup : "");
    return true;
}
