// User settings (settings.ini in the data root), edited from the in-game menu.
#pragma once
#include <stdbool.h>
#include <stddef.h>

enum { RES_MATCH = 0, /* 1..8 = 1x..8x */ RES_DYNAMIC = 9, RES_Q75 = 10, RES_Q25 = 11, RES_Q50 = 12, RES_1440 = 13,
       RES_DISPLAY = 14 /* 100%: the window's own pixels, no floor at the Switch's 900 lines */ };
enum { UPSCALE_BILINEAR = 0, UPSCALE_METALFX = 1 /* macOS */, UPSCALE_FSR1 = 2 /* Windows, Linux: AMD FSR 1 */,
       UPSCALE_MITCHELL = 3 /* Windows, Linux: the Mitchell-Netravali bicubic filter (nvn/vulkan/shaders.c) */ };
#ifdef __APPLE__
#define UPSCALE_SHARP UPSCALE_METALFX  // each OS's non-bilinear upscaler (the default)
#else
#define UPSCALE_SHARP UPSCALE_FSR1
#endif
enum { AA_OFF = 0, AA_SMAA = 1, AA_FXAA = 2, AA_COUNT };
enum { OVERLAY_TOP_RIGHT, OVERLAY_TOP_LEFT, OVERLAY_BOTTOM_RIGHT, OVERLAY_BOTTOM_LEFT, OVERLAY_CORNER_COUNT };
enum { DLSS_OFF, DLSS_DLAA, DLSS_QUALITY, DLSS_BALANCED, DLSS_PERFORMANCE, DLSS_MODE_COUNT };
enum { DLSS_PRESET_DEFAULT, DLSS_PRESET_K, DLSS_PRESET_L, DLSS_PRESET_M, DLSS_PRESET_COUNT };
// (TEMPORAL_FSR2: AMD FSR 2.2 run by our own code - runtime/nvn/vulkan/fsr2.c; it shares FSR 3.1's mode and sharpness)
enum { TEMPORAL_DLSS, TEMPORAL_FSR3, TEMPORAL_FSR4, TEMPORAL_XESS, TEMPORAL_FSR2, TEMPORAL_BACKEND_COUNT };
enum { WINDOWED, BORDERLESS, EXCLUSIVE_FULLSCREEN, WINDOW_MODE_COUNT };
enum { DISPLAY_AUTO, DISPLAY_1080, DISPLAY_1440, DISPLAY_2160, DISPLAY_MODE_COUNT };
// VSync (Vulkan present modes, named as in Savage Wind Recomp - owner 2026-11-16): ON = FIFO (classic vsync: each frame
// waits for its refresh), FAST = mailbox (no tearing, the newest frame at each refresh, the game paces itself),
// ADAPTIVE = FIFO relaxed (On, but a late frame goes out at once - tearing then), OFF = immediate (tearing, the lowest
// latency). ON is the default (settings.c). The numbers are the settings file's older order (settings.ini "vsync": on = mailbox, strict
// = FIFO); the file now says "vsync_mode" (settings.c).
enum { VSYNC_FAST, VSYNC_OFF, VSYNC_ON, VSYNC_ADAPTIVE, VSYNC_COUNT };
static inline int settings_display_height(int mode) {
    const int heights[DISPLAY_MODE_COUNT] = {0, 1080, 1440, 2160};
    return heights[mode];
}
// Anisotropic filtering of surface textures: ANISO_GAME keeps the level the game asks for, else 2x..16x
enum { ANISO_GAME = 0 };
// Frame rate: the images a second, with gameplay at its 60 (hle/ct_fps.c); FPS_60 as on the Switch. The menu
// offers 60 to 120 and the display's own (owner 2026-12-09)
enum { FPS_60 = 0, FPS_90 = 1, FPS_120 = 2, FPS_72, FPS_100, FPS_144, FPS_165, FPS_180, FPS_240, FPS_80, FPS_AUTO, FPS_COUNT };  // (FPS_80: #239, a third of 240 Hz)
double settings_aspect_shape(double dw, double dh);  // the chosen aspect ratio / 16:9 in a dw x dh window
int settings_fps_hz(int frame_rate);  // FPS_* -> frames per second (60, 90, 120, 72 ...; FPS_AUTO: from the display)
int settings_game_hz(void);           // the chosen frame rate's frames per second
extern volatile int g_display_hz;     // (the renderer) the display's refresh rate, whole Hz (0: not known)
// The image in a window of another shape: 16:9 with bars, or (Vulkan) filling a wider window with more of the scene
// at the sides
// or a fixed shape on any screen (bars where the screen's differs, as in PC games' aspect ratio options)
enum { ASPECT_16_9 = 0, ASPECT_FILL = 1, ASPECT_16_10 = 2, ASPECT_21_9 = 3, ASPECT_32_9 = 4, ASPECT_4_3 = 5, ASPECT_COUNT };
static const char *const ASPECT_NAMES[ASPECT_COUNT] = {"16:9", "fill", "16:10", "21:9", "32:9", "4:3"};
// the shape of each fixed one / 16:9 (0: the window's - fill); 21:9 is 64:27 (2560x1080, 5120x2160)
static const double ASPECT_K[ASPECT_COUNT] = {1.0, 0.0, (16.0 / 10.0) / (16.0 / 9.0), (64.0 / 27.0) / (16.0 / 9.0), 2.0, (4.0 / 3.0) / (16.0 / 9.0)};
// Button prompts: Auto follows the device used last (keyboard / mouse or controller)
// Memory use: Normal builds the shaders of what a stage sets up ahead (fewer stutters, ~3 GB more with NVIDIA's driver),
// Low builds each at its first draw; Auto is Low on a PC with less than 12 GB of RAM
enum { MEMORY_AUTO = 0, MEMORY_NORMAL, MEMORY_LOW, MEMORY_COUNT };
bool settings_low_memory(void);
// (Auto: the keyboard's after the keyboard or mouse is used, the connected controller's own - Xbox, PlayStation, or the
// game's - after a controller is; the others always those. 1 was "the connected controller's" only: read as Auto.)
enum { PROMPTS_AUTO = 0, PROMPTS_KEYBOARD = 2, PROMPTS_SWITCH, PROMPTS_XBOX, PROMPTS_PLAYSTATION,
       PROMPTS_COUNT };
// Language preference (runtime/services/am.c GetDesiredLanguage, services/hid_set.c GetLanguageCode):
// the game picks its text language from it, as it would from the Switch's own system setting. LANG_AUTO follows the
// host locale ($LC_ALL / $LC_MESSAGES / $LANG); the rest are the codes of the languages the game has text for.
enum { LANG_AUTO = 0, N_LANGUAGES = 16 };
// The menu's own language: Auto follows the game's (when this menu has a translation for it), or a fixed one
// (an index into g_language_codes / g_language_names, 0 = Auto; a language with no
// translation file in lang/ shows the menu in English)
enum { MENU_LANG_AUTO = 0, MENU_LANG_COUNT = N_LANGUAGES };
extern const char *const g_language_codes[N_LANGUAGES];  // (as settings.ini keeps them)
extern const char *const g_language_names[N_LANGUAGES];  // the menu's own language's names
// The languages the game has, in the order its list shows them: an index into g_language_codes, the name shown
#define N_GAME_LANGUAGES 10
typedef struct { int id; const char *name; } GameLanguage;
extern const GameLanguage g_game_languages[N_GAME_LANGUAGES];

enum { FG_OFF, FG_FSR, FG_DLSS, FG_COUNT };  // (frame_gen: AMD FSR - fsr3_sdk.c; NVIDIA DLSS - sl_glue.cpp)
enum { AUDIO_OUT_AUTO, AUDIO_OUT_STEREO, AUDIO_OUT_SURROUND, AUDIO_OUT_COUNT };  // (audio_output: Auto = 5.1 when the device has 6+ channels)

typedef struct {
    int window_mode, display_resolution;
    int display_w, display_h;  // the window / exclusive mode's exact size (0: auto - display_resolution's old choices map here)
    int refresh_rate;    // exclusive fullscreen's refresh rate in Hz (0: the desktop's)
    int vsync;           // VSYNC_*: how frames reach the screen
    int monitor;         // 0: current display; 1..N: SDL's current display enumeration
    int res_mode;        // RES_MATCH, 1..4 (N x the Switch's 1080p), RES_DYNAMIC, RES_Q75/50/25 (share of the display)
    int upscaler;        // UPSCALE_*: how a lower internal resolution reaches the window (MetalFX: macOS; FSR 1, Mitchell: Windows, Linux)
    int antialias;       // AA_*: anti-aliasing of the game image before it is scaled to the window
    int dlss_mode, dlss_preset;  // Windows NVIDIA modes and model hints, applied during play
    bool temporal_off;   // the menu's Upscale method: Off (the default) - no temporal upscaler, whatever the modes below
    int frame_gen;          // FG_*: frame generation (Windows; needs an Upscale method): a generated frame between each two
    int low_latency;        // 0 off, 1 on, 2 on + boost: NVIDIA Reflex (Streamline: sl_glue.cpp)
    int hud_edges;          // pictures wider than 16:9: 1 the HUD at the picture's edges (default), 0 in a centred 16:9 box
    int temporal_backend, fsr3_mode, fsr3_sharpness, fsr3_cas_sharpness;
    bool fsr3_cas;
    int fsr4_mode, fsr4_sharpness, fsr4_cas_sharpness;
    int xess_mode, xess_sharpness, xess_cas_sharpness;
    bool fsr4_cas, xess_cas;
    bool dlss_cas;
    int dlss_sharpness;   // FidelityFX CAS percent, 0..100; zero disables sharpening
    int dlss_rcas_sharpness; // reconstruction sharpening, independent of optional CAS
    int fsr1_sharpness;   // FSR 1's RCAS percent, 0..100; stored independently
    int aspect;          // ASPECT_*: the image in a window wider than 16:9
    bool game_dynres;    // the game's own dynamic resolution (on: as on the Switch; off: always its full resolution)
    bool frame_interp;   // always false: 120 FPS interpolation was removed (2026-11-16); CTOAD_INTERP for tests (nvn/interp.c)
    int hud_quality;     // 0 as the Switch (one bilinear tap), 1 high: the game's HUD, text and menus enlarged along
                         // smooth edges on screens larger than the Switch's (nvn/vulkan/exec.c hud_filter_strength,
                         // maxwell/translate.c hudSample; CTOAD_HUD_QUALITY). It replaced hud_sharpen (0.4.4 - 0.5.4).
    bool deband;         // smooth gradients: the game's final picture in half floats, dithered into the window (Vulkan:
                         // nvn/vulkan/textures.c vk_deband)
    float volume;        // master volume, 1 = 100%
    bool reverb;         // the audio renderer's reverb effect
    int audio_output;    // AUDIO_OUT_*: what the game is told the TV has (services/audio.c audio_channels, #35)
    bool show_fps, performance_overlay;
    bool adaptive_fps;   // (adaptive_frame_rate) above 60: a lower frame rate while frames miss theirs (vulkan/device.c rate_control)
    // The performance overlay (runtime/ui/menu.mm draw_performance): where, how big, how see-through, and its parts
    int overlay_corner;   // OVERLAY_*
    int overlay_size;     // 0 small, 1 medium, 2 large
    int overlay_opacity;  // percent of the background, 0..100
    bool overlay_gpu, overlay_cpu, overlay_ram, overlay_graph, overlay_hardware, overlay_render;
    bool motion;         // the controller's gyro / accelerometer as the Switch's motion sensor (runtime/hle/input.c)
    int motion_shake_pad;  // a controller button (PADB_*) that shakes the controller for the game while held (-1: none)
    bool motion_invert_x;  // the gyro's pitch (tilting forward / back) the other way round (#53)
    bool motion_invert_y;  // the gyro's yaw (turning left / right) the other way round
    float motion_gyro_bias[3];  // the gyro's offset at rest, Switch axes, turns a second (Calibrate gyro; 0: learned as played)
    int motion_shake_key;  // a key (SDL scancode) or mouse button (BIND_MOUSE_*) doing the same (0: none)
    // Extra actions (Controls, "click, then press" - runtime/hle/bindings.c bind_action_*; #62, #73, #123): a controller
    // button (PADB_*, -1 none) and a key / mouse button (0 none) each. A button or key given to one of them no longer
    // also presses the game button it is bound to.
    int up_pad, up_key;
    int down_pad, down_key;  // the down throw (#145): a downward flick - the game takes it from two Joy-Cons only
    int spin_pad, spin_key;  // the spin throw: the left stick turned a full circle and the throw pressed (hle/input.c)
    int shot_pad, shot_key;  // a screenshot of the window, saved as a PNG in the screenshots folder (platform)
    int amiibo;              // the virtual amiibo figure (runtime/hle/nfp.c k_figures; 0: none - no NFC reader)
    bool motion_blur;        // the game's blur while the camera turns (on: as the Switch; off: exec.c draw_, the HDR composite)
    int fov;                 // field of view, percent of the game's (100-150; wider in tan space)
    int shadow_soft;         // Shadow edges: 0 as the Switch, 1 soft (each shadow-map compare averaged: translate.c softShadow)
    bool snapshot_full_rate; // Snapshot Mode not held to 30 FPS (nvn/objects.c nvnQueuePresentTexture, #123)
    int mouse_smoothing;     // percent, 0..90: the mouse camera's movement averaged over recent samples (0: raw)
    bool rumble;         // the controller's vibration (the game's HD rumble: runtime/hle/input.c input_vibration)
    int rumble_strength;  // 25..100 (%): how strong the vibration is
    int switch2;          // Switch 2 controllers over Bluetooth LE (runtime/switch2*.c): 0 off, 1 on, 2 on and logs every
                          // advertising device once; read at start (CTOAD_SWITCH2 overrides)
    // Each controller stick (runtime/hle/input.c stick_shape): the inner deadzone (percent of its travel that counts as
    // rest, 0..50) and its range (percent, 50..150: at 100 the stick's end is a full tilt; above, a full tilt comes
    // before the end; below, the end gives less). settings.ini's old stick_deadzone sets both deadzones.
    int stick_deadzone_l, stick_deadzone_r;
    int stick_range_l, stick_range_r;
    int motion_gyro_sens;      // percent, 25..400: the gyro's turn rates as the game gets them (aiming with motion)
    bool dsu;            // motion from a DSU (cemuhook) server instead of the controller's own (#156: hle/dsu.c)
    char dsu_host[64];   // its address (default 127.0.0.1)
    int dsu_port, dsu_slot;  // its port (26760) and the controller slot read (0-3)
    int motion_shake_threshold;  // tenths of a G, 0..20: smaller jolts than this are not passed on (rumble, #107)
    bool pad_speaker;        // Captain Toad: the chosen sounds from player 1's DualSense's speaker (hle/ct_sounds.c, hle/renhdrum.c)
    int pad_speaker_volume;  // 0..100 (%): its volume
    bool adaptive_triggers;  // Captain Toad: a DualSense's R2 answers what its cursor touches (hle/renhdrum.c, hle/input.c input_ct_triggers)
    bool touchpad_cursor;  // Captain Toad: a PlayStation controller's touchpad moves the gyro cursor, pressing it in touches (hle/input.c)
    int cursor_aim;        // Captain Toad, player 1: what moves the cursor - 0 the gyro, 1 the right stick with ZL held, 2 the touchpad (hle/input.c input_ct_aim)
    bool mouse_menus;    // in the game's menus, the mouse buttons are A / B (bound or not) and an unbound wheel the D-pad (hle/input.c, #64)
    int mouse_sensitivity;  // percent, 25..400 (runtime/hle/input.c mouse_stick)
    int mouse_sensitivity_y; // independent vertical speed; old mouse_sensitivity files initialize both axes
    int p2_cursor_aim;   // Captain Toad, player 2: what moves its cursor - as cursor_aim, its own (owner 2026-12-12)
    // player 2's own, as player 1's above (owner 2026-12-13: Accessibility > Player 1 / Player 2): its controller's
    // camera directions (hle/input_players.c: its right stick turned round where it differs from player 1's, as the game
    // has one setting for both), gyro (hle/input.c input_p2_motion_event) and vibration (input_vibration)
    bool p2_camera_invert_x, p2_camera_invert_y;
    bool p2_motion_invert_x, p2_motion_invert_y;
    int p2_motion_gyro_sens;
    bool p2_rumble;
    int p2_rumble_strength;
    char p2_device[96];  // two players, what player 2 plays with: "auto", "keyboard" (and mouse), or a controller's
                         // "<GUID>:<which of the same>" (hle/input_players.c input_p2_choice)
    bool camera_invert_x;        // the right stick's camera the other way round: left / right, up / down, and up / down in
    bool camera_invert_y;        // first person (the game's own options: hle/captain_toad.c stage_control)
    bool camera_invert_first_y;
    bool camera_invert_set;      // false until taken from the player's save or chosen in the menu
    bool mouse_invert_x;
    bool mouse_invert_y; // moving the mouse up turns the camera down
    int prompts;         // PROMPTS_*: the game's button icons as key caps / a mouse, or the controller's (nvn/kbprompts.c)
    int touch_screen;    // what the tutorials show for the mouse's clicks: 0 auto, 1 always the touch screen's, 2 always the
                         // mouse's - only what is shown, both keep working (hle/input.c note_pointer, owner 2026-12-16)
    int language;        // LANG_AUTO or an index into g_language_codes: the game's text language
    int menu_language;   // MENU_LANG_*: this menu's own text (runtime/ui/i18n.mm); applies at the next start
    int aniso;           // ANISO_GAME or 2, 4, 8, 16: the most anisotropic filtering of filtered, mipmapped textures that
                         // tile (nvn/vulkan/textures.c vk_sampler; read at start)
    int frame_rate;      // FPS_*: the game's draws per second (gameplay stays at 60)
    int memory;          // MEMORY_*: how much memory the renderer may use to spare stutters (settings_low_memory)
    bool low_gpu_memory; // shader global memory: import only the guest heap windows shaders use, not the whole heap
                         // (nvn/vulkan/exec.c gwin_decide; read at start; #120 - 8 GB PCs with integrated graphics)
    bool shader_preload; // a stage's shaders get their libraries when the stage sets them up, not at their first draw
                         // (nvn/vulkan/exec.c compile_program; more memory)
    bool shader_wait;    // a draw whose shader is still loading waits for it (a hitch) instead of being left out /
                         // its frame not being shown (exec.c builds_block)
    int texture_detail;  // 0 as the Switch, 1 high, 2 ultra: a sharper mip bias on surface textures (textures.c; at start)
    int record_thread;   // -1 Auto (on with an NVIDIA GPU; the default), 0 off, 1 on: a second thread makes the draws' Vulkan calls
                         // (nvn/vulkan/exec.c dq_*; read at start)
    int early_fences;    // 1 on (the default), 0 off: the game goes on once its frame is translated, not
                         // when the GPU has run it (nvn/objects.c nvnSyncWait; CTOAD_SYNC_EARLY overrides)
    int shadow_quality;  // 0 as the Switch, 1 high (2x), 2 ultra (4x): shadow map size (nvn/vulkan/textures.c shadow_factor)
    int bloom_quality;   // 0 as the Switch, 1 high: the glow images enlarged with a smooth (B-spline) filter instead of
                         // bilinear (maxwell/translate.c bloomUp, set per draw in exec.c stage_set; CTOAD_BLOOM_QUALITY)
    int ambient_occlusion;  // 0 off (as the Switch: its levels have none), 1 on: GTAO from the scene's depth, darkening
                            // corners and contact (nvn/vulkan/gtao.c; CTOAD_GTAO=0/1)
    int draw_distance;   // 0 as the Switch, 1 high (2x), 2 very high (4x): actors, their detail models and fades
                         // reach farther (CTOAD_DRAW_DISTANCE=<factor> for tests)
    bool shader_known_only; // shaders set up ahead only when drawn before (any run): less CPU after a stage loads,
                         // more first-draw builds (exec.c renderer_program_hint; CTOAD_PREWARM=3). Off by default.
    bool fast_arrival;   // "Faster arrival" (menu): the three below together; off: all three off
    bool arrival_mip_views;  // a draw making a 3D texture's or cube map's level from the one above reads a view of
                         // those levels, not a copy of level 0 (exec.c resolve_feedback; the lighting set-up as a
                         // kingdom appears: ~950 copies)
    bool arrival_barriers;   // (settings.ini only) lighter barriers between those small passes (exec.c)
    bool arrival_precreate;  // (settings.ini only) a stage's render targets made while it loads, not at its first frame
    bool arrival_submit;     // (settings.ini only) a frame with many passes handed to the GPU in parts (exec.c begin_pass)
    int warmup;          // WARMUP_*: how long the start replays known pipelines (nvn/vulkan/exec.c vk_pipeline_prewarm)
    bool mute_unfocused; // no sound while the window isn't in front (services/audio.c)
    bool discord_presence; // the kingdom and time played on the player's Discord profile (runtime/discord.c)
    bool online;         // the console has a network - nn::nifm says so, so the game's online features may run
                         // (hle/nifm.c; its sockets and lookups go through services/bsd.c, services/sfdnsres.c). Off by
                         // default: vanilla, as on a Switch with no connection. CTOAD_ONLINE=0/1 overrides it.
    bool check_updates;  // look for a newer release at start (runtime/updater.c)
    char gpu[128];       // the graphics card by its Vulkan name, "" = automatic (nvn/vulkan/device.c; read at start;
                         // CTOAD_GPU=<index> overrides)
    char player_name[33];  // the account nickname the game sees, as the Switch account's: at
                           // most 32 bytes of UTF-8; "" = Link (settings_player_name; services/acc.c; read at start)
    // HDR (nvn/vulkan/device.c swapchain, exec.c present_view and the game's HDR composite, maxwell/translate.c
    // comp_hdr): an HDR10 window (PQ, BT.2020) where the display offers it, and the game's own highlights kept above
    // SDR white instead of its tone curve flattening them (native, not an expansion of the finished picture)
    bool hdr;            // on: HDR10 output; off (the default): SDR as before
    int hdr_peak;        // 400..10000 nits: the display's brightest (the highlights roll off to it)
    int hdr_game_white;  // 80..500 nits: the game's SDR white in the scene ("paper white"; 203 = the BT.2408 reference)
    int hdr_ui_white;    // 80..500 nits: the HUD's and the menus' white
    bool hdr_calibrated; // the HDR calibration done or skipped once (menu.mm hdr_cal: it opens by itself only before)
    bool hdr_eotf22;     // the game's sRGB values shown as an SDR display shows them (gamma 2.2): deeper shadows
    int hdr_tonemap;     // 0 the game's own curve (vanilla, SDR range), 1 HDR: vanilla up to the highlights, then on
    // Scene colour grading (the 3D picture only, before the HUD: translate.c comp_hdr; SDR and HDR). 50 = as the game.
    int grade_exposure;  // 0..200 (%): 100 = as the game
    int grade_highlights, grade_shadows, grade_contrast, grade_saturation;  // 0..100, 50 = as the game
    int grade_highlight_sat;  // 0..100: the brightest parts' colour (50: as the game, lower: toward white)
    int grade_blowout;   // 0..100: very bright colours fade to white (0: off)
    int grade_flare;     // 0..100: the darkest shades deepened (0: off)
    int grade_bloom;     // 0..100: the game's glow, 50 = as the game
} Settings;
// The pipeline warm-up at start: Auto picks Long on PCs with 16 GB of memory or more
enum { WARMUP_AUTO = 0, WARMUP_NORMAL = 1, WARMUP_LONG = 2, WARMUP_COUNT };
// The start's warm-up budget for this PC: milliseconds and megabytes of extra memory
void settings_warmup_budget(unsigned *ms, unsigned *mb);
// The window isn't in front (set by the menu's event handling)
extern volatile bool g_app_unfocused;

extern Settings g_settings;

static inline int *settings_temporal_mode(void) {
    switch (g_settings.temporal_backend) {
    case TEMPORAL_FSR3: case TEMPORAL_FSR2: return &g_settings.fsr3_mode;
    case TEMPORAL_FSR4: return &g_settings.fsr4_mode;
    case TEMPORAL_XESS: return &g_settings.xess_mode;
    default: return &g_settings.dlss_mode;
    }
}
static inline int *settings_temporal_sharpness(void) {
    switch (g_settings.temporal_backend) {
    case TEMPORAL_FSR3: case TEMPORAL_FSR2: return &g_settings.fsr3_sharpness;
    case TEMPORAL_FSR4: return &g_settings.fsr4_sharpness;
    case TEMPORAL_XESS: return &g_settings.xess_sharpness;
    default: return &g_settings.dlss_rcas_sharpness;
    }
}
static inline bool *settings_temporal_cas(void) {
    switch (g_settings.temporal_backend) {
    case TEMPORAL_FSR3: case TEMPORAL_FSR2: return &g_settings.fsr3_cas;
    case TEMPORAL_FSR4: return &g_settings.fsr4_cas;
    case TEMPORAL_XESS: return &g_settings.xess_cas;
    default: return &g_settings.dlss_cas;
    }
}
static inline int *settings_temporal_cas_sharpness(void) {
    switch (g_settings.temporal_backend) {
    case TEMPORAL_FSR3: case TEMPORAL_FSR2: return &g_settings.fsr3_cas_sharpness;
    case TEMPORAL_FSR4: return &g_settings.fsr4_cas_sharpness;
    case TEMPORAL_XESS: return &g_settings.xess_cas_sharpness;
    default: return &g_settings.dlss_sharpness;
    }
}

void settings_load(void);
const char *settings_current_file(void);
void settings_save(void);
// every setting back to the first-start one, as the Switch (controls, languages, card, volume kept); the old file kept
// as settings.backup-<date>.ini, its name in backup. False: the backup failed and nothing changed
bool settings_restore_switch(char *backup, size_t backup_size);
void settings_restore_controls(void);  // (Controls page: controller, motion, sticks, mouse; not bindings)
bool settings_online(void);  // the setting `online` (the network), or
                             // CTOAD_ONLINE=0 / 1 (vanilla: false)
// The account nickname (services/acc.c): CTOAD_PLAYER_NAME, else the setting
// `player_name`, else "Link"; at most 32 bytes of UTF-8 (a character is never split)
const char *settings_player_name(void);
// The game's dynamic resolution this run (read once; CTOAD_GAME_DYNRES=0 / =1 overrides)
bool settings_game_dynres(void);
// The language code to serve the game ("es", "en-US", ...): the setting, or the host locale for LANG_AUTO
const char *settings_language(void);
// The host locale's language code, the game's or not (the menu has translations the game hasn't: Korean...)
const char *settings_host_language(void);
// The anisotropy the game started with (the menu's value applies at the next start): 0 = the game's own
int settings_aniso_at_start(void);
