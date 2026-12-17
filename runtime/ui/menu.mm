// In-game overlay menu built with Dear ImGui (Metal renderer on macOS, Vulkan elsewhere; input fed from SDL events).
//
// Threads: SDL events arrive on the main thread and are queued; the menu is laid out and drawn on the
// render thread inside backend_present, after the game image, into the same drawable.
#ifdef __APPLE__
#import <Metal/Metal.h>
#endif
#include <string>
#include "../hle/dsu.h"
#include <SDL3/SDL.h>
#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <atomic>
#include <algorithm>
#include <vector>
#include <unordered_map>

#include "imgui.h"
#include "option_rows.h"
#include "option_notes.h"
#include "performance.h"
#include "steam_shortcut.h"
#include "imgui_internal.h"  // (NavCursorVisible)
#include "osk.h"
#include "theme.h"
#include "i18n.h"
#ifdef __APPLE__
#include "imgui_impl_metal.h"
#else
#include "imgui_impl_vulkan.h"
extern "C" bool vk_imgui_backend_init(void);  // runtime/nvn/vulkan/imgui_glue.cpp
#endif
extern "C" void controls_actions_draw(void);   // runtime/ui/controls_ui.mm: shake, spin throw, screenshot bindings
extern "C" int nfp_figure_count(void);         // runtime/hle/nfp.c: the virtual amiibo's figures
extern "C" const char *nfp_figure_name(int i);

extern "C" {
#include "../hle.h"
#include "../version.h"  // (APP_VERSION beside the name)
#include "../diagnostics.h"
#include "../dlc.h"
#include "../platform.h"
#include "../settings.h"
#include "../updater.h"
#include "menu.h"
#include "setup.h"
void input_reset(void);
void controls_bindings_draw(float scale);  // controls_ui.mm
#include "../input_bind.h"
#include "../paths.h"
void rt_request_reboot(int kind);  // (rt.h: Language > Restart now)
}

// ------------------------------------------------------------------ state shared with the main thread
static std::atomic<bool> g_open{false};
extern "C" void ct_settings(void);  // (runtime/hle/captain_toad.c: its fixed settings, again after a restore)
extern "C" bool ct_hdr_offered(void);
extern "C" bool ct_touch_menu_offered(void);  // (runtime/hle/captain_toad.c: Accessibility's Touch screen - hidden for now)  // (runtime/hle/captain_toad.c: HDR and color grading in the menu - off in 1.1.0)
static bool g_restore_prompt, g_restore_ok;  // (Quit tab: Restore defaults - restore_dialog_ingame)
// (the HDR calibration - hdr_cal_draw: the step shown, -1 off; the summary's button; HDR just turned on, waiting for
// the HDR10 window to open it; the values before it, for Skip)
static int g_cal = -1, g_cal_btn, g_cal_wait, g_cal_saved[3];
static bool g_cal_pending;
static void hdr_cal_start(void);
static char g_restore_note[640];
static std::atomic<bool> g_setup{false};  // the first-start setup page (setup.mm) instead of the menu
// The live picture (option_rows.mm opt_end): the rectangle of the menu left open onto the game, this frame's and the
// last one's (the menu is painted before the page says where it is)
static float g_hole[4], g_hole_prev[4];
static bool g_hole_set, g_hole_prev_set;
float g_book_gutter;  // (theme.h)
// A filled rectangle less last frame's live picture where they overlap (the game shows through there)
static void fill_around_hole(ImDrawList *dl, ImVec2 a, ImVec2 z, ImU32 col, float rr) {
    const float *H = g_hole_prev;
    float hx0 = fmaxf(H[0], a.x), hy0 = fmaxf(H[1], a.y), hx1 = fminf(H[2], z.x), hy1 = fminf(H[3], z.y);
    if (!g_hole_prev_set || hx0 >= hx1 || hy0 >= hy1) { dl->AddRectFilled(a, z, col, rr); return; }
    dl->AddRectFilled(a, ImVec2(z.x, hy0), col, rr, ImDrawFlags_RoundCornersTop);
    dl->AddRectFilled(ImVec2(a.x, hy1), z, col, rr, ImDrawFlags_RoundCornersBottom);
    dl->AddRectFilled(ImVec2(a.x, hy0), ImVec2(hx0, hy1), col);
    dl->AddRectFilled(ImVec2(hx1, hy0), ImVec2(z.x, hy1), col);
    for (float y : {hy0, hy1}) {  // (the rounded pieces' soft edges beside the picture: a seam across the panel)
        dl->AddRectFilled(ImVec2(a.x, y - 1), ImVec2(hx0, y + 1), col);
        dl->AddRectFilled(ImVec2(hx1, y - 1), ImVec2(z.x, y + 1), col);
    }
}
static std::atomic<bool> g_text_busy{false};  // a text field / the on-screen keyboard has the keys (render thread: ui_text_busy)
static std::atomic<bool> g_want_window_apply{false};
static std::atomic<bool> g_draw_mouse_cursor{false};
static std::atomic<int> g_last_fullscreen{BORDERLESS};
struct DisplayChoice { SDL_DisplayID id; char label[160]; };
static std::vector<DisplayChoice> g_displays;
static pthread_mutex_t g_displays_mutex = PTHREAD_MUTEX_INITIALIZER;
static std::atomic<bool> g_displays_dirty{true};

// SDL display queries and window changes stay on the event thread. The renderer
// only consumes this snapshot to draw the settings row.
static void refresh_displays(void) {
    if (!g_displays_dirty.exchange(false)) return;
    int count = 0;
    SDL_DisplayID *ids = SDL_GetDisplays(&count);
    std::vector<DisplayChoice> choices;
    DisplayChoice automatic = {};
    snprintf(automatic.label, sizeof automatic.label, "Current display");
    choices.push_back(automatic);
    for (int i = 0; ids && i < count && i < 64; i++) {
        DisplayChoice d = {}; d.id = ids[i];
        const char *name = SDL_GetDisplayName(d.id);
        const SDL_DisplayMode *mode = SDL_GetDesktopDisplayMode(d.id);
        snprintf(d.label, sizeof d.label, "%d: %s (%d x %d)", i + 1, name ? name : "Display", mode ? mode->w : 0, mode ? mode->h : 0);
        choices.push_back(d);
    }
    SDL_free(ids);
    pthread_mutex_lock(&g_displays_mutex);
    g_displays.swap(choices);
    pthread_mutex_unlock(&g_displays_mutex);
}
static bool stats_wanted(void) { return g_settings.show_fps || g_settings.performance_overlay; }
extern "C" bool ct_sounds_on(void);  // (runtime/hle/ct_sounds.c: CTOAD_SOUND_LOG=1, the sounds heard in a corner)
extern "C" int ct_sounds_recent(char (*names)[64], int *numbers, int *counts, bool *holds, double *ago, int max);
// (anything drawn over the game while the menu is closed: the FPS counter, the performance overlay, the sound log)
extern "C" bool ct_two_players_offered(void);  // (runtime/hle/captain_toad.c)
extern "C" bool menu_stats_visible(void) {
    return stats_wanted() || ct_sounds_on();
}

struct QEvent {
    enum { KEY, ANALOG, MOUSE_POS, MOUSE_BUTTON, WHEEL, TEXT, RESET } kind;
    ImGuiKey key;
    bool down;
    float value, x, y;
    int button;
    char text[32];
};
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static std::vector<QEvent> q_events;
static float g_pixel_density = 1;

static void push(const QEvent &e) {
    pthread_mutex_lock(&q_lock);
    q_events.push_back(e);
    pthread_mutex_unlock(&q_lock);
}

// ---- Menu recorder (Quit tab, Diagnostics: "Record menu input"; off until chosen, not saved): every input the window
// gets - each controller button and stick direction with the controller it came from, mouse buttons with their click
// count and source, touches, keys - whether or not the menu is open, and what the menu did with it: the events it took
// per frame, the row the cursor is on, each row a press changed and how, tabs, opening and closing. One text line each,
// with the time and the menu's frame, to menu-recording.txt beside the log (the game's folder when there is none).
// For problems such as one press acting twice: two controllers sending the same press, a click and a touch together.
static std::atomic<FILE *> g_rec{nullptr};
static pthread_mutex_t g_rec_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_rec_path[1024];
static uint64_t g_rec_t0;
static std::atomic<int> g_rec_frame{0};
extern "C" void menu_rec(const char *fmt, ...) {
    FILE *f = g_rec.load();
    if (!f) return;
    char line[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_rec_lock);
    if ((f = g_rec.load())) {
        fprintf(f, "%9.3f s  frame %-7d %s\n", (SDL_GetTicksNS() - g_rec_t0) / 1e9, g_rec_frame.load(), line);
        fflush(f);  // (a crash or a forced quit keeps every line)
    }
    pthread_mutex_unlock(&g_rec_lock);
}
static void rec_start(void) {
    if (g_rec.load()) return;
    const char *log = plat_log_path();
    char dir[1024] = ".";
    if (log && *log) {
        strlcpy(dir, log, sizeof dir);
        char *s = strrchr(dir, '/'), *b = strrchr(dir, '\\');
        if (b > s) s = b;
        if (s) *s = 0;
        else strlcpy(dir, ".", sizeof dir);
    }
    snprintf(g_rec_path, sizeof g_rec_path, "%s/menu-recording.txt", dir);
    FILE *f = fopen(g_rec_path, "w");
    if (!f) { LOG("[menu] recording: could not open %s\n", g_rec_path); g_rec_path[0] = 0; return; }
    g_rec_t0 = SDL_GetTicksNS();
    fprintf(f, "Menu recording, %s %s\n", RT_APP_NAME, APP_VERSION);
    int n = 0;
    SDL_JoystickID *pads = SDL_GetGamepads(&n);
    fprintf(f, "Controllers connected: %d\n", n);
    for (int i = 0; pads && i < n; i++)
        fprintf(f, "  pad %u \"%s\" %04x:%04x%s\n", (unsigned)pads[i], SDL_GetGamepadNameForID(pads[i]) ? SDL_GetGamepadNameForID(pads[i]) : "?",
                SDL_GetGamepadVendorForID(pads[i]), SDL_GetGamepadProductForID(pads[i]),
                SDL_IsJoystickVirtual(pads[i]) ? " (virtual)" : "");
    SDL_free(pads);
    fprintf(f, "\n");
    g_rec.store(f);
    LOG("[menu] recording menu input to %s\n", g_rec_path);
}
static void rec_stop(void) {
    pthread_mutex_lock(&g_rec_lock);
    FILE *f = g_rec.exchange(nullptr);
    if (f) { fprintf(f, "(recording stopped)\n"); fclose(f); }
    pthread_mutex_unlock(&g_rec_lock);
    if (f) LOG("[menu] menu recording stopped: %s\n", g_rec_path);
}
static const char *rec_pad_button(int b) {
    static const char *const n[] = {"A(south)", "B(east)", "X(west)", "Y(north)", "Back", "Guide", "Start", "LStick",
                                    "RStick", "L", "R", "DpadUp", "DpadDown", "DpadLeft", "DpadRight", "Misc1",
                                    "RPaddle1", "LPaddle1", "RPaddle2", "LPaddle2", "Touchpad"};
    return b >= 0 && b < (int)(sizeof n / sizeof *n) ? n[b] : "?";
}
// the raw event, before the menu decides anything (menu_handle_event's first line)
static void rec_event(const SDL_Event *e) {
    static bool env_checked;  // CTOAD_MENU_RECORD=1 (e.g. Steam's launch options): recording from the start
    if (!env_checked) {
        env_checked = true;
        const char *v = getenv("CTOAD_MENU_RECORD");
        if (v && atoi(v)) rec_start();
    }
    if (!g_rec.load()) return;
    const unsigned long long ms = (unsigned long long)(e->common.timestamp / 1000000);
    switch (e->type) {
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP:
        menu_rec("pad %u %-9s %s  (event time %llu ms)", (unsigned)e->gbutton.which, rec_pad_button(e->gbutton.button),
                 e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ? "down" : "up", ms);
        break;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {  // (only crossing the menu's stick thresholds, not every movement)
        static int8_t zone[64][6];
        int a = e->gaxis.axis, w = (int)(e->gaxis.which & 63);
        if (a < 0 || a > 5) break;
        float v = e->gaxis.value / 32767.0f;
        int z = v > 0.55f ? 1 : v < -0.55f ? -1 : 0;
        if (z != zone[w][a]) {
            zone[w][a] = (int8_t)z;
            static const char *const an[] = {"LeftX", "LeftY", "RightX", "RightY", "LTrigger", "RTrigger"};
            menu_rec("pad %u axis %s %s (%.2f)  (event time %llu ms)", (unsigned)e->gaxis.which, an[a],
                     z > 0 ? "+" : z < 0 ? "-" : "centre", v, ms);
        }
        break;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
        menu_rec("mouse %s button %d %s, clicks %d at %.0f,%.0f%s  (event time %llu ms)",
                 e->button.which == SDL_TOUCH_MOUSEID ? "(from touch)" : e->button.which == SDL_PEN_MOUSEID ? "(from pen)" : "",
                 e->button.button, e->type == SDL_EVENT_MOUSE_BUTTON_DOWN ? "down" : "up", e->button.clicks, e->button.x,
                 e->button.y, "", ms);
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        menu_rec("mouse wheel %.1f,%.1f  (event time %llu ms)", e->wheel.x, e->wheel.y, ms);
        break;
    case SDL_EVENT_FINGER_DOWN: case SDL_EVENT_FINGER_UP:
        menu_rec("touch %s at %.3f,%.3f  (event time %llu ms)", e->type == SDL_EVENT_FINGER_DOWN ? "down" : "up", e->tfinger.x,
                 e->tfinger.y, ms);
        break;
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP:
        menu_rec("key %s %s%s  (event time %llu ms)", SDL_GetScancodeName(e->key.scancode),
                 e->type == SDL_EVENT_KEY_DOWN ? "down" : "up", e->key.repeat ? " (repeat)" : "", ms);
        break;
    case SDL_EVENT_GAMEPAD_ADDED: case SDL_EVENT_GAMEPAD_REMOVED:
        menu_rec("pad %u %s", (unsigned)e->gdevice.which, e->type == SDL_EVENT_GAMEPAD_ADDED ? "connected" : "disconnected");
        break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED: case SDL_EVENT_WINDOW_FOCUS_LOST:
        menu_rec("window focus %s", e->type == SDL_EVENT_WINDOW_FOCUS_GAINED ? "gained" : "lost");
        break;
    default: break;
    }
}

static void reset_menu_events(void) {
    pthread_mutex_lock(&q_lock);
    q_events.clear();
    QEvent reset = {};
    reset.kind = QEvent::RESET;
    q_events.push_back(reset);
    pthread_mutex_unlock(&q_lock);
}

bool menu_is_open(void) { return g_open.load(); }
void menu_setup_mode(bool on) { g_setup.store(on); }
// (render thread, before the menu's frame) last frame's rectangle, in the window's pixels
extern "C" bool menu_live_picture_px(float r[4]) {
    if (g_setup.load() || !g_open.load() || !g_hole_set) return false;
    ImVec2 fb = ImGui::GetIO().DisplayFramebufferScale;
    float sx = fb.x > 0 ? fb.x : 1, sy = fb.y > 0 ? fb.y : 1;
    r[0] = g_hole[0] * sx, r[1] = g_hole[1] * sy, r[2] = g_hole[2] * sx, r[3] = g_hole[3] * sy;
    return true;
}
bool menu_live_picture(float x0, float y0, float x1, float y1) {
    if (g_setup.load() || !g_open.load()) return false;  // (the start page: no game behind it)
    g_hole[0] = x0, g_hole[1] = y0, g_hole[2] = x1, g_hole[3] = y1;
    g_hole_set = true;
    return true;
}
static void set_open(bool open);
extern "C" void menu_test_open(void) {
    set_open(true);
    if (getenv("CTOAD_MENU_TAB")) { extern int g_tab_request_ext; g_tab_request_ext = atoi(getenv("CTOAD_MENU_TAB")); }
}

// The menu opened as Esc opens it - the title menu's VR button (runtime/hle/captain_toad.c vr_to_menu)
extern "C" void menu_open(void) { set_open(true); }

void menu_tabs_focus(bool first_tab);
// The zoom (owner 2026-12-04): opening the menu shrinks the game's picture from its place in the window into the
// menu's live picture while the menu comes up out of black around it; closing grows it back, and the menu
// closes when the picture fills its place again (menu_render). Not with HDR output (vk_menu_can_zoom).
extern "C" bool vk_menu_can_zoom(void);
extern "C" void vk_picture_place(float r[4]);
extern "C" bool vk_menu_picture(float x, float y, float w, float h);
static std::atomic<int> g_zoom_dir{0};  // +1 opening, -1 closing, 0 still
static std::atomic<double> g_zoom_t0{0};
static const double kZoomSec = 0.38;
static double zoom_now(void) { return (double)SDL_GetTicksNS() / 1e9; }
static double zoom_progress(void) { return fmin(1.0, fmax(0.0, (zoom_now() - g_zoom_t0.load()) / kZoomSec)); }
static bool overlay_mode(void);
static void set_open_now(bool open);
static void set_open(bool open) {
    if (overlay_mode() && !g_setup.load() && vk_menu_can_zoom()) {
        if (open && g_open.load() && g_zoom_dir.load() == -1) {  // closing: back the way it came
            g_zoom_t0 = zoom_now() - (1 - zoom_progress()) * kZoomSec, g_zoom_dir = 1;
            return;
        }
        if (open && !g_open.load()) g_zoom_t0 = zoom_now(), g_zoom_dir = 1;
        if (!open && g_open.load()) {
            if (g_zoom_dir.load() == -1) return;  // (already closing)
            double p = g_zoom_dir.load() == 1 ? zoom_progress() : 1;
            g_zoom_t0 = zoom_now() - (1 - p) * kZoomSec, g_zoom_dir = -1;
            return;
        }
    }
    set_open_now(open);
}
static void set_open_now(bool open) {
    if (!open) g_zoom_dir = 0;
    if (open == g_open.load()) return;
    g_open.store(open);
    menu_rec("menu %s", open ? "OPENED" : "CLOSED");
    reset_menu_events();
    input_reset();  // nothing held while the menu had focus leaks into the game
    bind_capture_cancel();
    if (open) {
        static bool opened;  // the controller's cursor: the first tab (Controls) the first time this session, later the
        menu_tabs_focus(!opened);  // selected one
        opened = true;
    }
    else { settings_save(); osk_cancel(); g_text_busy = false; }
}

static ImGuiKey key_from_scancode(SDL_Scancode sc) {
    switch (sc) {
    case SDL_SCANCODE_ESCAPE: return ImGuiKey_Escape;
    case SDL_SCANCODE_UP: return ImGuiKey_UpArrow;
    case SDL_SCANCODE_DOWN: return ImGuiKey_DownArrow;
    case SDL_SCANCODE_LEFT: return ImGuiKey_LeftArrow;
    case SDL_SCANCODE_RIGHT: return ImGuiKey_RightArrow;
    case SDL_SCANCODE_RETURN: return ImGuiKey_Enter;
    case SDL_SCANCODE_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDL_SCANCODE_SPACE: return ImGuiKey_Space;
    case SDL_SCANCODE_TAB: return ImGuiKey_Tab;
    case SDL_SCANCODE_BACKSPACE: return ImGuiKey_Backspace;
    case SDL_SCANCODE_DELETE: return ImGuiKey_Delete;
    case SDL_SCANCODE_HOME: return ImGuiKey_Home;
    case SDL_SCANCODE_END: return ImGuiKey_End;
    case SDL_SCANCODE_PAGEUP: return ImGuiKey_PageUp;
    case SDL_SCANCODE_PAGEDOWN: return ImGuiKey_PageDown;
    case SDL_SCANCODE_LSHIFT: return ImGuiKey_LeftShift;
    case SDL_SCANCODE_RSHIFT: return ImGuiKey_RightShift;
    case SDL_SCANCODE_LCTRL: return ImGuiKey_LeftCtrl;
    case SDL_SCANCODE_RCTRL: return ImGuiKey_RightCtrl;
    case SDL_SCANCODE_LGUI: return ImGuiKey_LeftSuper;
    case SDL_SCANCODE_RGUI: return ImGuiKey_RightSuper;
    case SDL_SCANCODE_A: return ImGuiKey_A;
    case SDL_SCANCODE_C: return ImGuiKey_C;
    case SDL_SCANCODE_V: return ImGuiKey_V;
    case SDL_SCANCODE_X: return ImGuiKey_X;
    case SDL_SCANCODE_Z: return ImGuiKey_Z;
    case SDL_SCANCODE_Q: return ImGuiKey_Q;  // previous tab
    case SDL_SCANCODE_E: return ImGuiKey_E;  // next tab
    default: return ImGuiKey_None;
    }
}

// By the button's label: A (Xbox, Switch) or Cross (PlayStation) confirms, B or Circle goes back - the
// bottom button on Xbox / PlayStation controllers, the right one on Nintendo's (owner 2026-11-16: it was
// the Nintendo layout on every controller, so B / Circle confirmed there).
static ImGuiKey key_from_pad(SDL_JoystickID pad, Uint8 b) {
    if (b == SDL_GAMEPAD_BUTTON_SOUTH || b == SDL_GAMEPAD_BUTTON_EAST) {
        SDL_Gamepad *gp = SDL_GetGamepadFromID(pad);
        SDL_GamepadButtonLabel l = gp ? SDL_GetGamepadButtonLabel(gp, (SDL_GamepadButton)b) : SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN;
        if (l == SDL_GAMEPAD_BUTTON_LABEL_A || l == SDL_GAMEPAD_BUTTON_LABEL_CROSS) return ImGuiKey_GamepadFaceDown;   // activate
        if (l == SDL_GAMEPAD_BUTTON_LABEL_B || l == SDL_GAMEPAD_BUTTON_LABEL_CIRCLE) return ImGuiKey_GamepadFaceRight; // back
        return b == SDL_GAMEPAD_BUTTON_SOUTH ? ImGuiKey_GamepadFaceDown : ImGuiKey_GamepadFaceRight;  // (unknown: bottom)
    }
    switch (b) {
    case SDL_GAMEPAD_BUTTON_NORTH: return ImGuiKey_GamepadFaceUp;
    case SDL_GAMEPAD_BUTTON_WEST: return ImGuiKey_GamepadFaceLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return ImGuiKey_GamepadDpadUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return ImGuiKey_GamepadDpadDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return ImGuiKey_GamepadDpadLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return ImGuiKey_GamepadDpadRight;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ImGuiKey_GamepadL1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ImGuiKey_GamepadR1;
    case SDL_GAMEPAD_BUTTON_START: return ImGuiKey_GamepadStart;
    case SDL_GAMEPAD_BUTTON_BACK: return ImGuiKey_GamepadBack;
    default: return ImGuiKey_None;
    }
}

// ---- software keyboard (runtime/hle/swkbd.c: the game's name entry etc.) --------------------------------------
// The game thread waits in menu_keyboard_run (re-presenting the last frame); this dialog takes the text: typed
// directly when the player last used a keyboard, an on-screen keyboard (d-pad + A, B deletes, Start / + OK) when
// they last used a controller.
static std::atomic<int> g_kbd{0};  // 1 open, 2 confirmed, 3 cancelled
static std::atomic<bool> g_last_pad{false};
static char g_kbd_text[96];
static int g_kbd_max = 8;
// A notice the game thread waits on in menu_notice_run, like the name entry (runtime/hle/applets.c: a system applet
// this version has nothing to show for)
static std::atomic<int> g_note{0};  // 1 shown, 2 closed
static char g_note_title[128], g_note_text[800];
// Player 2's controller (owner 2026-12-12), asked when the game wants two players (menu_p2_pick_run): 1 shown, 2 chosen,
// 3 cancelled
static std::atomic<int> g_pick{0};
static std::atomic<uint32_t> g_pick_ping{0};  // (menu_handle_event: a button pressed on a controller that isn't player 1's)
static char g_pick_choice[96];  // (the p2_device setting chosen: "keyboard" or a controller's - input_p2_pad_choice)
// Each player's controls (owner 2026-12-13), in place of the game's two-player screen (menu_two_controls_run): 1 shown, 2 closed
static std::atomic<int> g_ctl{0};
static bool g_ctl_coop;
static bool capturing() {
    return g_open.load() || g_kbd.load() == 1 || g_note.load() == 1 || g_pick.load() == 1 || g_ctl.load() == 1 || g_setup.load();
}
extern "C" bool input_pointer_visible(void);  // (runtime/hle/input.c: the game's menus, the pointer free)
// Draw the settings pointer in the overlay so it also appears in fullscreen.
static void sync_mouse_cursor(bool ui_active) {
    SDL_Window *mouse_window = SDL_GetMouseFocus();
    bool focused = mouse_window && mouse_window == SDL_GetKeyboardFocus();
    bool draw_cursor = focused && g_open.load() && !g_setup.load();
    if (draw_cursor && !g_draw_mouse_cursor.load()) {
        float x, y;
        SDL_GetMouseState(&x, &y);
        QEvent q = {};
        q.kind = QEvent::MOUSE_POS;
        q.x = x * g_pixel_density;
        q.y = y * g_pixel_density;
        push(q);
    }
    g_draw_mouse_cursor.store(draw_cursor);
    bool game_ptr = input_pointer_visible();  // (asked every frame: its CTOAD_LOG_MOUSE line in unfocused tests too)
    bool show = !focused || (ui_active && !draw_cursor) || (!ui_active && game_ptr);
    static int log_cursor = -1;
    if (log_cursor < 0) log_cursor = getenv("CTOAD_LOG_CURSOR") != NULL;
    static int last = -1;
    int state = (mouse_window != NULL) | focused << 1 | draw_cursor << 2 | show << 3 | ui_active << 4 |
                (mouse_window && SDL_GetWindowRelativeMouseMode(mouse_window)) << 5;
    if (log_cursor && state != last) {
        LOG("[cursor] mouse focus %d, focused %d, drawn %d, system %d, ui %d, relative %d\n", mouse_window != NULL, focused,
            draw_cursor, show, ui_active, mouse_window ? SDL_GetWindowRelativeMouseMode(mouse_window) : -1);
        last = state;
    }
    if (show == SDL_CursorVisible()) return;
    if (show) SDL_ShowCursor();
    else SDL_HideCursor();
}
// (frame interpolation's presenter, runtime/nvn/vulkan/device.c, draws the overlay without the render lock) nothing open
// that takes input or runs the menu's actions, and the overlay drawn once (ImGui uploads its fonts on the first frame)
static std::atomic<bool> g_drawn;
extern "C" bool menu_overlay_lockfree(void) { return !capturing() && (!menu_stats_visible() || g_drawn.load()); }
// The game gets no input while this is true (runtime/hle/input.c): menu or name entry up.
extern "C" bool menu_input_captured(void) { return capturing(); }

// The controller's two small middle buttons together (Create + Options, View + Menu, - and +) open and close the menu
// (owner 2026-12-09: not the PlayStation / Xbox button, it opens Steam). One always lands before the other, and alone it
// is the game's (+ pauses): each waits CHORD_NS before the game gets it; with the other pressed the game gets neither
// until both are let go. A shorter press reaches the game when it is let go, for TAP_NS.
static const uint64_t CHORD_NS = 70000000ull, TAP_NS = 50000000ull;
static struct { std::atomic<uint64_t> down[2], up[2]; std::atomic<bool> chord; } g_middle[2];  // (by player; 0: Back, 1: Start)
#include "../input_players.h"
static void middle_event(int player, int which, bool down) {
    auto &m = g_middle[player];
    (down ? m.down : m.up)[which].store(plat_now_ns());
    bool held[2];
    for (int i = 0; i < 2; i++) held[i] = m.down[i].load() > m.up[i].load();
    if (held[0] && held[1]) m.chord = true;
    else if (!held[0] && !held[1]) {
        if (m.chord.exchange(false)) for (int i = 0; i < 2; i++) m.down[i] = 0, m.up[i] = 0;  // (nor a late tap)
    }
}
static void middle_reset(void) {
    for (auto &m : g_middle) { m.chord = false; for (int i = 0; i < 2; i++) m.down[i] = 0, m.up[i] = 0; }
}
// A player's buttons for the game: `back` / `start`, the bits only those two buttons give.
extern "C" uint64_t menu_middle_buttons(int player, uint64_t b, uint64_t back, uint64_t start) {
    auto &m = g_middle[player != 0];
    const uint64_t now = plat_now_ns(), bits[2] = {back, start};
    for (int i = 0; i < 2; i++) {
        const uint64_t d = m.down[i].load(), u = m.up[i].load();
        if (m.chord.load() || (d > u && now < d + CHORD_NS)) b &= ~bits[i];
        else if (d <= u) {  // (let go)
            if (d && u - d < CHORD_NS && now < u + TAP_NS) b |= bits[i];
            else b &= ~bits[i];
        }
    }
    return b;
}

bool menu_handle_event(const SDL_Event *e) {
    rec_event(e);
    if (e->type == SDL_EVENT_DISPLAY_ADDED || e->type == SDL_EVENT_DISPLAY_REMOVED) {
        g_displays_dirty.store(true);
        g_want_window_apply.store(true);
    }
    static SDL_JoystickID back_pad, start_pad;
    static bool stick_down[4];
    if (e->type == SDL_EVENT_WINDOW_FOCUS_GAINED) g_app_unfocused = false;
    if (e->type == SDL_EVENT_WINDOW_FOCUS_LOST) {
        g_app_unfocused = true;  // (the audio's Mute in background)
        back_pad = start_pad = 0;
        middle_reset();
        for (bool &held : stick_down) held = false;
        if (capturing()) reset_menu_events();
        return false;  // also clear the game's input
    }
    if (e->type == SDL_EVENT_GAMEPAD_REMOVED) {
        if (back_pad == e->gdevice.which) back_pad = 0;
        if (start_pad == e->gdevice.which) start_pad = 0;
        middle_reset();
        if (capturing()) reset_menu_events();
        return false;
    }
    // Controls tab waiting for a new binding: it takes the press - in the menu and on the configuration page before the
    // game (g_setup: there the prompt waited for ever, it never got a key or a click - #40)
    if ((g_open.load() || g_setup.load()) && bind_capture_event(e)) return true;
    if (e->type == SDL_EVENT_KEY_DOWN) g_last_pad = false;
    if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) g_last_pad = true;
    if (g_kbd.load() == 1 && e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat) {  // Enter confirms, Esc cancels
        if (e->key.scancode == SDL_SCANCODE_RETURN || e->key.scancode == SDL_SCANCODE_KP_ENTER) { g_kbd = 2; return true; }
        if (e->key.scancode == SDL_SCANCODE_ESCAPE) { g_kbd = 3; return true; }
    }
    if (g_kbd.load() == 1 && e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e->gbutton.button == SDL_GAMEPAD_BUTTON_START) {
        g_kbd = 2;
        return true;
    }
    if (g_ctl.load() == 1 && e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat && e->key.scancode == SDL_SCANCODE_ESCAPE) {
        g_ctl = 2;  // (Esc: closed, as Continue)
        return true;
    }
    if (g_pick.load() == 1 && e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat && e->key.scancode == SDL_SCANCODE_ESCAPE) {
        g_pick = 3;  // (Esc: cancelled - one player)
        return true;
    }
    if (g_note.load() == 1 && e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat &&  // Enter / Space / Esc: OK
        (e->key.scancode == SDL_SCANCODE_RETURN || e->key.scancode == SDL_SCANCODE_KP_ENTER ||
         e->key.scancode == SDL_SCANCODE_SPACE || e->key.scancode == SDL_SCANCODE_ESCAPE)) {
        g_note = 2;
        return true;
    }
    // typing (a text field, the on-screen keyboard, the name entry): keys are text, not menu shortcuts
    bool typing = g_kbd.load() == 1 || (g_open.load() && g_text_busy.load());
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
        if (!e->key.repeat && !g_setup.load() && (e->key.scancode == SDL_SCANCODE_F1 ||
                                                  (e->key.scancode == SDL_SCANCODE_ESCAPE && !g_open.load()))) {
            if (!typing) set_open(!g_open.load());
            return true;
        }
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F11 ||
                               (e->key.scancode == SDL_SCANCODE_RETURN && (e->key.mod & (SDL_KMOD_ALT | SDL_KMOD_GUI))) ||
                               (e->key.scancode == SDL_SCANCODE_F && (e->key.mod & SDL_KMOD_GUI) && (e->key.mod & SDL_KMOD_CTRL)))) {
            g_settings.window_mode = g_settings.window_mode == WINDOWED ? g_last_fullscreen.load() : WINDOWED;
            g_want_window_apply.store(true);
            settings_save();
            return true;
        }
        /* fallthrough */
    case SDL_EVENT_KEY_UP: {
        if (!capturing()) return false;
        bool down = e->type == SDL_EVENT_KEY_DOWN;
        if (down && e->key.repeat) return true;  // ImGui owns key repeat and text has its own events.
        ImGuiKey k = key_from_scancode(e->key.scancode);
        if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        return true;
    }
    case SDL_EVENT_TEXT_INPUT:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::TEXT; strlcpy(q.text, e->text.text, sizeof q.text); push(q); }
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        bool down = e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        bool chord = back_pad && back_pad == start_pad;
        SDL_JoystickID pad = e->gbutton.which;
        {   // (diagnosis 2026-11-21, the handheld PC: L / R stepped twice now and then, the menu opened on its last option)
            // the first few hundred button events while a menu is open or opening, with the controller they came from
            static int nlog;
            if (nlog < 400 && (capturing() || e->gbutton.button == SDL_GAMEPAD_BUTTON_BACK || e->gbutton.button == SDL_GAMEPAD_BUTTON_START ||
                               e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE)) {
                nlog++;
                LOG("[menukey] %s button %d pad %u \"%s\" %04x:%04x t=%llu ms\n", down ? "down" : "up", e->gbutton.button, (unsigned)pad,
                    SDL_GetGamepadNameForID(pad) ? SDL_GetGamepadNameForID(pad) : "?", SDL_GetGamepadVendorForID(pad),
                    SDL_GetGamepadProductForID(pad), (unsigned long long)(e->gbutton.timestamp / 1000000));
            }
        }
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_BACK && (down || back_pad == pad)) back_pad = down ? pad : 0;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_START && (down || start_pad == pad)) start_pad = down ? pad : 0;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_BACK || e->gbutton.button == SDL_GAMEPAD_BUTTON_START)
            middle_event(pad == input_p2_id(), e->gbutton.button == SDL_GAMEPAD_BUTTON_START, down);
        if (down && !typing && !g_setup.load() && !chord && back_pad && back_pad == start_pad) {
            set_open(!g_open.load());
            return true;
        }
        if (g_pick.load() == 1 && input_primary_id() && pad != input_primary_id()) {
            if (down) g_pick_ping = pad;  // (player 2's window: another controller pressed - it comes up there)
            return true;
        }
        if (!capturing()) return false;
        ImGuiKey k = key_from_pad(e->gbutton.which, e->gbutton.button);
        if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        float v = e->gaxis.value / 32767.0f;
        QEvent q = {};
        q.kind = QEvent::ANALOG;
        bool active = capturing();
        if (g_pick.load() == 1 && input_primary_id() && e->gaxis.which != input_primary_id()) return true;  // (as its buttons)
        auto direction = [&](int i, ImGuiKey key, float amount) {
            stick_down[i] = amount > (stick_down[i] ? 0.35f : 0.55f);
            if (active) { q.key = key; q.value = stick_down[i] ? amount : 0; push(q); }
        };
        switch (e->gaxis.axis) {
        case SDL_GAMEPAD_AXIS_LEFTX:
            direction(0, ImGuiKey_GamepadLStickLeft, -v);
            direction(1, ImGuiKey_GamepadLStickRight, v);
            break;
        case SDL_GAMEPAD_AXIS_LEFTY:
            direction(2, ImGuiKey_GamepadLStickUp, -v);
            direction(3, ImGuiKey_GamepadLStickDown, v);
            break;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: if (active) { q.key = ImGuiKey_GamepadL2; q.value = v; push(q); } break;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: if (active) { q.key = ImGuiKey_GamepadR2; q.value = v; push(q); } break;
        default: break;
        }
        return active;
    }
    case SDL_EVENT_MOUSE_MOTION: {
        bool ui_active = capturing();
        sync_mouse_cursor(ui_active);
        if (!ui_active) return false;
        { QEvent q = {}; q.kind = QEvent::MOUSE_POS; q.x = e->motion.x * g_pixel_density; q.y = e->motion.y * g_pixel_density; push(q); }
        return true;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
        if (!capturing()) return false;
        {
            QEvent q = {};
            q.kind = QEvent::MOUSE_BUTTON;
            q.button = e->button.button == SDL_BUTTON_LEFT ? 0 : e->button.button == SDL_BUTTON_RIGHT ? 1 : 2;
            q.down = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            push(q);
        }
        return true;
    case SDL_EVENT_MOUSE_WHEEL:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::WHEEL; q.x = e->wheel.x; q.y = e->wheel.y; push(q); }
        return true;
    default:
        return false;
    }
}

void menu_request_window_apply(void) { g_want_window_apply.store(true); }

// The window's display's own modes (event thread; the Display tab lists them): sizes (largest first) and refresh rates
// (w, h: SDL's size in the desktop's points - what windows and modes are set by; pw, ph: the screen's pixels, shown -
// a 2560 x 1600 screen at 166% is 1536 x 960 points; owner 2026-12-06)
struct ModeSize { int w, h, pw, ph; };
static std::vector<ModeSize> g_mode_sizes;
static std::vector<int> g_mode_rates;
static ModeSize g_desktop_size;
static int g_desktop_rate;
static void refresh_modes(SDL_Window *w) {
    static SDL_DisplayID last;
    SDL_DisplayID d = SDL_GetDisplayForWindow(w);
    if (!d || (d == last && !g_mode_sizes.empty())) return;
    last = d;
    int n = 0;
    SDL_DisplayMode **modes = SDL_GetFullscreenDisplayModes(d, &n);
    std::vector<ModeSize> sizes;
    std::vector<int> rates;
    for (int i = 0; modes && i < n; i++) {
        bool have = false;
        for (const ModeSize &m : sizes) have = have || (m.w == modes[i]->w && m.h == modes[i]->h);
        float pd = modes[i]->pixel_density > 0 ? modes[i]->pixel_density : 1;
        if (!have && modes[i]->w * pd >= 640 && modes[i]->h * pd >= 480)
            sizes.push_back({modes[i]->w, modes[i]->h, (int)lroundf(modes[i]->w * pd), (int)lroundf(modes[i]->h * pd)});
        int r = (int)(modes[i]->refresh_rate + 0.5f);
        if (r >= 24 && std::find(rates.begin(), rates.end(), r) == rates.end()) rates.push_back(r);
    }
    SDL_free(modes);
    std::sort(rates.begin(), rates.end());
    const SDL_DisplayMode *dm = SDL_GetDesktopDisplayMode(d);
    pthread_mutex_lock(&g_displays_mutex);
    g_mode_sizes.swap(sizes);
    g_mode_rates.swap(rates);
    float dpd = dm && dm->pixel_density > 0 ? dm->pixel_density : 1;
    g_desktop_size = dm ? ModeSize{dm->w, dm->h, (int)lroundf(dm->w * dpd), (int)lroundf(dm->h * dpd)} : ModeSize{0, 0, 0, 0};
    g_desktop_rate = dm ? (int)(dm->refresh_rate + 0.5f) : 0;
    pthread_mutex_unlock(&g_displays_mutex);
}

// Auto refresh rate (exclusive fullscreen): the highest rate this size offers that is a whole multiple of the frame
// rate (60 FPS: 60 / 120 / 180 / 240 Hz; 90: 90 / 180), so every frame stays on screen equally long; the desktop's when
// there is none. 60 FPS on the desktop's 144 Hz alternated 2 and 3 refreshes a frame, and with On / Adaptive VSync (FIFO)
// that judder held the game back (owner's PC, 2026-11-15: 102 images held in ~85 s at 144 Hz).
static float smooth_rate(SDL_DisplayID d, int w, int h, float desktop_hz) {
    int fps = settings_game_hz();
    int n = 0;
    float best = 0;
    SDL_DisplayMode **modes = SDL_GetFullscreenDisplayModes(d, &n);
    for (int i = 0; modes && i < n; i++) {
        if (modes[i]->w != w || modes[i]->h != h) continue;
        float r = modes[i]->refresh_rate;
        int k = (int)(r / fps + 0.5f);
        if (k >= 1 && fabsf(r - (float)(k * fps)) < 0.6f && r > best) best = r;
    }
    SDL_free(modes);
    return best > 0 ? best : desktop_hz;
}

// (the DLC's folder, asked for by the Game page: dlc_rows)
static std::atomic<bool> g_want_dlc_dialog{false};
static void SDLCALL picked_dlc(void *, const char *const *files, int) {
    if (files && files[0]) dlc_add(files[0]);
}
void menu_apply_window_requests(void *win) {
    SDL_Window *w = (SDL_Window *)win;
    refresh_displays();
    refresh_modes(w);
    g_pixel_density = SDL_GetWindowPixelDensity(w);
    if (g_want_dlc_dialog.exchange(false)) SDL_ShowOpenFolderDialog(picked_dlc, NULL, w, NULL, false);
    if (const char *t = getenv("CTOAD_DLC_ADD_TEST")) {  // (tests) that folder, as if picked; =then the restart (CTOAD_DLC_RESTART_TEST)
        static bool once, again;  // (the game running for a few seconds first)
        static int calls;
        if (!once && ++calls > 200) once = true, dlc_add(t);
        if (!again && getenv("CTOAD_DLC_RESTART_TEST") && dlc_state(NULL) == DLC_RESTART) again = true, dlc_restart();
    }
    static bool text_input;
    // Text input only while a text field is being typed into (ui_text_busy) - not whenever the menu is open: in Steam's
    // Gaming Mode turning it on pops up Steam's keyboard over the game (at the start, with the configuration page open).
    extern bool ui_text_busy(void);
    bool want_text = ui_text_busy();
    sync_mouse_cursor(capturing());
    if (want_text != text_input) {
        if (want_text) SDL_StartTextInput(w);
        else SDL_StopTextInput(w);
        text_input = want_text;
    }
    static bool first = true;
    bool apply = g_want_window_apply.exchange(false) ||
                 (first && !getenv("CTOAD_WINDOW") && !getenv("CTOAD_HIDDEN"));
    first = false;
    if (!apply) return;

    int mode = g_settings.window_mode;
    int height = g_settings.display_h, width_set = g_settings.display_w;
    SDL_DisplayID display = SDL_GetDisplayForWindow(w);
    SDL_DisplayID target = 0;
    pthread_mutex_lock(&g_displays_mutex);
    if (g_settings.monitor > 0) {
        target = g_settings.monitor < (int)g_displays.size() ? g_displays[g_settings.monitor].id : SDL_GetPrimaryDisplay();
    }
    pthread_mutex_unlock(&g_displays_mutex);
    if (target && target != display) {
        if (!SDL_SetWindowFullscreen(w, false) || !SDL_SetWindowFullscreenMode(w, NULL) || !SDL_SyncWindow(w) ||
            !SDL_SetWindowPosition(w, SDL_WINDOWPOS_CENTERED_DISPLAY(target), SDL_WINDOWPOS_CENTERED_DISPLAY(target)) ||
            !SDL_SyncWindow(w)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO, "Could not move the game to the selected display: %s", SDL_GetError());
            return;
        }
        display = SDL_GetDisplayForWindow(w);
        SDL_Log("Game display: %s", SDL_GetDisplayName(display));
    }
    const SDL_DisplayMode *desktop = SDL_GetDesktopDisplayMode(display);
    bool applied;
    if (mode == WINDOWED) {
        applied = SDL_SetWindowFullscreen(w, false) && SDL_SetWindowFullscreenMode(w, NULL);
        // Display resolution: a size picked - the window's own size before it is kept; back to Desktop, the window
        // returns to it (it stayed at the picked size: owner 2026-12-06). A size saved from an earlier session: the
        // start size it replaced is the one kept.
        static int free_w, free_h;
        if (applied && height) {
            if (!free_w) SDL_GetWindowSize(w, &free_w, &free_h);
            applied = SDL_SetWindowSize(w, width_set, height);
        } else if (applied && free_w > 0) {
            applied = SDL_SetWindowSize(w, free_w, free_h);
            free_w = free_h = 0;
        }
    } else {
        g_last_fullscreen.store(mode);
        SDL_DisplayMode selected;
        const SDL_DisplayMode *exclusive = NULL;
        if (mode == EXCLUSIVE_FULLSCREEN && desktop) {
            int width = height ? width_set : desktop->w;
            int lines = height ? height : desktop->h;
            float hz = g_settings.refresh_rate > 0 ? (float)g_settings.refresh_rate : desktop->refresh_rate;
            if (g_settings.refresh_rate == 0) hz = smooth_rate(display, width, lines, desktop->refresh_rate);
            // Desktop: the monitor's own pixels. With display scaling (Wayland 166%: desktop 1536 x 960 at density 1.67)
            // the closest to the desktop's size in points was the scaled mode, and the game rendered at 1536 x 864 under
            // a label of 2560 x 1600 (owner 2026-12-08); the mode of the desktop's pixel size at density 1 instead
            float dpd = desktop->pixel_density > 0 ? desktop->pixel_density : 1;
            if (!height && dpd != 1 &&
                SDL_GetClosestFullscreenDisplayMode(display, (int)lroundf(desktop->w * dpd), (int)lroundf(desktop->h * dpd), hz,
                                                    false, &selected))
                exclusive = &selected;
            else if (SDL_GetClosestFullscreenDisplayMode(display, width, lines, hz, true, &selected)) exclusive = &selected;
        }
        applied = (mode != EXCLUSIVE_FULLSCREEN || exclusive) &&
                  SDL_SetWindowFullscreenMode(w, exclusive) && SDL_SetWindowFullscreen(w, true);
        if (!applied && mode == EXCLUSIVE_FULLSCREEN) {
            SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO, "Exclusive fullscreen unavailable: %s. Using borderless.", SDL_GetError());
            applied = SDL_SetWindowFullscreenMode(w, NULL) && SDL_SetWindowFullscreen(w, true);
            if (applied) {
                g_last_fullscreen.store(BORDERLESS);
                g_settings.window_mode = BORDERLESS;
                settings_save();
            }
        }
    }
    if (!applied) SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO, "Could not apply display settings: %s", SDL_GetError());
}

// ------------------------------------------------------------------ render thread
static bool g_inited;
static ImGuiContext *g_ctx;  // ours (another UI would have its own context)
static ImFont *g_font, *g_font_big;
static ImFont *g_menu_font, *g_menu_font_big;  // the menu window (Roboto Medium); everything else keeps g_font
static int g_tab, g_tab_request = -2;  // (-2: no request; -1 is the Prelaunch tab)
static int g_focus_tab = -99;  // put the nav cursor on this tab next frame (-100: the selected one; -99: none)
static int g_focus_frames;
static bool g_sidebar_focused;  // the controller / keyboard cursor is on the sidebar (B there closes the menu)
static bool g_sidebar_was;      // ... the frame before (B / Esc: ImGui's own cancel drops the focus before the menu looks)

// The menu opening: the controller's cursor starts on the first tab the first time in a session,
// later on the tab that's selected
void menu_tabs_focus(bool first_tab) { g_focus_tab = first_tab ? -1 : -100, g_focus_frames = 0; }
int g_tab_request_ext = -1;

// The look (theme.h): deep sky blue, white text, pipe green as the accent, gold for changed values; rounded corners as
// the installer's card; tabs are plain words with a green line under the selected one (tabs_body draws it).
Theme g_theme = THEME_DEFAULTS;
// Captain Toad (owner 2026-12-04: the menu like the game's own): the course book - cream pages, brown ink, the cover's
// red, the gold of its title, and the game's blue for the cursor (its selection brackets)
static void theme_captain_toad(void) {
    Theme &t = g_theme;
    t.Panel = THEME_RGB(246, 236, 214, 1);        // the page
    t.Sidebar = THEME_RGB(236, 222, 194, 1);      // the tab bar, the description card
    t.Surface = THEME_RGB(255, 249, 236, 1);      // rows, fields, buttons: a lighter paper
    t.SurfaceHover = THEME_RGB(255, 241, 204, 1);
    t.Accent = THEME_RGB(245, 184, 28, 1);        // the title's gold: value boxes, the primary button
    t.AccentRest = THEME_RGB(228, 210, 172, 1);
    t.Box = THEME_RGB(240, 227, 201, 1);
    t.BoxHot = THEME_RGB(250, 214, 112, 1);
    t.AccentHot = THEME_RGB(248, 198, 64, 1);
    t.AccentTint = THEME_RGB(170, 30, 36, 0.14f);  // the selected tab: the cover's red, faint
    t.AccentDeep = THEME_RGB(218, 196, 156, 1);
    t.AccentSoft = THEME_RGB(176, 32, 38, 1);     // a value that isn't the default: the cover's red
    t.Gold = THEME_RGB(28, 155, 239, 1);          // the cursor: the game's blue brackets
    t.Text = THEME_RGB(74, 47, 29, 1);            // brown ink
    t.TextDim = THEME_RGB(138, 106, 78, 1);
    t.TextOff = THEME_RGB(188, 165, 136, 1);
    t.Line = THEME_RGB(74, 47, 29, 0.16f);
    t.Warn = THEME_RGB(217, 120, 30, 1);
    t.Tint = THEME_RGB(74, 47, 29, 1);
    t.Cover = THEME_RGB(166, 28, 36, 1);          // the book's red cover: the tab bar
    t.CoverText = THEME_RGB(255, 236, 196, 1);
    t.light = true;
}

// The in-game menu (owner 2026-12-06: the HTML / CSS mockup "Options - Audio Menu-updated.html", theme.h g_ov):
// black, grey text, the gold accent. The book of 2026-12-04 (dividers, pages, the page turn) is gone; the live
// picture and the zoom into it stay (owner: the picture at the bottom right).
bool g_ov;
static bool overlay_mode(void) { return game_is_captain_toad() || g_setup.load(); }  // (the start pages too, setup.mm: no game is loaded yet)
// CTOAD_SOUND_LOG=1 (owner 2026-12-11, choosing the DualSense speaker's sounds): the sounds the game plays, the most
// recent first, top left. "#n" is the order each was first heard in (the log's "[sound] #n" line); xN, times started;
// "held", a sound the game holds (loops) while something lasts. White: in the last 1.5 s; then fading to grey.
static void sound_log_overlay(float scale) {
    static char names[24][64];
    static int numbers[24], counts[24];
    static bool holds[24];
    static double ago[24];
    int n = ct_sounds_recent(names, numbers, counts, holds, ago, 24);
    float margin = 16 * scale;
    ImGui::SetNextWindowPos(ImVec2(margin, margin), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.7f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 1));
    ImGui::Begin("##sounds", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                       ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::PushFont(g_menu_font);
    ImGui::SetWindowFontScale(0.8f);
    if (!n) ImGui::TextUnformatted("Sounds: none yet");
    for (int i = 0; i < n; i++) {
        float t = ago[i] < 1.5 ? 1.0f : ago[i] > 10 ? 0.45f : 1.0f - 0.55f * (float)((ago[i] - 1.5) / 8.5);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(t, t, ago[i] < 1.5 ? 0.55f : t, 1));
        ImGui::Text("#%-4d %s  x%d%s", numbers[i], names[i], counts[i], holds[i] ? "  held" : "");
        ImGui::PopStyleColor();
    }
    ImGui::PopFont();
    ImGui::End();
    ImGui::PopStyleColor();
}

static void theme_overlay(void) {
    Theme &t = g_theme;
    t.Panel = THEME_RGB(0, 0, 0, 1);              // --bg
    t.Sidebar = THEME_RGB(18, 19, 21, 1);         // dropdown lists, cards
    t.Surface = THEME_RGB(29, 30, 33, 1);         // fields, buttons (.category-tab's dark)
    t.SurfaceHover = THEME_RGB(50, 52, 56, 1);
    t.Accent = THEME_RGB(245, 184, 28, 1);        // --accent
    t.AccentRest = THEME_RGB(90, 60, 40, 1);
    t.Box = THEME_RGB(29, 30, 33, 1);
    t.BoxHot = THEME_RGB(60, 40, 26, 1);
    t.AccentHot = THEME_RGB(255, 210, 77, 1);     // --accent-bright
    t.AccentTint = THEME_RGB(245, 184, 28, 0.22f);  // --accent-soft
    t.AccentDeep = THEME_RGB(40, 41, 45, 1);
    t.AccentSoft = THEME_RGB(255, 210, 77, 1);
    t.Gold = THEME_RGB(245, 184, 28, 1);          // the cursor: the accent
    t.Text = THEME_RGB(229, 229, 229, 1);         // --text-main
    t.TextDim = THEME_RGB(154, 156, 161, 1);      // --text-muted
    t.TextOff = THEME_RGB(110, 112, 117, 1);
    t.Line = THEME_RGB(255, 255, 255, 0.14f);     // --line-subtle
    t.Warn = THEME_RGB(224, 154, 43, 1);
    t.Tint = THEME_RGB(255, 255, 255, 1);
    t.Cover = THEME_RGB(0, 0, 0, 1);
    t.CoverText = THEME_RGB(167, 169, 173, 1);
    t.light = false;
}

static void style_colors(void);
static void style_init(void) {
    theme_captain_toad();
    ImGuiStyle &s = ImGui::GetStyle();
    ImGui::StyleColorsDark();
    s.WindowRounding = 16; s.FrameRounding = 8; s.GrabRounding = 8; s.TabRounding = 0; s.ChildRounding = 10;
    s.PopupRounding = 12; s.ScrollbarRounding = 8;
    s.WindowPadding = ImVec2(28, 24); s.FramePadding = ImVec2(16, 9); s.ItemSpacing = ImVec2(14, 12);
    s.WindowBorderSize = 1; s.ScrollbarSize = 12; s.TabBarBorderSize = 0;
    style_colors();
}
// the style's colours from g_theme (the start page's, or the in-game menu's: menu_render switches them)
static void style_colors(void) {
    ImGuiStyle &s = ImGui::GetStyle();
    ImVec4 *c = s.Colors, none(0, 0, 0, 0);
    // (the menu window: nearly opaque charcoal - see-through, the game's own menu showed through behind the rows, its
    // white plates reading as text running into them)
    c[ImGuiCol_WindowBg] = kPanelV;
    c[ImGuiCol_ChildBg] = none;
    c[ImGuiCol_PopupBg] = ImVec4(kPanelV.x, kPanelV.y, kPanelV.z, 0.99f);
    c[ImGuiCol_Border] = kLineV;
    c[ImGuiCol_Text] = kTextV;
    c[ImGuiCol_TextDisabled] = kTextDimV;
    c[ImGuiCol_FrameBg] = c[ImGuiCol_Button] = c[ImGuiCol_Header] = c[ImGuiCol_TableHeaderBg] = kSurfaceV;
    c[ImGuiCol_FrameBgHovered] = c[ImGuiCol_ButtonHovered] = c[ImGuiCol_HeaderHovered] = kSurfaceHoverV;
    c[ImGuiCol_FrameBgActive] = c[ImGuiCol_ButtonActive] = c[ImGuiCol_HeaderActive] = kAccentDeepV;
    c[ImGuiCol_PlotHistogram] = kAccentV;  // (progress bars)
    c[ImGuiCol_Tab] = c[ImGuiCol_TabSelected] = c[ImGuiCol_TabSelectedOverline] = none;
    c[ImGuiCol_TabDimmed] = c[ImGuiCol_TabDimmedSelected] = c[ImGuiCol_TabDimmedSelectedOverline] = none;
    c[ImGuiCol_TabHovered] = theme_tint(0.06f);
    c[ImGuiCol_CheckMark] = c[ImGuiCol_SliderGrabActive] = c[ImGuiCol_ScrollbarGrabActive] = kTextV;
    c[ImGuiCol_NavCursor] = kGoldV;  // (the controller / keyboard cursor: a coin-gold outline)
    c[ImGuiCol_SliderGrab] = theme_tint(0.75f);
    c[ImGuiCol_Separator] = kLineV;
    c[ImGuiCol_TableRowBg] = none;
    c[ImGuiCol_TableRowBgAlt] = theme_tint(0.03f);
    c[ImGuiCol_ScrollbarBg] = none;
    c[ImGuiCol_ScrollbarGrab] = theme_tint(0.14f);
    c[ImGuiCol_ScrollbarGrabHovered] = theme_tint(0.22f);
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = c[ImGuiCol_WindowBg];
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.45f);
}


static ImFont *g_font_digits;  // 0-9 and %, large: the installer's percentage (setup.mm)
ImFont *menu_font_digits(void) { return g_font_digits ? g_font_digits : g_menu_font_big; }
// The fonts: the menu's and the overlays', each with the menu language's own script merged in (Korean, Chinese).
// Again when the menu's language changes (menu_render: the atlas rebuilt, its texture uploaded again).
static void load_fonts(void) {
    ImGuiIO &io = ImGui::GetIO();
    io.Fonts->Clear();
    g_font = g_font_big = g_menu_font = g_menu_font_big = g_font_digits = NULL;
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    // The menu in another language (runtime/ui/i18n.h): its script merged into each font right after that font (ImGui
    // merges into the last one added) - only the characters its translation uses (a few hundred Hangul syllables, not
    // all 11,172: the atlas stays small). Malgun Gothic on Windows; Steam's Go Noto Kurrent on Linux.
    static ImVector<ImWchar> xranges;
    static char xfont[600];
    xranges.clear(), xfont[0] = 0;  // (again: the language changed)
    const bool cjk = !strcmp(i18n_lang(), "ko") || !strcmp(i18n_lang(), "zh-CN") || !strcmp(i18n_lang(), "ja");
    if (const char *all = cjk ? i18n_all_text() : NULL) {  // (the others: Latin-1, already in the fonts)
        ImFontGlyphRangesBuilder b;
        b.AddRanges(io.Fonts->GetGlyphRangesDefault());
        b.AddText(all);
        b.AddText("\xed\x95\x9c\xea\xb5\xad\xec\x96\xb4");  // (the language's own name in the menu)
        b.BuildRanges(&xranges);
        char steam1[600] = "", steam2[600] = "";
        if (const char *home = getenv("HOME")) {
            snprintf(steam1, sizeof steam1, "%s/.local/share/Steam/clientui/fonts/GoNotoKurrent-Regular.ttf", home);
            snprintf(steam2, sizeof steam2, "%s/.steam/steam/clientui/fonts/GoNotoKurrent-Regular.ttf", home);
        }
        // CJK translation fonts follow the menu language (Chinese needs a Han font, Hangul fonts lack the glyphs)
        const char *cands[8];
        int nc = 0;
        if (!strcmp(i18n_lang(), "zh-CN")) {
            cands[nc++] = "C:/Windows/Fonts/msyh.ttc";
            cands[nc++] = "C:/Windows/Fonts/simhei.ttf";
            cands[nc++] = steam1;
            cands[nc++] = steam2;
            cands[nc++] = "/usr/share/fonts/noto/NotoSansCJK-Regular.ttc";
            cands[nc++] = "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc";
            cands[nc++] = "/usr/share/fonts/google-noto-sans-cjk-fonts/NotoSansCJK-Regular.ttc";
        } else if (!strcmp(i18n_lang(), "ja")) {  // (Noto Sans CJK's first face is the Japanese one)
            cands[nc++] = "C:/Windows/Fonts/meiryo.ttc";
            cands[nc++] = "C:/Windows/Fonts/YuGothM.ttc";
            cands[nc++] = "C:/Windows/Fonts/msgothic.ttc";
            cands[nc++] = "/usr/share/fonts/google-noto-sans-cjk-fonts/NotoSansCJK-Regular.ttc";
            cands[nc++] = "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc";
            cands[nc++] = "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc";
            cands[nc++] = steam1;
            cands[nc++] = steam2;
        } else {
            cands[nc++] = "C:/Windows/Fonts/malgun.ttf";
            cands[nc++] = steam1;
            cands[nc++] = steam2;
            cands[nc++] = "/usr/share/fonts/nanum/NanumGothic.ttf";
            cands[nc++] = "/usr/share/fonts/truetype/nanum/NanumGothic.ttf";
            cands[nc++] = "/System/Library/Fonts/AppleSDGothicNeo.ttc";
            cands[nc++] = "/usr/share/fonts/google-noto-sans-cjk-fonts/NotoSansCJK-Regular.ttc";
        }
        for (int ci = 0; ci < nc; ci++) {
            const char *p = cands[ci];
            if (!p || !*p) continue;
            if (FILE *f = fopen(p, "rb")) { fclose(f); snprintf(xfont, sizeof xfont, "%s", p); break; }
        }
        if (xfont[0]) LOG("[i18n] menu font for %s: %s\n", i18n_lang(), xfont);
    }
    auto merge = [&](float px) {
        if (!xfont[0]) return;
        ImFontConfig m = cfg;
        m.MergeMode = true;
        m.OversampleH = 1;
        io.Fonts->AddFontFromFileTTF(xfont, px, &m, xranges.Data);
    };
    const char *paths[] = {"/System/Library/Fonts/Avenir Next.ttc", "/System/Library/Fonts/Helvetica.ttc",
                           "C:/Windows/Fonts/segoeui.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                           "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf"};
    for (const char *p : paths) {
        if (FILE *f = fopen(p, "rb")) fclose(f);  // a missing file is an assertion in ImGui, not a NULL return
        else continue;
        if (!g_font) { g_font = io.Fonts->AddFontFromFileTTF(p, 34, &cfg); if (g_font) merge(34); }
        if (g_font && !g_font_big) {
            ImFontConfig b = cfg; b.FontNo = 0;
            g_font_big = io.Fonts->AddFontFromFileTTF(p, 56, &b);
            if (g_font_big) merge(56);
        }
    }
    // the menu window itself: Roboto Medium (third_party/imgui/misc/fonts, Apache 2.0); the FPS counter, overlays and
    // on-screen keyboard keep the fonts above
    char menu_font[1024];
    if (const char *f = getenv("CTOAD_MENU_FONT")) strlcpy(menu_font, f, sizeof menu_font);  // (test) another face
    if (getenv("CTOAD_MENU_FONT") ||
        rt_resource("Roboto-Medium.ttf", "third_party/imgui/misc/fonts/Roboto-Medium.ttf", menu_font, sizeof menu_font)) {
        g_menu_font = io.Fonts->AddFontFromFileTTF(menu_font, 36, &cfg);
        if (g_menu_font) merge(36);
        g_menu_font_big = io.Fonts->AddFontFromFileTTF(menu_font, 58, &cfg);
        if (g_menu_font_big) merge(58);
        static const ImWchar digits[] = {'%', '%', '0', '9', 0};
        g_font_digits = io.Fonts->AddFontFromFileTTF(menu_font, 140, &cfg, digits);
    }
    if (!g_font) g_font = io.Fonts->AddFontDefault();
    if (!g_font_big) g_font_big = g_font;
    if (!g_menu_font || !g_menu_font_big) g_menu_font = g_font, g_menu_font_big = g_font_big;
}

#ifdef __APPLE__
static void init(id<MTLDevice> dev) {
#else
static void init(void) {
#endif
    IMGUI_CHECKVERSION();
    g_ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.KeyRepeatDelay = 0.45f;
    io.KeyRepeatRate = 0.10f;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.IniFilename = NULL;
    load_fonts();
    style_init();
#ifdef __APPLE__
    ImGui_ImplMetal_Init(dev);
#else
    vk_imgui_backend_init();
#endif
    g_inited = true;
}

static void drain_events(ImGuiIO &io) {
    pthread_mutex_lock(&q_lock);
    std::vector<QEvent> ev;
    ev.swap(q_events);
    pthread_mutex_unlock(&q_lock);
    g_rec_frame.store(ImGui::GetFrameCount());
    for (const QEvent &q : ev) {
        if (g_rec.load()) switch (q.kind) {  // (the menu recorder: what reached the menu this frame)
        case QEvent::KEY: menu_rec("  menu gets %s %s", ImGui::GetKeyName(q.key), q.down ? "down" : "up"); break;
        case QEvent::ANALOG: menu_rec("  menu gets %s %.2f", ImGui::GetKeyName(q.key), q.value); break;
        case QEvent::MOUSE_BUTTON: menu_rec("  menu gets mouse button %d %s", q.button, q.down ? "down" : "up"); break;
        case QEvent::WHEEL: menu_rec("  menu gets wheel %.1f,%.1f", q.x, q.y); break;
        case QEvent::RESET: menu_rec("  menu input reset"); break;
        default: break;
        }
        switch (q.kind) {
        case QEvent::KEY: io.AddKeyEvent(q.key, q.down); break;
        case QEvent::ANALOG: io.AddKeyAnalogEvent(q.key, q.value > 0.1f, q.value); break;
        case QEvent::MOUSE_POS: io.AddMousePosEvent(q.x, q.y); break;
        case QEvent::MOUSE_BUTTON: io.AddMouseButtonEvent(q.button, q.down); break;
        case QEvent::WHEEL: io.AddMouseWheelEvent(q.x, q.y); break;
        case QEvent::TEXT: io.AddInputCharactersUTF8(q.text); break;
        case QEvent::RESET: io.ClearEventsQueue(); io.ClearInputKeys(); io.ClearInputMouse(); break;
        }
    }
}

// Section header: in the accent, capitals, as the option rows' sections (option_rows.mm opt_section).
static void header(const char *t) {
    t = tr(t);
    char up[96];
    snprintf(up, sizeof up, "%s", t);
    tr_upper(up);
    ImGui::Dummy(ImVec2(0, 4));
    ImGui::TextColored(kTextDimV, "%s", up);
    ImGui::Separator();
    ImGui::Spacing();
}

static void hint(const char *t) {
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("%s", tr(t));
    ImGui::PopTextWrapPos();
}

// A row with a label on the left and a choice of options on the right (dpad left/right cycles).
// reserve: room kept free right of the combo (a button on the same line)
static bool choice(const char *label, int *value, const char *const *names, int n, float reserve = 0) {
    ImGui::PushID(label);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(tr(label));
    ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.45f);
    bool changed = false;
    ImGui::SetNextItemWidth(reserve > 0 ? -reserve : -1);
    if (ImGui::BeginCombo("##c", tr(names[*value]))) {
        for (int i = 0; i < n; i++) {
            ImGui::PushID(i);
            if (ImGui::Selectable(tr(names[i]), i == *value)) { *value = i; changed = true; }
            ImGui::PopID();
            if (i == *value) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemFocused() && !ImGui::IsPopupOpen("##c")) {
        for (ImGuiKey k : {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadLStickLeft,
                           ImGuiKey_GamepadLStickRight, ImGuiKey_LeftArrow, ImGuiKey_RightArrow})
            ImGui::SetKeyOwner(k, ImGui::GetItemID());  // (left / right are the row's: no sideways jump to a tab)
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight) || ImGui::IsKeyPressed(ImGuiKey_RightArrow)) {
            *value = (*value + 1) % n; changed = true;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft) || ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) {
            *value = (*value + n - 1) % n; changed = true;
        }
    }
    ImGui::PopID();
    if (const OptionNote *note = option_note(label)) {  // (the recommendation, plain English: option_notes.h)
        ImGui::PushTextWrapPos(0);
        ImGui::TextDisabled("%s %s", tr("Recommended:"), tr(note->recommended));
        ImGui::PopTextWrapPos();
    }
    return changed;
}

static bool toggle(const char *label, bool *v) {
    const char *names[] = {"Off", "On"};
    int i = *v;
    bool ch = choice(label, &i, names, 2);
    *v = i;
    return ch;
}

// A row with a label on the left and a slider on the right (owner 2026-11-19: "control over it, like Eden"): drag or
// click with the mouse; with the keyboard or a controller, Left / Right step by `step` while the row is selected, and
// A / Enter lets it be dragged. fmt: printf for the value (one %d), e.g. "%d%%".
static bool slider(const char *label, int *value, int lo, int hi, int step, const char *fmt) {
    ImGui::PushID(label);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(tr(label));
    ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.45f);
    ImGui::SetNextItemWidth(-1);
    bool changed = ImGui::SliderInt("##s", value, lo, hi, fmt, ImGuiSliderFlags_AlwaysClamp);
    if (ImGui::IsItemFocused() && !ImGui::IsItemActive()) {
        for (ImGuiKey k : {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadLStickLeft,
                           ImGuiKey_GamepadLStickRight, ImGuiKey_LeftArrow, ImGuiKey_RightArrow})
            ImGui::SetKeyOwner(k, ImGui::GetItemID());  // (left / right are the row's: no sideways jump to a tab)
        int v = *value;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight) || ImGui::IsKeyPressed(ImGuiKey_RightArrow)) v += step;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft) || ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) v -= step;
        v = v < lo ? lo : v > hi ? hi : v;
        if (v != *value) { *value = v; changed = true; }
    }
    ImGui::PopID();
    if (const OptionNote *note = option_note(label)) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextDisabled("%s %s", tr("Recommended:"), tr(note->recommended));
        ImGui::PopTextWrapPos();
    }
    return changed;
}

extern "C" void renderer_get_scale(float *sx, float *sy);
#ifndef __APPLE__
extern "C" void vk_request_swapchain_remake(void);
#endif
extern "C" void output_scale_preview(double dw, double dh, double want, int mode, double *w, double *h);
extern "C" int input_pad_family(void);  // runtime/hle/input.c
extern "C" bool kbprompts_active(void);  // runtime/nvn/kbprompts.c (keyboard / mouse icons shown now)
extern "C" int kbprompts_resolved(void);  // runtime/nvn/kbprompts.c (the PROMPTS_* shown now)
extern "C" void input_stick_now(int right, float *x, float *y);  // runtime/hle/input.c
extern "C" void input_motion_calibrate(void);
extern "C" int input_motion_calibration(void);
extern "C" double output_scale_dynamic_factor(void);
extern "C" float ct_wide_shape(void);  // (hle/ct_wide.c)
extern "C" double output_game_w(void), output_game_h(void);  // runtime/nvn/output_scale.c (1920 x 1080 docked)
extern "C" bool vk_prepare_requested(void);       // runtime/nvn/vulkan/device.c (the menu's Compile shaders)
extern "C" void vk_prepare_request(bool on);
#ifndef __APPLE__
extern "C" bool vk_gpu_is_nvidia(void);
extern "C" void vk_samplers_settings_changed(void);  // (textures.c: Anisotropic filtering / Texture detail, live)     // runtime/nvn/vulkan/device.c
extern "C" bool vk_temporal_enabled(void);  // runtime/nvn/vulkan/dlss_probe.c
extern "C" bool vk_fsr2_available(void);    // runtime/nvn/vulkan/fsr2.c
#endif
#ifdef _WIN32
extern "C" bool vk_fsr3_available(void);
extern "C" bool vk_fsr4_available(void);
extern "C" bool vk_xess_available(void);
extern "C" bool vk_dlss_available(void);   // runtime/nvn/vulkan/dlss_probe.c
#endif

#ifndef __APPLE__
#define VK_NAME_MAX 256  // (VK_MAX_PHYSICAL_DEVICE_NAME_SIZE)
extern "C" int vk_gpu_list(const char *names[8]);   // runtime/nvn/vulkan/device.c
extern "C" const char *vk_gpu_in_use(void);
extern "C" int vk_hdr_state(void);  // (device.c: 0 no HDR10 from the display, 1 offered, 2 the window is HDR10)
extern "C" void vk_tex_memory(uint64_t out[3]);  // (textures.c: the game's textures' bytes by kind)
#endif

#ifndef __APPLE__
// Memory at the top of the Display and Graphics pages: what the game uses of the graphics card's memory and of the
// PC's, live (the performance overlay's numbers), green, red near the limit - past it the game
// stutters or stops ("out of memory"). Drawn, not a row: the cursor passes over it.
static void memory_bars(float scale) {
    VulkanOverlayStats s = vk_overlay_stats();
    if (!s.vram_budget_mib && !s.ram_total_mib) return;
    opt_section("Memory");  // (owner 2026-12-06: under their own heading, on the Graphics page only)
    ImDrawList *dl = ImGui::GetWindowDrawList();
    // (laid out as the rows under them - owner 2026-11-23: the label on its band, the bar in the value boxes' column,
    // a row's height and gap - green, red near the limit)
    float w = ImGui::GetContentRegionAvail().x, fs = ImGui::GetFontSize(), h = fs * 1.9f, gap = fs * 0.35f;
    float r = 5 * scale, pad = 18 * scale, split = floorf(w * 0.54f), gapx = 6 * scale;
    struct { const char *label; float used, part, total; } bars[2] = {
        {tr("Graphics memory"), (float)s.vram_mib, 0, (float)s.vram_budget_mib},
        {tr("System memory"), (float)s.ram_used_mib, (float)s.game_ram_mib, (float)s.ram_total_mib},
    };
    bool warn = false;
    for (int i = 0; i < 2; i++) {
        if (bars[i].total <= 0) continue;
        ImVec2 p = ImGui::GetCursorScreenPos();
        float f = fminf(bars[i].used / bars[i].total, 1);
        ImU32 col = f < 0.9f ? IM_COL32(76, 175, 90, 255) : theme_u32(g_theme.light ? kAccentSoftV : kGoldV);  // (green; red near the limit)
        warn |= f >= 0.9f;
        char txt[96];
        snprintf(txt, sizeof txt, "%.1f / %.1f GB", bars[i].used / 1024, bars[i].total / 1024);
        if (g_ov) {  // (the in-game menu: as its rows - the label, a hairline under; the amount, then a thin bar on the right)
            float u = ov_unit(), rh = 36 * u, cy = p.y + rh * 0.5f, xr = p.x + w - 10 * u, bx0 = xr - 150 * u;
            ImFont *fo = ImGui::GetFont();
            dl->AddRectFilled(ImVec2(p.x, p.y + rh - ov_line(u)), ImVec2(p.x + w, p.y + rh), ov_col(255, 255, 255, 0.11f));
            dl->AddText(fo, fs, ImVec2(p.x + 16 * u, cy - fs * 0.5f), ov_col(214, 215, 218), bars[i].label);
            float vs = 12.5f * u, vw = fo->CalcTextSizeA(vs, FLT_MAX, 0, txt).x;
            dl->AddText(fo, vs, ImVec2(bx0 - 12 * u - vw, cy - vs * 0.55f), ov_col(214, 215, 218), txt);
            dl->AddRectFilled(ImVec2(bx0, cy - 2 * u), ImVec2(xr, cy + 2 * u), ov_col(255, 255, 255, 0.12f));
            dl->AddRectFilled(ImVec2(bx0, cy - 2 * u), ImVec2(bx0 + (xr - bx0) * f, cy + 2 * u),
                              f < 0.9f ? ov_col(OV_ACCENT) : ov_col(229, 72, 77));  // (red near the limit)
            if (bars[i].part > 0)
                dl->AddRectFilled(ImVec2(bx0, cy - 2 * u), ImVec2(bx0 + (xr - bx0) * fminf(bars[i].part / bars[i].total, f), cy + 2 * u),
                                  IM_COL32(0, 0, 0, 90));
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
            ImGui::Dummy(ImVec2(w, rh));
            ImGui::PopStyleVar();
            continue;
        }
        dl->AddRectFilled(p, ImVec2(p.x + split, p.y + h), theme_u32(kSurfaceV), r);
        dl->AddText(ImVec2(p.x + pad, p.y + (h - fs) * 0.5f), theme_u32(kTextV), bars[i].label);
        ImVec2 v0(p.x + split + gapx, p.y), v1(p.x + w, p.y + h);
        dl->AddRectFilled(v0, v1, theme_u32(kBoxV), r);
        ImVec2 b0(v0.x + fs * 0.5f, p.y + h * 0.22f), b1(v1.x - fs * 0.5f, p.y + h * 0.78f);
        dl->AddRectFilled(b0, b1, theme_u32(kSidebarV), 4 * scale);
        dl->AddRectFilled(b0, ImVec2(b0.x + (b1.x - b0.x) * f, b1.y), col, 4 * scale);
        if (bars[i].part > 0)  // (the game's own share of the PC's memory, darker inside)
            dl->AddRectFilled(b0, ImVec2(b0.x + (b1.x - b0.x) * fminf(bars[i].part / bars[i].total, f), b1.y),
                              IM_COL32(0, 0, 0, 70), 4 * scale);
        ImVec2 ts = ImGui::CalcTextSize(txt), tp((b0.x + b1.x - ts.x) * 0.5f, p.y + (h - fs) * 0.5f);
        if (g_theme.light) dl->AddText(tp, theme_u32(kTextV), txt);  // (brown ink: on the tan track and the green alike)
        else {
            dl->AddText(ImVec2(tp.x + 1.5f * scale, tp.y + 1.5f * scale), IM_COL32(0, 0, 0, 220), txt);  // (readable on any fill)
            dl->AddText(tp, IM_COL32(255, 255, 255, 255), txt);
        }
        ImGui::Dummy(ImVec2(w, h));
        ImGui::Dummy(ImVec2(w, 4 * scale));  // (the rows' gap)
    }
    if (warn) {
        ImGui::PushStyleColor(ImGuiCol_Text, g_theme.light ? kTextV : ImVec4(1, 1, 1, 1));
        ImGui::TextWrapped("%s", tr("Near the limit: the game may stutter or stop. Lower Internal resolution, Shadow quality, "
                                    "the upscaler or frame generation, or set Memory use to Low."));
        ImGui::PopStyleColor();
    }
    if (!g_ov) ImGui::Dummy(ImVec2(w, gap));
}

// The memory a choice takes, worked out from what the game holds now (textures.c vk_tex_memory: its targets at the
// internal resolution and its shadow maps) and, for what isn't the game's (the upscalers, frame generation), from the
// pixels they work on. "About": drivers round and keep their own.
static std::string mem_mb(double bytes) {
    char b[32];
    double mb = bytes / 1048576.0;
    if (mb >= 1024) snprintf(b, sizeof b, "%.1f GB", mb / 1024);
    else snprintf(b, sizeof b, "%.0f MB", mb < 1 ? 1 : mb);
    return b;
}
static void mem_note_resolution(void) {
    VulkanOverlayStats s = vk_overlay_stats();
    uint64_t t[3];
    vk_tex_memory(t);
    double px = (double)s.render_w * s.render_h, out = (double)s.out_w * s.out_h;
    if (px <= 0 || out <= 0 || !t[0]) return;
    double per = t[0] / px;
    std::string n = std::string(tr("Graphics memory for the picture:")) + " " + mem_mb(t[0]) + " " + tr("now") + " (" +
                    std::to_string(s.render_w) + " x " + std::to_string(s.render_h) + "). 75%: ~" + mem_mb(per * out * 0.5625) +
                    ", 100%: ~" + mem_mb(per * out) + ", 2x: ~" + mem_mb(per * out * 4) + ", 4x: ~" + mem_mb(per * out * 16) + ".";
    opt_next_note(n.c_str());
}
static void mem_note_shadows(void) {
    uint64_t t[3];
    vk_tex_memory(t);
    int q = g_settings.shadow_quality;
    double f2 = q == 2 ? 16 : q == 1 ? 4 : 1;
    double base = t[1] ? t[1] / f2 : 20.0 * 1048576;  // (Switch: not told apart from the other textures - about 20 MB)
    std::string n = std::string(tr("Graphics memory for the shadow maps:")) + " Switch ~" + mem_mb(base) + ", High ~" +
                    mem_mb(base * 4) + ", Ultra ~" + mem_mb(base * 16) + ".";
    opt_next_note(n.c_str());
}
static void mem_note_pixels(const char *what, double bytes_per_px, bool output) {
    VulkanOverlayStats s = vk_overlay_stats();
    double px = output ? (double)s.out_w * s.out_h : (double)s.render_w * s.render_h;
    if (px <= 0) return;
    std::string n = std::string(tr(what)) + " ~" + mem_mb(px * bytes_per_px) + " " + tr("at this resolution") + ".";
    opt_next_note(n.c_str());
}
#else
// macOS: the Metal backend has no Vulkan memory stats (vk_overlay_stats / vk_tex_memory), so the memory bars and
// notes are skipped. The tabs below call them unconditionally (main builds only Linux/Windows).
static void memory_bars(float scale) { (void)scale; }
static void mem_note_resolution(void) {}
static void mem_note_shadows(void) {}
static void mem_note_pixels(const char *what, double bytes_per_px, bool output) { (void)what, (void)bytes_per_px, (void)output; }
#endif

// A choice whose stored value may be "Auto" (auto_v): the list holds only real values (vals / names), and Auto shows as
// the one it stands for now (resolved_v) - a pick stores that value. Two values: a switch; more: a dropdown (option_rows).
static bool opt_choice_resolved(const char *label, int *v, int auto_v, const int *vals, const char *const *names, int n,
                                int resolved_v, const char *desc) {
    int now = *v == auto_v ? resolved_v : *v, idx = 0, def = 0;
    for (int i = 0; i < n; i++) {
        if (vals[i] == now) idx = i;
        if (vals[i] == resolved_v) def = i;
    }
    if (!opt_choice(label, &idx, names, n, def, desc, false)) return false;
    *v = vals[idx];
    return true;
}

// the game's language Auto stands for now: the language code it serves (settings_language) as an index
static int language_resolved(void) {
    const char *c = settings_language();
    for (int i = 1; i < N_LANGUAGES; i++)
        if (!strcmp(c, g_language_codes[i])) return i;
    for (int i = 1; i < N_LANGUAGES; i++)  // ("en" -> the first English)
        if (!strncmp(c, g_language_codes[i], 2)) return i;
    return 1;
}

static void tab_display(void) {
    float scale = ImGui::GetFontSize() / 34;
    opt_begin("##video", scale);
    opt_section("Display");
    pthread_mutex_lock(&g_displays_mutex);
    if (!g_displays.empty()) {
        std::vector<const char *> labels;
        for (const DisplayChoice &d : g_displays) labels.push_back(d.label);
        int selected = g_settings.monitor >= 0 && g_settings.monitor < (int)labels.size() ? g_settings.monitor : 0;
        opt_next_dropdown();
        if (opt_choice("Monitor", &selected, labels.data(), (int)labels.size(), 0,
                       "Moves the game to the selected display. Works in windowed, borderless and exclusive fullscreen. "
                       "Current display leaves window placement to you. Display numbers follow the connected display list; "
                       "select again if that list changes. An unavailable display falls back to the primary display.")) {
            g_settings.monitor = selected;
            menu_request_window_apply();
        }
    }
    pthread_mutex_unlock(&g_displays_mutex);
#ifndef __APPLE__
    {   // the graphics card, by its name (device.c gpu_score; read at start)
        const char *gpus[8];
        int ng = vk_gpu_list(gpus);
        if (ng > 1 || g_settings.gpu[0]) {
            static char gl[9][VK_NAME_MAX + 16];
            const char *gp[9];
            static const char *in_use = vk_gpu_in_use();  // (the one this start picked)
            // (the cards only: with none picked, the one this start uses - the dedicated card over integrated)
            int sel = 0, n = 0, def = 0;
            for (int i = 0; i < ng; i++, n++) {
                snprintf(gl[n], sizeof gl[n], "%s", gpus[i]);
                gp[n] = gl[n];
                if (!strcmp(in_use, gpus[i])) def = n;
            }
            sel = def;
            for (int i = 0; i < n; i++) if (g_settings.gpu[0] && !strcmp(g_settings.gpu, gp[i])) sel = i;
            bool pending = strcmp(g_settings.gpu[0] ? g_settings.gpu : in_use, in_use) != 0;
            char d[600];
            snprintf(d, sizeof d, tr_fmt("Which graphics card draws the game. Until you pick one, a dedicated card is used over "
                                         "integrated graphics. Choose another for a laptop that starts on the wrong one, or to "
                                         "compare. In use: %s.%s"), in_use,
                     pending ? tr("\n\nApplies when the game starts again.") : "");
            opt_next_dropdown();
            if (n && opt_choice("Graphics card", &sel, gp, n, def, d, false))
                snprintf(g_settings.gpu, sizeof g_settings.gpu, "%s", gp[sel]);
        }
    }
#endif
    static const char *window_modes[] = {"Windowed", "Borderless", "Exclusive fullscreen"};
    if (opt_choice("Display mode", &g_settings.window_mode, window_modes, WINDOW_MODE_COUNT, BORDERLESS,
                   "Borderless uses the desktop's resolution. Exclusive fullscreen requests a monitor display mode. "
                   "F11 and Alt+Enter toggle between the window and your last fullscreen mode."))
        g_want_window_apply.store(true);
    {   // the monitor's own modes, by their exact sizes and rates (refresh_modes)
        pthread_mutex_lock(&g_displays_mutex);
        std::vector<ModeSize> sizes = g_mode_sizes;
        std::vector<int> rates = g_mode_rates;
        ModeSize desk = g_desktop_size;
        int desk_rate = g_desktop_rate;
        pthread_mutex_unlock(&g_displays_mutex);
        static char labels[66][48];
        const char *lp[66];
        int n = 0, sel = 0;
        // (Windowed: the window keeps its own size there - its pixels now, not the desktop's; owner 2026-12-06)
        if (g_settings.window_mode == WINDOWED) {
            ImVec2 ds = ImGui::GetIO().DisplaySize;
            snprintf(labels[n], sizeof labels[n], tr_fmt("Window size (%d x %d)"), (int)ds.x, (int)ds.y);
        } else {
            snprintf(labels[n], sizeof labels[n], desk.w ? tr_fmt("Desktop (%d x %d)") : tr("Desktop"), desk.pw, desk.ph);
        }
        lp[n] = labels[n], n++;
        for (const ModeSize &m : sizes) {
            if (n >= 66) break;
            snprintf(labels[n], sizeof labels[n], "%d x %d", m.pw, m.ph);
            if (m.w == g_settings.display_w && m.h == g_settings.display_h) sel = n;
            lp[n] = labels[n], n++;
        }
        bool borderless = g_settings.window_mode == BORDERLESS;
        if (borderless) opt_disable_next();
        opt_next_dropdown();
        if (opt_choice("Display resolution", &sel, lp, n, 0,
                       "The window's size, or in exclusive fullscreen the monitor's mode - the sizes your monitor offers. "
                       "The first choice: in a window, the window's current size (it keeps the size you give it); in exclusive "
                       "fullscreen, the desktop's resolution. Borderless always uses the desktop resolution.")) {
            if (sel == 0) g_settings.display_w = g_settings.display_h = 0;
            else g_settings.display_w = sizes[sel - 1].w, g_settings.display_h = sizes[sel - 1].h;
            g_settings.display_resolution = DISPLAY_AUTO;
            g_want_window_apply.store(true);
        }
        static char rlabels[34][32];
        const char *rp[34];
        int rn = 0, rsel = 0;
        (void)desk_rate;
        // (the monitor's rates only: with none picked (0), the one it uses - the highest that is a multiple of the frame
        // rate, else the highest)
        int fps = settings_fps_hz(g_settings.frame_rate), best = -1, top = -1;
        for (size_t i = 0; i < rates.size() && i < 34; i++) {
            if (top < 0 || rates[i] > rates[top]) top = (int)i;
            if (fps > 0 && (rates[i] % fps <= 1 || rates[i] % fps >= fps - 1) && (best < 0 || rates[i] > rates[best])) best = (int)i;
        }
        int rdef = best >= 0 ? best : top >= 0 ? top : 0;
        for (int r : rates) {
            if (rn >= 34) break;
            snprintf(rlabels[rn], sizeof rlabels[rn], "%d Hz", r);
            if (r == g_settings.refresh_rate) rsel = rn;
            rp[rn] = rlabels[rn], rn++;
        }
        if (!g_settings.refresh_rate) rsel = rdef;
        if (!rn) snprintf(rlabels[0], sizeof rlabels[0], "%s", tr("The monitor's")), rp[0] = rlabels[0], rn = 1;
        if (g_settings.window_mode != EXCLUSIVE_FULLSCREEN) opt_disable_next();
        opt_next_dropdown();
        if (opt_choice("Refresh rate", &rsel, rp, rn, rdef,
                       "The monitor's refresh rate in exclusive fullscreen (windowed and borderless use the desktop's: change "
                       "it in your system's display settings). Until you pick one: the highest rate your monitor offers that "
                       "is a multiple of the frame rate (120 Hz on a 144 Hz monitor at 60 FPS), so every frame is shown for the same time - "
                       "the smoothest picture. Other rates (144 Hz at 60 FPS) show frames for uneven times: judder.")) {
            if (rsel < (int)rates.size()) g_settings.refresh_rate = rates[rsel];
            g_want_window_apply.store(true);
        }
    }
    {
        static const int order[] = {ASPECT_FILL, ASPECT_16_9, ASPECT_16_10, ASPECT_21_9, ASPECT_32_9};  // (Match display first; 16:9 stays the default)
        static const char *asp[] = {"Match display", "16:9", "16:10", "21:9", "32:9"};
        int pos = 1;
        for (int i = 0; i < 5; i++) if (order[i] == g_settings.aspect) pos = i;
        opt_choice("Aspect ratio", &pos, asp, 5, 1,
                   "The picture's shape. 16:9: the Switch's. Match display: your screen's own, without black bars. 16:10 shows more "
                   "above and below; 21:9 and 32:9 show more at the sides. Where your screen's shape is another, black bars fill the "
                   "rest. Changes at once.");
        g_settings.aspect = order[pos];
    }
    {   // (hle/ct_fps.c. Listed in order; the setting keeps its numbers: FPS_* in settings.h)
        static const int order[] = {FPS_AUTO, FPS_60, FPS_72, FPS_80, FPS_90, FPS_100, FPS_120};  // (Match display first; 60 stays the default)
        static char autolab[48];
        snprintf(autolab, sizeof autolab, tr("Match display (%d FPS)"), settings_fps_hz(FPS_AUTO));
        static const char *fps[] = {autolab, "60 FPS", "72 FPS", "80 FPS", "90 FPS", "100 FPS", "120 FPS"};
        int pos = 1;
        for (int i = 0; i < 7; i++) if (order[i] == g_settings.frame_rate) pos = i;
        opt_next_dropdown();
        opt_choice("Frame rate", &pos, fps, 7, 1,
                   "How many images a second the game draws. Above 60, each one is drawn by the game with the camera and the "
                   "characters where they are in between; the game itself keeps its own speed. Your screen's refresh rate has "
                   "to be as high for you to see them all. Match display: the rate that suits your screen.");
        g_settings.frame_rate = order[pos];
    }
#ifndef __APPLE__
    {
        // (Savage Wind Recomp's names and order - owner 2026-11-16; the setting keeps its numbers: settings.h VSYNC_*)
        static const char *vs[] = {"On", "Fast (Mailbox)", "Adaptive (Relaxed)", "Off"};
        static const int vs_mode[] = {VSYNC_ON, VSYNC_FAST, VSYNC_ADAPTIVE, VSYNC_OFF};
        int vi = 3;
        for (int i = 0; i < 4; i++) if (vs_mode[i] == g_settings.vsync) vi = i;
        if (opt_choice("VSync", &vi, vs, 4, 0,  /* (the default, On: settings.c) */
                       "On (the default): classic vsync - each frame waits for the screen's next refresh, no tearing (a late frame waits "
                       "a whole refresh; with G-Sync / FreeSync the screen follows the game instead). Fast (Mailbox): no "
                       "tearing and no waiting - the screen shows the newest finished frame at each refresh. Adaptive "
                       "(Relaxed): as On, but a late frame goes out at once (tearing only then). Off: frames "
                       "go out the moment they're done - the lowest input delay, with tearing. Where the GPU or driver "
                       "lacks one, the closest it has is used.")) {
            g_settings.vsync = vs_mode[vi];
            vk_request_swapchain_remake();
        }
    }
#endif
    // (Captain Toad: the picture's shape is hle/ct_wide.c's, below; field of view, wide HUD and dynamic resolution are
    // Odyssey's own code, not ported, settings.c keeps them at the Switch's; and no Console mode: always docked, the TV
    // mode the cursor, the mouse and the touchpad are made for - owner 2026-12-05)
#ifndef __APPLE__
    // HDR (nvn/vulkan/device.c: an HDR10 window; maxwell/translate.c comp_main: the game's highlights kept above its
    // white, native - not an expansion of the finished picture) and the scene's colour grading (the same pass: the 3D
    // picture only, the HUD after it; SDR too). Settings as RenoDX names them. (Captain Toad since 1.1.0, owner
    // 2026-12-11: its tone mapping draw is found by exec.c glow_comp - one full-screen draw into the RGB10A2 picture)
    if (ct_hdr_offered()) {  // (hidden: captain_toad.c ct_hdr_offered)
    opt_section("HDR");
    {
        int st = vk_hdr_state();  // (0: no HDR10 from this display, 1: offered, 2: the window is HDR10)
        char d[1400];  // (translated in parts: the lang files hold each)
        snprintf(d, sizeof d, "%s%s%s",
                 tr("Shows the game in HDR on an HDR display: the sun, lava, gems, coins and lit skies go brighter than "
                    "the game's white, as the game's own lighting has them, instead of being flattened into it. Below the "
                    "highlights the picture stays the game's. Changes at once."), st == 0 ? "\n\n" : "",
                 st == 0 ? tr("This display offers no HDR right now: turn HDR on in the system's display settings "
                              "(Windows: Settings > Display > Use HDR), then here.") : "");
        mem_note_pixels("Graphics memory for HDR:", 16, false);
        if (opt_toggle("HDR", &g_settings.hdr, false, d)) {
            vk_request_swapchain_remake();
            if (g_settings.hdr && !g_settings.hdr_calibrated) g_cal_pending = true, g_cal_wait = 120;
        }
    }
    if (vk_hdr_state() != 2) opt_disable_next();
    if (opt_button("Calibrate HDR", "Three steps that set HDR for your display: how bright it goes, how bright the game "
                                    "is and how bright the menus are."))
        hdr_cal_start();
    {
        static const char *tm[] = {"Vanilla", "HDR"};
        opt_choice("Tone mapper", &g_settings.hdr_tonemap, tm, 2, 1,
                   "HDR: the game's tone curve up to its highlights, then on up to Peak brightness - the highlights "
                   "the Switch flattens into white keep their detail and color. Vanilla: the game's own curve, nothing "
                   "above its white (the SDR picture shown on an HDR display).", false);
    }
    opt_int_slider("Peak brightness", &g_settings.hdr_peak, 400, 10000, 50, 1000, "%d nits",
            "Your display's brightest, in nits (its HDR peak; Windows' HDR Calibration app measures it). The "
            "brightest highlights roll off to it instead of clipping.");
    opt_int_slider("Game brightness", &g_settings.hdr_game_white, 80, 500, 1, 203, "%d nits",
            "How bright the game's white is in the 3D picture (\"paper white\"). 203: the HDR reference; higher for a "
            "bright room.");
    opt_int_slider("UI brightness", &g_settings.hdr_ui_white, 80, 500, 1, 203, "%d nits",
            "How bright the HUD, the game's menus and this menu are. Lower it if they glare next to the scene.");
    opt_toggle("SDR gamma emulation", &g_settings.hdr_eotf22, true,
               "On: the game's colors as an SDR display shows them (gamma 2.2) - its intended contrast, deeper "
               "shadows. Off: the sRGB curve - lifted, grayer shadows.");
    opt_section("Color grading");
    opt_int_slider("Exposure", &g_settings.grade_exposure, 0, 200, 5, 100, "%d%%",
            "The scene's light before the game's tone curve, as a camera's exposure. 100%: as the game. Changes the "
            "3D picture only (the HUD stays), in SDR and HDR.");
    opt_int_slider("Highlights", &g_settings.grade_highlights, 0, 100, 1, 50, "%d",
            "Brighter (higher) or softer (lower) bright parts. 50: as the game.");
    opt_int_slider("Shadows", &g_settings.grade_shadows, 0, 100, 1, 50, "%d",
            "Lifts (higher) or deepens (lower) the dark parts. 50: as the game.");
    opt_int_slider("Contrast", &g_settings.grade_contrast, 0, 100, 1, 50, "%d",
            "Steeper (higher) or flatter (lower) around mid gray. 50: as the game.");
    opt_int_slider("Saturation", &g_settings.grade_saturation, 0, 100, 1, 50, "%d",
            "How colorful the scene is: 0 black and white, 100 twice as vivid. 50: as the game.");
    opt_int_slider("Highlight saturation", &g_settings.grade_highlight_sat, 0, 100, 1, 50, "%d",
            "HDR: the color of the restored highlights - higher keeps more of the light's own color, lower turns "
            "them toward white. 50: as the game's curve has them.");
    opt_int_slider("Blowout", &g_settings.grade_blowout, 0, 100, 1, 0, "%d",
            "HDR: the brightest colors fade to white, as overexposed film. 0: off.");
    opt_int_slider("Flare", &g_settings.grade_flare, 0, 100, 1, 0, "%d",
            "Deepens the darkest shades toward black, against a washed-out look. 0: off.");
    opt_int_slider("Bloom", &g_settings.grade_bloom, 0, 100, 1, 50, "%d",
            "The game's glow around bright things: 0 none, 100 twice as strong. 50: as the game.");
    if (opt_button("Reset color grading", "Every color grading setting back to the game's own picture.")) {
        g_settings.grade_exposure = 100;
        g_settings.grade_highlights = g_settings.grade_shadows = g_settings.grade_contrast = 50;
        g_settings.grade_saturation = g_settings.grade_highlight_sat = g_settings.grade_bloom = 50;
        g_settings.grade_blowout = g_settings.grade_flare = 0;
        settings_save();
    }
    }
#endif
    memory_bars(ImGui::GetFontSize() / 34);  // (its own section under Display: owner 2026-12-06)
    opt_end();
}

// Graphics: how sharp and clean the 3D image is (resolution, upscaling, anti-aliasing, DLSS, textures)
// (#227) Under the upscaler's mode: with a fixed Resolution the mode doesn't set the render size (device.c: only
// Match display and 100% let it) - said where the mode is chosen, not only in Resolution's description.
static void temporal_fixed_res_note(void) {
    if (g_settings.res_mode == RES_MATCH || g_settings.res_mode == RES_DISPLAY) return;
    opt_disable_next();
    opt_action("Mode's render size", "Not used: Resolution is fixed",
               "Quality, Balanced and Performance pick the render size only with Graphics > Resolution set to 100% or "
               "Match display. With a fixed resolution the game renders at that size whatever the mode (and at or above "
               "the display's size the upscaler only anti-aliases), so the modes perform the same.");
}

static void tab_graphics(void) {
    float scale = ImGui::GetFontSize() / 34;
    opt_begin("##graphics", scale);
    opt_section("Resolution");
    // display order -> RES_* (the ini / enum order predates the menu order)
    // (up to 4x: 7680 x 4320, 8K - more only ran out of GPU memory, and sat next to 75% in the list)
    // (Match display in the middle: left from it 75% / 50% / 25%, right Dynamic then 1x-4x; user 2026-10-11)
    static const char *res_base[] = {"25%", "50%", "75%", "100%", "Match display", "Dynamic", "1x", "1440p", "2x", "3x", "4x"};
    static const int res_mode[] = {RES_Q25, RES_Q50, RES_Q75, RES_DISPLAY, RES_MATCH, RES_DYNAMIC, 1, RES_1440, 2, 3, 4};
    // each with the exact size it renders at in this window and picture shape ("Match display (2560 x 1440)")
    static char res_lab[11][48];
    const char *res[11];
    double res_w[11] = {0}, res_h[11] = {0};
    {
        ImGuiIO &io = ImGui::GetIO();
        double dw = io.DisplaySize.x * io.DisplayFramebufferScale.x, dh = io.DisplaySize.y * io.DisplayFramebufferScale.y;
        double shape = ct_wide_shape();
        // (the start page and the configuration program: no game yet - the sizes the game will render at, on the
        // display and in the picture shape it will use (as device.c), not this page's window and 16:9. #161: a 3840 x 1600
        // screen saw 3840 x 2160 here and 3840 x 1600 in the game for the same choice; the configuration program's
        // 1280 x 800 window would show sizes for that window.)
        if (g_setup.load()) {
            SDL_Window *w = SDL_GetKeyboardFocus();
            SDL_DisplayID did = w ? SDL_GetDisplayForWindow(w) : SDL_GetPrimaryDisplay();
            const SDL_DisplayMode *m = did ? SDL_GetDesktopDisplayMode(did) : NULL;
            if (m && m->w > 0 && m->h > 0) {
                dw = m->w * (m->pixel_density > 0 ? m->pixel_density : 1.0f), dh = m->h * (m->pixel_density > 0 ? m->pixel_density : 1.0f);
#ifndef __APPLE__
                shape = settings_aspect_shape(dw, dh);
#endif
            }
        }
        for (int i = 0; i < 11; i++) {
            double rw = 0, rh = 0;
            if (dw > 0 && dh > 0) output_scale_preview(dw, dh, shape, res_mode[i], &rw, &rh);
            res_w[i] = rw, res_h[i] = rh;
            if (rw <= 0) snprintf(res_lab[i], sizeof res_lab[i], "%s", res_base[i]);
            else if (res_mode[i] == RES_MATCH) snprintf(res_lab[i], sizeof res_lab[i], "%.0f x %.0f", rw, rh);  // (the
            // screen's resolution, as it is - "Match display (2560 x 1440)" was cut off in the row; owner 2026-11-16)
            else if (res_mode[i] == RES_DYNAMIC) snprintf(res_lab[i], sizeof res_lab[i], "Dynamic (up to %.0f x %.0f)", rw, rh);
            else if (i < 5) snprintf(res_lab[i], sizeof res_lab[i], "%s (%.0f x %.0f)", res_base[i], rw, rh);
            else snprintf(res_lab[i], sizeof res_lab[i], "%.0f x %.0f", rw, rh);
            res[i] = res_lab[i];
        }
    }
    enum { RES_DISPLAY_AT = 3, RES_MATCH_AT = 4 };  // (100%: the default since 2026-11-20)
    enum { NRES = sizeof res_mode / sizeof res_mode[0] };
    {
        int ri = RES_MATCH_AT;
        for (int i = 0; i < NRES; i++) if (res_mode[i] == g_settings.res_mode) ri = i;
        float sx, sy;
        renderer_get_scale(&sx, &sy);
        char d[1024];  // (400 cut the text off mid-sentence - and the Dynamic line below then wrote past the end)
        // (translated in parts - the text, then the size it renders at: tr() finds whole texts only)
        char at[160];
        snprintf(at, sizeof at, tr("Rendering at %.0f x %.0f."), output_game_w() * sx, output_game_h() * sy);  // (handheld: 1280 x 720 base)
        int n = snprintf(d, sizeof d, "%s\n\n%s", tr("How sharp the 3D image is - each choice shows the size it renders at in this window "
                                      "and picture shape. Shown as your screen's resolution: that resolution (at least the "
                                      "Switch's 1600 x 900). 100% (the default): exactly your screen's pixels. "
                                      "75% / 50% / 25%: a share of "
                                      "the display, for slower machines; the fixed sizes render at exactly that, above the "
                                      "screen's for a sharper picture (supersampling)."), at);
        if (g_settings.res_mode == RES_DYNAMIC && n >= 0 && (size_t)n < sizeof d)
            snprintf(d + n, sizeof d - n, tr(" Dynamic: %.0f%% of the display right now."), output_scale_dynamic_factor() * 100);
#ifndef __APPLE__  // (temporal upscaling: Windows, and FSR 2 on Linux)
        if (vk_temporal_enabled()) {
            snprintf(d, sizeof d, "%s\n\n%s", tr("Your screen's resolution lets the temporal upscaler choose its usual input size. A fixed resolution overrides that "
                     "size. At or above the display resolution, upscaling is bypassed. Native AA/DLAA applies at equal sizes."), at);
        }
#endif
        // (each size once: a choice that renders at the same size as one before it in the list - Match display beside
        // 100%, 1x or 1440p on a screen that size - is left out; a setting on one of those shows as its twin)
        const char *shown[11];
        int shown_mode[11], ns = 0, si = 0, sdef = 0;
        for (int i = 0; i < NRES; i++) {
            // (Dynamic: out of the list - owner 2026-11-23; shown only while it is the setting, to move away from)
            if (res_mode[i] == RES_DYNAMIC && i != ri) continue;
            int twin = -1;
            for (int k = 0; k < ns && res_mode[i] != RES_DYNAMIC; k++)
                if (res_w[i] > 0 && res_mode[k] != RES_DYNAMIC) {
                    int j = 0;
                    while (res_mode[j] != shown_mode[k]) j++;
                    if (res_w[j] == res_w[i] && res_h[j] == res_h[i]) twin = k;
                }
            if (twin < 0) shown[ns] = res[i], shown_mode[ns] = res_mode[i], twin = ns++;
            if (i == ri) si = twin;
            if (i == RES_DISPLAY_AT) sdef = twin;
        }
        opt_next_dropdown();
        mem_note_resolution();
        if (opt_choice("Internal resolution", &si, shown, ns, sdef, d, false)) g_settings.res_mode = shown_mode[si];
    }
#ifdef __APPLE__
    {   // macOS's own upscaler next to bilinear (Windows / Linux: AMD FSR 1 is in the Upscaling list below)
        static const char *ups[] = {"Bilinear", "MetalFX"};
        const char *ud = "How the image is scaled up to the window when it renders at a lower resolution. MetalFX: Apple's "
                         "upscaler, sharper. Bilinear: plain and soft.";
        int ui = g_settings.upscaler == UPSCALE_BILINEAR ? 0 : 1;
        char udm[512];
        if (g_settings.res_mode == RES_MATCH) {  // (renders at the window's size: nothing to scale up)
            snprintf(udm, sizeof udm, "%s\n\nNot used at your screen's resolution (the default): the game already renders at your display's resolution.", ud);
            ud = udm;
            opt_disable_next();
        }
        opt_next_dropdown();
        if (opt_choice("Spatial upscaler", &ui, ups, 2, 1, ud)) g_settings.upscaler = ui ? UPSCALE_SHARP : UPSCALE_BILINEAR;
    }
#endif
    opt_section("Anti-aliasing");
    static const char *aa[AA_COUNT] = {"Off", "SMAA", "FXAA"};
    opt_choice("Anti-aliasing", &g_settings.antialias, aa, AA_COUNT, AA_OFF,
               "Smooths jagged edges of the game image before it is scaled to the window. SMAA: finds the edges and "
               "blends only along them, so textures stay sharp (the better look). FXAA: one quick pass that softens every "
               "high-contrast edge - the lightest on the GPU, a little softer. Most useful at a lower internal resolution. "
               "(MSAA isn't offered: the game lights its scene in several full-screen passes after the geometry, where "
               "MSAA has nothing to work on - a higher internal resolution, 2x and up, is the supersampling that works.)");
#ifndef __APPLE__  // (macOS: MetalFX, above)
    {  // (Off / AMD FSR 1 / Mitchell-Netravali: the temporal upscalers and frame generation need the game's camera, which this port doesn't
        // hand over - settings.c keeps them off)
        opt_section("Upscaling");
        static const char *methods[] = {"Off", "AMD FSR 1", "Mitchell-Netravali"};
        int m = g_settings.upscaler == UPSCALE_FSR1 ? 1 : g_settings.upscaler == UPSCALE_MITCHELL ? 2 : 0;
        opt_next_dropdown();
        if (opt_choice("Upscale method", &m, methods, 3, 0,
                       "How the picture is upscaled to the window. Off: the game renders plainly at the internal "
                       "resolution and is scaled with plain bilinear filtering. AMD FSR 1: edge-aware upscaling and "
                       "sharpening of each frame. Mitchell-Netravali: a smooth bicubic filter, softer and without added "
                       "sharpening. For either, set Internal resolution below your screen's (75% for example); at your "
                       "screen's resolution there is nothing to scale. Changes during play.", false))
            g_settings.upscaler = m == 1 ? UPSCALE_FSR1 : m == 2 ? UPSCALE_MITCHELL : UPSCALE_BILINEAR;
        if (g_settings.upscaler == UPSCALE_FSR1) {
            float amount = (float)g_settings.fsr1_sharpness;
            if (opt_slider("Sharpness", &amount, 0, 100, 10, 90, "%g%%", "FSR 1 RCAS sharpening. 0% bypasses the pass."))
                g_settings.fsr1_sharpness = (int)amount;
        }
    }
#endif
#ifndef __APPLE__  // (Vulkan: nvn/vulkan/textures.c vk_sampler, "Banding")
    opt_section("Image");
    {
        static const char *an[] = {"Game", "2x", "4x", "8x", "16x"};
        static const int an_v[] = {ANISO_GAME, 2, 4, 8, 16};
        int ai = 0;
        for (int i = 0; i < 5; i++) if (an_v[i] == g_settings.aniso) ai = i;
        char ad[400];
        snprintf(ad, sizeof ad, "Keeps ground, roads and walls seen at a shallow angle sharp into the distance. Only surface "
                                "textures are raised; shadows and screen effects keep the game's setting. Game: the level "
                                "the game asks for, as on the Switch.%s",
                 "");  // (changes during play: textures.c vk_samplers_settings_changed, owner 2026-12-06)
        if (opt_choice("Anisotropic filtering", &ai, an, 5, 0, ad, false)) g_settings.aniso = an_v[ai], vk_samplers_settings_changed();
    }
    {
        static const char *td[] = {"Switch", "High", "Ultra"};
        char d[400];
        snprintf(d, sizeof d, "Surface textures use a sharper level of detail: crisper ground, walls and clothing at a "
                              "distance and at high resolutions. High: half a level sharper, Ultra: a full level. Fine "
                              "patterns can shimmer a little more without anti-aliasing. Switch: as on the Switch.%s",
                 "");
        if (opt_choice("Texture detail", &g_settings.texture_detail, td, 3, 0, d, false)) vk_samplers_settings_changed();
    }
    {
        static const char *sq[] = {"Switch", "High (2x)", "Ultra (4x)"};
        mem_note_shadows();
        opt_choice("Shadow quality", &g_settings.shadow_quality, sq, 3, 0,
                   "Draws the game's shadow maps at 2x or 4x their size: sharper, steadier shadow edges without the "
                   "stair steps. Costs some GPU time and video memory (Ultra: about 300 MB more). Switch: as on the "
                   "Switch. Applies after restarting the game.", false);
    }
    opt_toggle("Smooth color gradients", &g_settings.deband, true,
               "Fixes color banding: in night skies, fog, water and dark rooms the game's colors change in visible steps "
               "(bands or rings) instead of a smooth fade - on the Switch too. On: the game's picture is kept in more "
               "precise colors until it reaches the screen, with a fine, invisible grain there that hides the steps. "
               "Costs almost nothing. Off: the picture exactly as on the Switch.");
#endif
    opt_end();
}

// Overlay (a page of its own since 0.4.4, owner 2026-11-18): the FPS counter and the performance overlay
// Performance's last sections (owner 2026-12-11: they were a tab of their own, Overlay)
static void overlay_rows(void) {
    opt_section("Frame rate counter");
    opt_toggle("Show FPS", &g_settings.show_fps, false, "Shows the frame rate in the top right corner.");
    opt_section("Performance overlay");
    opt_toggle("Performance overlay", &g_settings.performance_overlay, false,
               "Shows the frame rate and frame times with a graph, GPU / CPU / memory use, temperatures and power where "
               "your PC reports them, and the upscaler and resolution. Hidden while this menu is open. "
               "Choose its parts below.");
    {
        static const char *const corners[OVERLAY_CORNER_COUNT] = {"Top right", "Top left", "Bottom right", "Bottom left"};
        static const char *const sizes[3] = {"Small", "Medium", "Large"};
        if (!g_settings.performance_overlay) opt_disable_next();
        opt_choice("Overlay position", &g_settings.overlay_corner, corners, OVERLAY_CORNER_COUNT, OVERLAY_BOTTOM_LEFT,
                   "The corner of the picture the performance overlay sits in.");
        if (!g_settings.performance_overlay) opt_disable_next();
        opt_choice("Overlay size", &g_settings.overlay_size, sizes, 3, 1, "The size of the performance overlay's text.");
        float opacity = (float)g_settings.overlay_opacity;
        if (!g_settings.performance_overlay) opt_disable_next();
        if (opt_slider("Overlay background", &opacity, 0, 100, 10, 80, "%g%%",
                       "How solid the overlay's background is. 0% shows only the text."))
            g_settings.overlay_opacity = (int)(opacity + 0.5f);
        struct { const char *label; bool *on; const char *help; } parts[] = {
            {"Show GPU", &g_settings.overlay_gpu, "GPU use, temperature, power draw, video memory and clock speed. "
             "Temperature, power and clock need an NVIDIA card, or Linux with an AMD or Intel one."},
            {"Show CPU", &g_settings.overlay_cpu, "CPU use, the game's own share of it, and on Linux the CPU's temperature."},
            {"Show memory", &g_settings.overlay_ram, "The PC's memory in use, and the game's own."},
            {"Show frame time graph", &g_settings.overlay_graph, "A line of the last frames' times: flat when the game runs evenly, a spike at each hitch."},
            {"Show hardware names", &g_settings.overlay_hardware, "The names of the graphics card and the processor."},
            {"Show upscaler and resolution", &g_settings.overlay_render, "The upscaler and anti-aliasing in use, and the game's internal resolution next to its size on screen."},
        };
        for (auto &part : parts) {
            if (!g_settings.performance_overlay) opt_disable_next();
            opt_toggle(part.label, part.on, true, part.help);
        }
    }
}

// Performance: the shaders (stutter), the frame rate counter and the performance overlay
static void tab_performance(void) {
    float scale = ImGui::GetFontSize() / 34;
    opt_begin("##performance", scale);
    // The speed-ups, on by default and first in the tab (owner 2026-11-16), each saying to turn it off on trouble
    // (owner 2026-12-06: Early frame hand-off always on, not in the menu - captain_toad.c ct_settings)
#ifdef _WIN32
    opt_section("Optimizations");
    {   // NVIDIA Reflex (sl_glue.cpp): the CPU waits just before a frame instead of queuing ahead - less input delay
        static const char *lln[] = {"Off", "On", "On + Boost"};
        bool nv = vk_gpu_is_nvidia();
        if (!nv) opt_disable_next();
        opt_choice("Low latency (NVIDIA Reflex)", &g_settings.low_latency, lln, 3, 0,
                   nv ? "Less delay between your input and the picture: the game starts each frame as late as it can "
                        "instead of queuing frames ahead. Boost also keeps the GPU clocks up. Always on with DLSS frame "
                        "generation. Applies the next time the game starts."
                      : "NVIDIA graphics cards only: not available with this one.");
    }
#endif
#ifndef __APPLE__  // (Vulkan: nvn/interp.c)
#endif
#ifndef __APPLE__  // (Vulkan: nvn/vulkan/device.c vk_prepare_before_start)
    opt_section("Shaders");
    {   // (owner 2026-12-06: a choice the arrows change - No / At next start - not an action that asks nothing)
        static const char *const cs[] = {"No", "At next start"};
        int on = vk_prepare_requested() ? 1 : 0;
        if (opt_choice("Compile shaders", &on, cs, 2, 0,
                       "At next start: the game's shader archives and the pipeline states recorded during play are "
                       "compiled the next time the game starts (a window shows the progress; a few minutes). Use after a "
                       "driver update or after visiting new areas. No: nothing extra at start."))
            vk_prepare_request(on == 1);
    }
    {
        bool async = !g_settings.shader_wait;
        if (opt_toggle("Asynchronous shader building", &async, true,
                       "On: when something is drawn before its shader is ready, the game keeps running and the object "
                       "appears a moment later (or the picture is held for a frame) - no stutter. Off: nothing is ever "
                       "missing, but the game pauses while the shader builds (a short hitch)."))
            g_settings.shader_wait = !async;  // (opt_toggle flipped it)
    }
    // (owner 2026-12-06: Memory use (Normal) and Low GPU memory mode (Off) not in the menu - captain_toad.c ct_settings)
    // (owner 2026-12-06: Warm-up at start fixed at Short, not in the menu - captain_toad.c ct_settings)
    // (owner 2026-12-06: no Discord, Presets or Experimental sections - captain_toad.c ct_settings keeps those
    // options at their defaults)
#endif
    overlay_rows();
    opt_end();
}

static void tab_audio(void) {
    opt_begin("##audio", ImGui::GetFontSize() / 34);
    opt_section("Sound");
    float pct = roundf(g_settings.volume * 100);
    if (opt_slider("Volume", &pct, 0, 200, 1, 100, "%g%%",  // (1% steps: owner 2026-12-06)
                   "The game's volume. 100% is the game's own level; above it, louder."))
        g_settings.volume = pct / 100.0f;
    {
        // (until one is picked: what the sound device has - 5.1 with 6 or more channels)
        static const int av[] = {AUDIO_OUT_STEREO, AUDIO_OUT_SURROUND};
        static const char *const names[] = {"Stereo", "5.1 surround"};
        SDL_AudioSpec dev;
        bool six = SDL_WasInit(SDL_INIT_AUDIO) && SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &dev, NULL) &&
                   dev.channels >= 6;
        opt_choice_resolved("Audio output", &g_settings.audio_output, AUDIO_OUT_AUTO, av, names, 2,
                            six ? AUDIO_OUT_SURROUND : AUDIO_OUT_STEREO,
                   "What the game mixes for. 5.1 surround: the game's own 5.1 mix (front, centre, subwoofer, rear) - "
                   "needs a 5.1 or 7.1 speaker setup in your system's sound settings. Stereo: two channels. Until you pick one: 5.1 when "
                   "your sound device is set up with 6 or more channels. Applies the next time the game starts.");
    }
    // (owner 2026-12-06: no Reverb - Captain Toad never uses the system's reverb effect, only an aux send to its own
    // sound library (services/audio.c apply_effects), so the switch changed nothing)
    opt_toggle("Mute in background", &g_settings.mute_unfocused, false,
               "No sound while the game's window isn't in front (another window is active). The sound comes back as "
               "soon as you switch back.");
    opt_end();
}

static void tab_updates(float scale) {
    UpdStatus s;
    updater_status(&s);
    opt_begin("##updates", scale);
    char value[96];
    opt_section("Updates");
    snprintf(value, sizeof value, "%s", s.current);
    opt_disable_next();
    opt_action("This version", value, "The version of " RT_APP_NAME " you're running.");
    const char *what = "";
    char desc[640];
    snprintf(desc, sizeof desc, "Looks for a newer release on the project's GitHub page.");
    switch (s.state) {
    case UPD_UNCONFIGURED: what = "Not set up"; snprintf(desc, sizeof desc, "This build has no update source."); break;
    case UPD_IDLE: what = "Check now"; break;
    case UPD_CHECKING: what = "Checking..."; break;
    case UPD_LATEST: what = "Up to date"; break;
    case UPD_AVAILABLE: snprintf(value, sizeof value, tr("%s available"), s.latest); what = value; break;
    case UPD_DOWNLOADING: snprintf(value, sizeof value, tr("Downloading %.0f%%"), s.progress * 100); what = value; break;
    case UPD_READY: snprintf(value, sizeof value, tr("%s installed"), s.latest); what = value; break;
    case UPD_FAILED: what = "Didn't work"; snprintf(desc, sizeof desc, "%s", s.error); break;
    }
    if (s.state == UPD_UNCONFIGURED || s.state == UPD_CHECKING || s.state == UPD_DOWNLOADING) opt_disable_next();
    if (opt_action("Check for updates", what, desc) && (s.state == UPD_IDLE || s.state == UPD_LATEST || s.state == UPD_FAILED))
        updater_check();
    if (s.can_install && (s.state == UPD_AVAILABLE || s.state == UPD_FAILED)) {
        snprintf(desc, sizeof desc, tr("Downloads %s from GitHub and puts it over this install's program files. Your game "
                                       "files, saves and settings stay. After the restart the game code is rebuilt "
                                       "for the new version if it needs to be (a few minutes, once)."), s.latest);
        if (opt_action("Download and install", "", desc)) updater_install();
    }
    if (s.state == UPD_READY && opt_action("Restart now", "", "Starts the new version. Progress since your last save is lost."))
        updater_restart();
    if (s.page[0] && opt_action("What's new", "", "Opens the release's page on GitHub in your browser.")) SDL_OpenURL(s.page);
    if (s.state != UPD_UNCONFIGURED) {
        char repo[600];
        snprintf(repo, sizeof repo, "https://github.com/%s", updater_repo());
        if (opt_action("Project page", "", "Opens the project's GitHub page in your browser.")) SDL_OpenURL(repo);
        if (opt_toggle("Check at start", &g_settings.check_updates, true,
                       "Looks for a new release each time the game starts (in the background; only GitHub is contacted, "
                       "and nothing about you or your game is sent)."))
            settings_save();
    }
    steam_shortcut_draw(scale);
    opt_end();
}

// The DLC (Special Episode) added after the install: the player picks its folder, it is copied while the game goes on, and
// it is there from the next start (runtime/dlc.h). The folder chooser opens on the main thread (menu_apply_window_requests).
static void dlc_rows(void) {
    if (plat_configure_mode()) return;  // (the configuration program: no game to add it to, and no folder chooser)
    float f = 0;
    int s = dlc_state(&f);
    char value[96];
    const char *what = "Add", *desc = "Adds the DLC Special Episode from your own copy: choose its folder.\n\nThe game isn't installed "
                                      "or converted again. Your saves and settings stay as they are.";
    if (s == DLC_BUSY) {
        snprintf(value, sizeof value, tr_fmt("Preparing %.0f%%"), f * 100);
        what = value, desc = "The DLC's levels are being copied.\n\nYou can keep playing meanwhile.";
    } else if (s == DLC_BAD) {
        what = "Choose another folder", desc = "That folder isn't the DLC Special Episode.\n\nNothing was changed. You can choose another one.";
    } else if (s == DLC_FAILED) {
        what = "Try again", desc = "The DLC couldn't be copied. Make sure there's about 1 GB free and try again.";
    } else if (s == DLC_RESTART) {
        what = "Ready after a restart", desc = "The DLC Special Episode is copied. It will be in the title menu the next time you open the game.";
    } else if (s == DLC_ON) {
        what = "Added", desc = "The DLC Special Episode is added. You'll find it in the title menu.";
    }
    opt_section("DLC");
    if (opt_action("Special Episode", what, desc) && (s == DLC_NONE || s == DLC_BAD || s == DLC_FAILED)) g_want_dlc_dialog = true;
    if (s == DLC_RESTART && opt_action("Restart now", "", "Closes the game and opens it again, with the DLC.\n\nProgress since your "
                                                          "last save will be lost."))
        dlc_restart();
}

// Report a problem (owner 2026-12-14, above Quit): a report made now - this PC, the settings, this session's log, the
// last session's and the shader preparation's (runtime/diagnostics.c) - in the game's folder (reports/), its whole path
// shown, and its folder opened to attach the file. Nothing is sent. (No copy to the clipboard here: it froze the menu,
// owner 2026-12-14.)
static void report_rows(void) {
    static char path[1200];
    static int made;   // 0 not yet, 1 saved, -1 couldn't
    static bool unshown;  // the folder couldn't be opened
    opt_section("Report a problem");
    static std::string saved_desc;
    if (made > 0) saved_desc = std::string(tr("The report was saved here:")) + "\n" + path;
    if (opt_action("Create a report", made > 0 ? "Saved" : made < 0 ? "Couldn't save it" : "",
                   made > 0 ? saved_desc.c_str() :
                   "Saves a report for a bug report: this PC, your settings and the game's recent logs.\n\nNothing is "
                   "sent: you choose what to do with it.")) {
        made = diagnostics_write_report(path, sizeof path) ? 1 : -1;
        unshown = false;
        LOG("[report] from the menu: %s\n", made > 0 ? path : "couldn't be saved");
    }
    if (made <= 0) return;
    const char *a = strrchr(path, '/'), *b = strrchr(path, '\\');
    const char *name = a > b ? a + 1 : b ? b + 1 : path;
    static std::string show_desc;
    show_desc = std::string(tr(unshown ? "Couldn't open the folder" : "Opens its folder, so you can attach the file to the bug report.")) +
                "\n\n" + path;
    if (opt_action("Show the report file", name, show_desc.c_str())) unshown = !diagnostics_show_report(path);
}

// The last page (Game; it was Quit until the DLC came to it: owner 2026-12-10)
static void tab_quit(float scale) {
    // (owner 2026-12-06: only closing the game - Restore defaults, the crash reports and the menu recorder left out;
    // 2026-12-14: Report a problem back, above Quit)
    opt_begin("##quit", scale);
    dlc_rows();
    if (!plat_configure_mode()) report_rows();
    opt_section("Quit");
    if (opt_action("Quit to Desktop", "", "Progress since your last save will be lost.")) {  // (at once, no question: owner 2026-12-10)
        settings_save();
        SDL_Event q = {};
        q.type = SDL_EVENT_QUIT;
        SDL_PushEvent(&q);
    }
    opt_end();
}


// Restore defaults in game (Quit tab): the start page's confirmation (setup.mm restore_dialog), its words and its
// settings.c settings_restore_switch - the old file kept as a backup beside settings.ini
static void restore_dialog_ingame(float scale) {
    if (!g_restore_prompt) return;
    char id[128];
    snprintf(id, sizeof id, "%s###restore-defaults", tr("Restore defaults?"));
    if (!ImGui::IsPopupOpen(id)) ImGui::OpenPopup(id);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(ImGui::GetIO().DisplaySize.x * 0.9f, 900 * scale), 0), ImGuiCond_Always);
    if (!ImGui::BeginPopupModal(id, NULL, ImGuiWindowFlags_AlwaysAutoResize)) return;
    ImGui::TextWrapped("%s", tr("Every setting goes back to the default: the game looks and runs as on the Switch, fullscreen at "
                                "your display's resolution."));
    ImGui::Spacing();
    ImGui::TextWrapped("%s", tr("Kept: your controls, languages, graphics card and volume. Your current settings are saved "
                                "as a backup file next to settings.ini."));
    ImGui::Spacing();
    if (ImGui::Button(tr("Cancel"), ImVec2(136 * scale, 0)) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
        ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        g_restore_prompt = false;
        ImGui::CloseCurrentPopup();
    }
    ImGui::SetItemDefaultFocus();  // (Cancel first: a stray press doesn't reset everything)
    ImGui::SameLine();
    if (ImGui::Button(tr("Restore defaults")) || getenv("CTOAD_TEST_RESTORE_AUTO")) {
        char backup[600];
        g_restore_ok = settings_restore_switch(backup, sizeof backup);
        if (g_restore_ok && game_is_captain_toad()) { ct_settings(); settings_save(); }
        const char *base = backup + strlen(backup);
        while (base > backup && base[-1] != '/' && base[-1] != 92) base--;  // (92: a backslash)
        if (!g_restore_ok) snprintf(g_restore_note, sizeof g_restore_note, "%s", tr("The backup couldn't be written: nothing was changed."));
        else if (*base) snprintf(g_restore_note, sizeof g_restore_note, tr_fmt("Defaults restored. Your old settings: %s"), base);
        else snprintf(g_restore_note, sizeof g_restore_note, "%s", tr("Defaults restored."));
        LOG("[menu] restore defaults: %s\n", g_restore_note);
        g_restore_prompt = false;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

static void camera_speed(const char *label, int *value) {
    static const int pct[] = {25, 50, 75, 100, 150, 200, 300, 400};
    static const char *const names[] = {"25%", "50%", "75%", "100%", "150%", "200%", "300%", "400%"};
    int selected = 0;
    for (int k = 0; k < 8; k++) if (pct[k] <= *value) selected = k;
    if (choice(label, &selected, names, 8)) *value = pct[selected];
}

// The menu's own language (this menu and the configuration screen), apart from the game's text language (Controls)
static void tab_language(void) {
    opt_begin("##language", ImGui::GetFontSize() / 34);
    opt_section("Menu language");
    // the languages with a translation (runtime/ui/lang/), names in English so they show in any menu language: all the
    // game's (owner 2026-12-10; Canadian French takes French's), and Korean, Chinese and Brazilian Portuguese. Until one
    // is picked: the language the menu shows now (the game's when there's a translation for it, else English).
    static const char *const has_tr[] = {"en-US", "es", "es-419", "fr", "de", "it", "nl", "ja", "ko", "zh-CN", "pt-BR"};
    static int vals[MENU_LANG_COUNT];
    const char *names[MENU_LANG_COUNT];
    int nl = 0;
    for (int i = 1; i < MENU_LANG_COUNT; i++)
        for (const char *c : has_tr)
            if (!strcmp(c, g_language_codes[i])) vals[nl] = i, names[nl] = g_language_names[i], nl++;
    int now = 1;
    {
        const char *c = i18n_lang();
        for (int i = MENU_LANG_COUNT - 1; i >= 1; i--) if (!strncmp(c, g_language_codes[i], strlen(c))) now = i;
    }
    opt_next_dropdown();
    if (opt_choice_resolved("Menu language", &g_settings.menu_language, MENU_LANG_AUTO, vals, names, nl,
                            now, "This menu's own language, and the configuration screen's. Until you pick one: the "
                                 "game's language when the menu has a translation for it, else English. "
                                 "Changes at once. The game's own text language is System language, below."))
        settings_save();
    opt_section("System language");
    {   // what the game is told the console's language is: its text follows this (runtime/settings.c)
        // (owner 2026-12-10: the languages the game has, one for one)
        static int vals[N_GAME_LANGUAGES];
        const char *names[N_GAME_LANGUAGES];
        for (int i = 0; i < N_GAME_LANGUAGES; i++) vals[i] = g_game_languages[i].id, names[i] = g_game_languages[i].name;
        opt_next_dropdown();
        if (opt_choice_resolved("Language", &g_settings.language, LANG_AUTO, vals, names, N_GAME_LANGUAGES,
                                language_resolved(),
                                "The game's text language. Until you pick one it follows your system's language. "
                                "The game reads it only as it starts: Restart now (below) applies it.")) {
            settings_save();
        }
    }
    {   // (owner 2026-12-06) the game asks for its language only as it starts (services/am.c GetDesiredLanguage, twice
        // at boot) and loads its texts, fonts and lettered pictures from it - so a change takes a restart: in place
        // (main.c rt_request_reboot), the window staying. Shown once the setting differs from the one the game started
        // with; two presses, as the progress since the last save is lost.
        static std::string booted;
        static unsigned booted_gen = ~0u;
        extern unsigned g_menu_boot_gen;
        auto key = [] { return std::string(settings_language()); };
        if (booted_gen != g_menu_boot_gen) booted_gen = g_menu_boot_gen, booted = key();
        if (key() != booted) {
            static double asked_at = -10;
            double now = ImGui::GetTime();
            bool asking = now - asked_at < 4;
            opt_next_right();  // (owner 2026-12-06: its text on the right)
            if (opt_action("Restart now", asking ? "Press again to confirm" : "",
                           "Starts the game again at once, in the language chosen above - the window stays open. "
                           "Progress since the game last saved is lost. Press twice: the first press asks.")) {
                if (asking) {
                    asked_at = -10;
                    LOG("[menu] restart for the game's language (%s)\n", key().c_str());
                    rt_request_reboot(1);  // (RT_REBOOT_GAME)
                } else asked_at = now;
            }
        }
    }

    opt_end();
}

// Controls (owner 2026-12-06): the button mapping - the keyboard / mouse and controller bindings table on its own
// (owner 2026-12-06: in game, rows after the mockup "controls-list.html", player 2's controller left out for now; the
// start page keeps the table)
extern "C" void controls_bind_rows(void);  // controls_ui.mm
// Layout (owner 2026-12-06): the controller drawn with what each button does in the game, after the mockup
// "controls-menu.html" - only to look at (controls_ui.mm)
extern "C" void controls_layout_page(void);
static void tab_controls(void) {
    opt_begin("##bindings", ImGui::GetFontSize() / 34);
    if (g_ov) controls_bind_rows();
    else {
        opt_section("Controls");
        controls_bindings_draw(ImGui::GetFontSize() / 34);
    }
    opt_end();
}

// Accessibility (was Controls, owner 2026-12-06): the controller, sticks, mouse and their defaults
static void tab_about(void) {
    opt_begin("##controls", ImGui::GetFontSize() / 34);
    // Two players (not in version 1.0): what each player sets to their own taste in a section of their own, Player 1
    // (the rows as for one) and Player 2; what is the game's or the machine's stays above, for both (owner 2026-12-13,
    // overlay-menu/accessibility-players-mockup.html)
    const bool two = ct_two_players_offered();
    auto camera_rows = [&]() {
        // (owner 2026-12-10: the game's own options, out of its pause menu - hle/captain_toad.c stage_control)
        bool camera = false;
        camera |= opt_toggle("Invert camera left / right", &g_settings.camera_invert_x, false,
                             "Moving the right stick left turns the camera right instead.");
        camera |= opt_toggle("Invert camera up / down", &g_settings.camera_invert_y, false,
                             "Moving the right stick up turns the camera down instead.");
        camera |= opt_toggle("Invert first person up / down", &g_settings.camera_invert_first_y, false,
                             "The same for up and down while you look through Toad's eyes.");
        if (camera) g_settings.camera_invert_set = true;
    };
    auto aim_row = [&]() {
        {   // runtime/hle/input.c input_ct_aim (owner 2026-12-07: one way at a time)
            static const char *const names[] = {"Gyro", "Right stick", "Touchpad"};
            opt_choice("Move the cursor with", &g_settings.cursor_aim, names, 3, 0,
                       "What moves the game's cursor. Gyro: tilt the controller. Right stick: hold L2 / ZL and move the right "
                       "stick - L2 / ZL no longer centres the camera then: press the left stick (L3) to line the camera up "
                       "behind Toad. Touchpad (PlayStation "
                       "controllers): slide a finger on it, like a laptop's. A controller without the one chosen uses the "
                       "right stick. Pressing or tapping the touchpad touches, except with the right stick (R2 / ZR touches).");
        }
    };
    auto gyro_rows = [&]() {
        opt_toggle("Invert gyro X", &g_settings.motion_invert_x, false,
                   "If a motion move goes the wrong way on your controller: X turns tilting forward / back the other way "
                   "round.");
        opt_toggle("Invert gyro Y", &g_settings.motion_invert_y, false,
                   "If a motion move goes the wrong way on your controller: Y turns turning left / right the other way round.");
        opt_int_slider("Gyro sensitivity", &g_settings.motion_gyro_sens, 25, 400, 5, 100, "%d%%",
                       "How far turning the controller turns what the game aims with motion. 100% is the controller's own "
                       "movement.");
    };
    auto vibration_rows = [&]() {
        opt_toggle("Vibration", &g_settings.rumble, true,
                   "The controller's rumble, as the game sends it (the Switch's HD rumble on the controller's motors). Off: "
                   "no rumble at all. DualSense and Switch Pro controllers use their own motors through it.");
        {
            static const int pct[] = {25, 50, 75, 100};
            static const char *const names[] = {"25%", "50%", "75%", "100%"};
            int i = 3;
            for (int k = 0; k < 4; k++) if (pct[k] == g_settings.rumble_strength) i = k;
            if (!g_settings.rumble) opt_disable_next();
            opt_next_dropdown();
            if (opt_choice("Vibration strength", &i, names, 4, 3, "How strong the controller's rumble is.", false))
                g_settings.rumble_strength = pct[i];
        }
    };
    // (owner 2026-12-13: with two players right below Controller, before the players' sections - it was below them)
    auto dualsense_rows = [&]() {
        opt_section("DualSense");
        // (owner 2026-12-09; when they work: hle/input.c input_ct_triggers)
        if (!g_settings.rumble) opt_disable_next();
        opt_toggle("Adaptive triggers", &g_settings.adaptive_triggers, true,
                   "DualSense controllers: R2 vibrates and resists with what the cursor touches - enemies, coins, switches. For "
                   "each player with a DualSense who moves the cursor with the gyro or the right stick: not with the touchpad, "
                   "the mouse or another controller. Needs Vibration on. Off: R2 stays loose.");
        // (owner 2026-12-11: the sounds the owner chose, hle/ct_sounds.c; played by hle/renhdrum.c)
        opt_toggle("Controller speaker", &g_settings.pad_speaker, true,
                   "Some of the game's sounds - the level book, the touch panels, items, power-ups, damage - come from the "
                   "DualSense's speaker instead of the PC's. Player 1's controller only.");
        if (!g_settings.pad_speaker) opt_disable_next();
        opt_int_slider("Speaker volume", &g_settings.pad_speaker_volume, 0, 100, 5, 60, "%d%%",
                       "How loud the DualSense's speaker plays those sounds.");
    };
    if (!two) {
        opt_section("Camera");
        camera_rows();
    }

    opt_section("Controller");
    {   // (owner 2026-12-09: Auto, switching as you play, in place of "Connected controller")
        static const int vals[] = {PROMPTS_AUTO, PROMPTS_KEYBOARD, PROMPTS_SWITCH, PROMPTS_XBOX, PROMPTS_PLAYSTATION};
        static const char *const names[] = {"Auto", "Keyboard and mouse", "Switch", "Xbox", "PlayStation"};
        int i = 0;
        for (int k = 0; k < 5; k++) if (vals[k] == g_settings.prompts) i = k;
        opt_next_dropdown();
        if (opt_choice("Button prompts", &i, names, 5, 0,
                       "The game's button icons. Auto switches them as you play: the keys you bound after you use the "
                       "keyboard or mouse, the controller's own buttons after you use a controller. Keyboard and mouse, "
                       "Switch, Xbox and PlayStation always show those.", false))
            g_settings.prompts = vals[i];
    }
    if (ct_touch_menu_offered()) {  // (owner 2026-12-16: hle/input.c note_pointer - only what is shown, not what works; hidden for now)
        static const char *const names[] = {"Auto", "Touch", "Mouse"};
        opt_choice("Touch screen", &g_settings.touch_screen, names, 3, 0,
                   "What the tutorials show when you tap or click: a finger on the screen, or the mouse. Auto: the "
                   "finger after a tap on a handheld's screen, and in game mode (gamescope, where a tap reaches the "
                   "game as a mouse click) after any click. Touch or Mouse always show that one. Only what is shown "
                   "changes: the touch screen and the mouse both keep working whichever you choose.");
    }
    opt_toggle("Motion controls", &g_settings.motion, true,
               "The controller's gyro and accelerometer for the game's motion moves: tilt or shake it where the game "
               "asks. Needs a controller with motion sensors (PlayStation, Switch Pro).");
    if (!two) aim_row(), gyro_rows();
    {   // Calibrate gyro (runtime/hle/input.c input_motion_calibrate)
        int st = input_motion_calibration();
        if (st == 1 || st < 0) opt_disable_next();
        if (opt_action("Gyro calibration", st == 1 ? "Calibrating..." : st == 2 ? "Done" : "Calibrate",
                       st < 0 ? "No controller with a gyro is connected." :
                       st == 1 ? "Calibrating: keep the controller still..." :
                       st == 2 ? "Done: the offset is saved and used from now on." :
                       "Lay the controller flat and still, then press it: its gyro's offset at rest is measured (2 "
                       "seconds) and saved. Use it if the game sees motion while the controller lies still."))
            input_motion_calibrate();
    }
    {   // DSU motion (runtime/hle/dsu.c, #156)
        int st = dsu_status();
        opt_toggle("Motion from a DSU server", &g_settings.dsu, false,
                   st == 2 ? "Receiving motion from the DSU server." :
                   g_settings.dsu ? "Waiting for a DSU server on this PC (127.0.0.1, port 26760; settings.ini dsu_host, dsu_port, "
                                    "dsu_slot change it)." :
                   "Gyro and accelerometer from a DSU (cemuhook) server - DS4Windows, BetterJoy, Handheld "
                   "Companion - instead of the controller: for controllers whose motion the game can't read itself, such "
                   "as with Steam Input on. When the server stops sending, the controller's own sensors are used again.");
    }
    if (!two) vibration_rows();
#ifdef _WIN32
    {   // runtime/switch2*.c (settings.ini `switch2`; 2 also logs every Bluetooth device, kept as it is here)
        bool on = g_settings.switch2 != 0;
        if (opt_toggle("Switch 2 controllers (Bluetooth)", &on, false,
                       "The Switch 2 Pro Controller and Joy-Con 2 over Bluetooth, with their gyro and the game's HD rumble "
                       "- no other program needed. Applies at the next start. Then hold the small Sync button on the "
                       "controller until its lights sweep; after that any button reconnects it. Don't pair it in "
                       "Windows' Bluetooth settings: the game connects it."))
            g_settings.switch2 = on;
    }
#endif

    if (two) {
        dualsense_rows();
        // (owner 2026-12-13: "Move the cursor with" first in each player's section - it was lost among the rest)
        opt_section("Player 1");
        aim_row();
        camera_rows();
        gyro_rows();
        vibration_rows();

        // (hle/input.c input_p2_aim, input_p2_motion_event, input_vibration; hle/input_players.c its camera)
        ImGui::PushID("p2");  // (the same labels as player 1's rows: their own ImGui IDs)
        opt_section("Player 2");
        {
            static const char *const names[] = {"Gyro", "Right stick", "Touchpad"};
            opt_choice("Move the cursor with", &g_settings.p2_cursor_aim, names, 3, 0,
                       "What moves the second player's cursor, on their own controller. Gyro: tilt the controller. Right "
                       "stick: hold L2 / ZL and move the right stick. Touchpad (PlayStation controllers): slide a finger on "
                       "it. A controller without the one chosen uses the right stick. The keyboard and mouse use the mouse.");
        }
        opt_toggle("Invert camera left / right", &g_settings.p2_camera_invert_x, false,
                   "Moving player 2's right stick left turns the camera right instead.");
        opt_toggle("Invert camera up / down", &g_settings.p2_camera_invert_y, false,
                   "Moving player 2's right stick up turns the camera down instead.");
        opt_toggle("Invert gyro X", &g_settings.p2_motion_invert_x, false,
                   "If a motion move goes the wrong way on player 2's controller: X turns tilting forward / back the other "
                   "way round.");
        opt_toggle("Invert gyro Y", &g_settings.p2_motion_invert_y, false,
                   "If a motion move goes the wrong way on player 2's controller: Y turns turning left / right the other "
                   "way round.");
        opt_int_slider("Gyro sensitivity", &g_settings.p2_motion_gyro_sens, 25, 400, 5, 100, "%d%%",
                       "How far turning player 2's controller turns their cursor. 100% is the controller's own movement.");
        opt_toggle("Vibration", &g_settings.p2_rumble, true,
                   "Player 2's controller's rumble, as the game sends it. Off: no rumble on it at all.");
        {
            static const int pct[] = {25, 50, 75, 100};
            static const char *const names[] = {"25%", "50%", "75%", "100%"};
            int i = 3;
            for (int k = 0; k < 4; k++) if (pct[k] == g_settings.p2_rumble_strength) i = k;
            if (!g_settings.p2_rumble) opt_disable_next();
            opt_next_dropdown();
            if (opt_choice("Vibration strength", &i, names, 4, 3, "How strong player 2's controller's rumble is.", false))
                g_settings.p2_rumble_strength = pct[i];
        }
        ImGui::PopID();
    }

    if (!two) dualsense_rows();

    opt_section("Sticks");
    opt_int_slider("Left stick deadzone", &g_settings.stick_deadzone_l, 0, 50, 1, 5, "%d%%",
                   "How far the left stick moves before it counts. Raise it if Toad moves on his own. The default is 5%.");
    opt_int_slider("Right stick deadzone", &g_settings.stick_deadzone_r, 0, 50, 1, 5, "%d%%",
                   "How far the right stick moves before it counts. Raise it if the camera or the map pointer moves on "
                   "its own (the map's pointer drifting away from what you select is a sign of it). The default is 5%.");
    {
        float v[2][2];
        input_stick_now(0, &v[0][0], &v[0][1]);
        input_stick_now(1, &v[1][0], &v[1][1]);
        static char note[160];
        snprintf(note, sizeof note, tr("Now: left %3.0f%%, right %3.0f%% of a full tilt"),
                 100 * sqrtf(v[0][0] * v[0][0] + v[0][1] * v[0][1]), 100 * sqrtf(v[1][0] * v[1][0] + v[1][1] * v[1][1]));
        opt_next_note(note);
    }
    opt_int_slider("Left stick range", &g_settings.stick_range_l, 50, 150, 5, 100, "%d%%",
                   "How much of a full tilt the left stick's end gives. Above 100% a full tilt comes before the stick's "
                   "end (a worn or small stick that doesn't reach it); below 100% the stick's end gives less.");
    opt_int_slider("Right stick range", &g_settings.stick_range_r, 50, 150, 5, 100, "%d%%",
                   "How much of a full tilt the right stick's end gives. Above 100% a full tilt comes before the stick's "
                   "end; below 100% the stick's end gives less.");

    opt_section("Mouse");
    opt_int_slider("Mouse horizontal speed", &g_settings.mouse_sensitivity, 25, 400, 5, 100, "%d%%",
                   "How far the camera turns left and right for a mouse movement. The camera turns as far as the mouse "
                   "moves, at once - no easing as with a stick.");
    opt_int_slider("Mouse vertical speed", &g_settings.mouse_sensitivity_y, 25, 400, 5, 100, "%d%%",
                   "How far the camera turns up and down for a mouse movement.");
    opt_int_slider("Mouse smoothing", &g_settings.mouse_smoothing, 0, 90, 10, 0, "%d%%",
                   "Evens out the camera's steps when the mouse moves: each update blends in the ones before. The camera "
                   "still turns as far in total, slightly later. 0%: raw, as the mouse moves.");
    opt_toggle("Invert mouse left / right", &g_settings.mouse_invert_x, false,
               "Moving the mouse left turns the camera right instead.");
    opt_toggle("Invert mouse up / down", &g_settings.mouse_invert_y, false,
               "Moving the mouse up turns the camera down instead.");
    opt_toggle("Mouse in menus", &g_settings.mouse_menus, true,
               "In the game's own menus: right click or the mouse's Back button goes back (B), the wheel moves up and "
               "down. Mouse buttons you bound to something else keep that binding. Not while you play. Left click "
               "always touches the screen where the pointer is, with this on or off.");

    // (owner 2026-12-06: the bindings table has its own tab now, Controls - tab_controls; this one is Accessibility)
    opt_section("Defaults");
    {   // (two presses: the first asks, so a stray press doesn't undo the player's setup)
        static double asked_at = -10, done_at = -10;
        double now = ImGui::GetTime();
        static bool test_once;  // (CTOAD_TEST_RESTORE_CONTROLS=1, tests: both presses once the page shows)
        if (!test_once && getenv("CTOAD_TEST_RESTORE_CONTROLS")) test_once = true, asked_at = now;
        bool asking = now - asked_at < 4, done = now - done_at < 4;
        if (opt_action("Restore control defaults", asking ? "Press again to confirm" : done ? "Done" : "",
                       "Vibration, motion (gyro), sticks and deadzones, the mouse and the controller type go back to "
                       "their defaults - as on the Switch where the Switch has the setting. Your button bindings stay "
                       "(the buttons above the table reset those). Press twice: the first press asks.") ||
            (asking && getenv("CTOAD_TEST_RESTORE_CONTROLS"))) {
            if (asking) {
                settings_restore_controls();
                { ct_settings(); settings_save(); }
                asked_at = -10, done_at = now;
            } else asked_at = now;
        }
    }
    opt_end();
}

unsigned g_menu_boot_gen;  // (counts the game's boots: Language > Restart now compares with the language it began)
// Reboot (runtime/main.c): the game is gone - menu and name dialog close; the ImGui context stays.
RT_ON_RESET(menu_reset) {
    g_menu_boot_gen++;
    set_open(false);
    g_kbd = 0;
    osk_cancel();
    pthread_mutex_lock(&q_lock);
    q_events.clear();
    pthread_mutex_unlock(&q_lock);
}

static void keyboard_draw(ImGuiIO &io, float scale) {
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 120));
    float w = fminf(io.DisplaySize.x * 0.9f, 1100 * scale);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, 0), ImGuiCond_Always);
    ImGui::Begin("##kbd", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PushFont(g_font_big);
    ImGui::TextUnformatted(tr("Enter your name"));
    ImGui::PopFont();
    static bool was_open, was_pad;
    bool pad = g_last_pad.load(), appearing = !was_open || pad != was_pad;  // (switching device: focus the new one)
    was_open = true, was_pad = pad;
    if (!pad) {  // keyboard: type straight into the field
        if (appearing) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(-1);
        ImGui::PushFont(g_font_big);
        ImGui::InputText("##name", g_kbd_text, (size_t)(g_kbd_max * 4 + 1 < (int)sizeof g_kbd_text ? g_kbd_max * 4 + 1 : sizeof g_kbd_text),
                         ImGuiInputTextFlags_CallbackCharFilter,
                         [](ImGuiInputTextCallbackData *d) -> int { return d->EventChar < 0x20 ? 1 : 0; });
        ImGui::PopFont();
        if ((int)strlen(g_kbd_text) > g_kbd_max) g_kbd_text[g_kbd_max] = 0;
        ImGui::TextDisabled(tr_fmt("Enter  confirm      Esc  cancel      (%d / %d)"), (int)strlen(g_kbd_text), g_kbd_max);
    } else {  // controller: on-screen keyboard (osk.mm, shared with our menus' text fields)
        int r = osk_keys(g_kbd_text, sizeof g_kbd_text, g_kbd_max, appearing, scale, g_font_big);
        if (r) g_kbd = r > 0 ? 2 : 3;  // (Start / + confirms in menu_handle_event too)
    }
    ImGui::End();
    if (g_kbd.load() != 1) was_open = false;
}

static void notice_draw(ImGuiIO &io, float scale) {
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 140));
    float w = fminf(io.DisplaySize.x * 0.9f, 1000 * scale);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, 0), ImGuiCond_Always);
    ImGui::Begin("##note", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                     ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PushFont(g_menu_font_big);
    ImGui::TextUnformatted(g_note_title);
    ImGui::PopFont();
    ImGui::PushFont(g_menu_font);
    ImGui::Spacing();
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted(g_note_text);
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    static bool was_open;
    if (!was_open) ImGui::SetKeyboardFocusHere(), ImGui::SetNavCursorVisible(true);  // (the controller's cursor on OK)
    was_open = true;
    // OK: clicked, A on it, or any face button / + (only one choice: whichever the player's layout calls A)
    if (ImGui::Button("OK", ImVec2(200 * scale, 0)) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadStart, false))
        g_note = 2;
    ImGui::PopFont();
    ImGui::End();
    if (g_note.load() != 1) was_open = false;
}

// Game thread (runtime/hle/applets.c): the notice over the last frame until the player closes it.
extern "C" void menu_notice_run(const char *title, const char *text) {
    extern void backend_represent(void);
    snprintf(g_note_title, sizeof g_note_title, "%s", title);
    snprintf(g_note_text, sizeof g_note_text, "%s", text);
    input_reset();
    g_note = 1;
    while (g_note.load() == 1 && !g_rt_unwind) {  // ~60 Hz (a reboot closes it)
        uint64_t t0 = SDL_GetTicks();
        backend_represent();
        uint64_t dt = SDL_GetTicks() - t0;
        if (dt < 16) SDL_Delay((uint32_t)(16 - dt));
    }
    g_note = 0;
    input_reset();  // (the button that closed it doesn't reach the game)
}

// Player 2's controller (owner 2026-12-12: a small window in place of the Accessibility option; a carousel since the
// mockup overlay-menu/player2-device-mockup.html): the game asked for two players (hle/input.c ShowControllerSupport,
// the Switch's own "connect the controllers" applet). One device at a time - player 1's controller first, the others,
// then the keyboard and mouse - drawn as the Layout tab's (controls_ui.mm), its name, "Player 1" / its connection / its
// battery, a dash per device; the cursor starts on the last choice (no label). L / R (Q / E, Left / Right, a click on
// ‹ ›) change it; A / Enter or the button choose; B / Esc: one player, as backing out of the Switch's applet. A button
// pressed on another controller brings it up, its drawing glowing (pick_ping). A controller plugged in meanwhile shows up.
extern "C" void controls_device_draw(ImDrawList *dl, ImVec2 a, ImVec2 b, int style);
static float hint_icon(ImDrawList *dl, ImVec2 at, float h, const char *tok, bool pad, int fam, float scale);
static int hint_force(void);
struct PickItem { uint32_t id; int style, conn, bat; bool p1; char name[96]; };  // (conn: 0 -, 1 USB, 2 wireless; bat: % or -1)
extern "C" bool input_kbm_last(void);
static int pick_items(PickItem *it, int max) {
    int n = 0, count = 0;
    SDL_JoystickID *pads = SDL_GetGamepads(&count);
    uint32_t primary = input_primary_id();
    // Player 1's device: the keyboard and mouse when they were used last (owner 2026-12-14: playing on the keyboard, the
    // window called the DualSense player 1's - as input_p2_choice's "auto" already judged it), else its controller
    const bool kbm_p1 = !primary || input_kbm_last();
    auto add_kbm = [&]() {  // (the keyboard and mouse: player 2's only beside a controller)
        if (!count) return;
        PickItem &x = it[n++];
        x = PickItem{};
        x.id = INPUT_P2_KBM, x.style = 3, x.bat = -1, x.p1 = kbm_p1;
        snprintf(x.name, sizeof x.name, "%s", tr("Keyboard and mouse"));
    };
    if (kbm_p1) add_kbm();  // (player 1's first)
    for (int pass = 0; pass < 2; pass++)  // (player 1's first)
        for (int i = 0; i < count && n < max - 1; i++) {
            if ((pads[i] == primary) != (pass == 0)) continue;
            PickItem &x = it[n++];
            x = PickItem{};
            x.id = pads[i], x.p1 = !kbm_p1 && pads[i] == primary, x.bat = -1;
            // (a controller without a drawing of its own: its family's - PS4 the DualSense, 360 the Xbox; Nintendo's the
            // Joy-Con; any other the Xbox-style)
            SDL_GamepadType t = SDL_GetGamepadTypeForID(pads[i]);
            bool nin = t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO || t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT ||
                       t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT || t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR;
            x.style = nin ? 2 : t == SDL_GAMEPAD_TYPE_PS3 || t == SDL_GAMEPAD_TYPE_PS4 || t == SDL_GAMEPAD_TYPE_PS5 ? 1 : 0;
            const char *name = SDL_GetGamepadNameForID(pads[i]);
            int same = 1;  // (two of the same: "... 2")
            for (int j = 0; j < i; j++) {
                const char *o = SDL_GetGamepadNameForID(pads[j]);
                same += name && o && !strcmp(name, o);
            }
            if (same > 1) snprintf(x.name, sizeof x.name, "%s %d", name ? name : tr("Controller"), same);
            else snprintf(x.name, sizeof x.name, "%s", name ? name : tr("Controller"));
            if (SDL_Gamepad *gp = SDL_GetGamepadFromID(pads[i])) {
                SDL_JoystickConnectionState c = SDL_GetGamepadConnectionState(gp);
                x.conn = c == SDL_JOYSTICK_CONNECTION_WIRED ? 1 : c == SDL_JOYSTICK_CONNECTION_WIRELESS ? 2 : 0;
                int pct = -1;
                SDL_PowerState ps = SDL_GetGamepadPowerInfo(gp, &pct);
                if ((ps == SDL_POWERSTATE_ON_BATTERY || ps == SDL_POWERSTATE_CHARGING) && pct >= 0) x.bat = pct;
            }
        }
    if (!kbm_p1) add_kbm();
    SDL_free(pads);
    return n;
}
static void pick_draw(ImGuiIO &io, float scale) {
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 140));
    float u = 36 * scale / 13;  // (ov_unit with the menu's font)
    const float W = 380 * u, H = 364 * u;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(W, H), ImGuiCond_Always);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 1));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1, 1, 1, 0.14f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("##p2pick", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                       ImGuiWindowFlags_NoNav);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
    ImGui::PushFont(g_menu_font);
    u = ov_unit();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImFont *f = ImGui::GetFont();
    ImVec2 wp = ImGui::GetWindowPos();
    float cx = wp.x + W * 0.5f, ln = ov_line(u);
    auto centred = [&](float size, float y, ImU32 col, const char *t) {
        dl->AddText(f, size, ImVec2(floorf(cx - f->CalcTextSizeA(size, FLT_MAX, 0, t).x * 0.5f), y), col, t);
    };

    PickItem items[10];
    int n = pick_items(items, 10);
    static uint32_t cur_id;
    static int dir = 1;
    static double changed = -10, pinged = -10;
    static bool was_open;
    double now = ImGui::GetTime();
    if (!was_open) {  // (the last choice; else what it would be - a controller player 1 isn't using)
        cur_id = n ? input_p2_choice(g_settings.p2_device, NULL) : 0, dir = 1, changed = now, pinged = -10;
        g_pick_ping = 0;
    }
    int cur = 0;
    for (int i = 0; i < n; i++) if (items[i].id == cur_id) cur = i;
    if (uint32_t pg = g_pick_ping.exchange(0))
        for (int i = 0; i < n; i++)
            if (items[i].id == pg) {
                if (i != cur) dir = i > cur ? 1 : -1, changed = now;
                cur = i, pinged = now;
            }
    auto step = [&](int d) {
        if (n < 2) return;
        dir = d, cur = (cur + d + n) % n, changed = now;
    };
    bool to_choose = false, to_cancel = false;
    {
        auto any = [](std::initializer_list<ImGuiKey> ks) {
            for (ImGuiKey k : ks) if (ImGui::IsKeyPressed(k)) return true;
            return false;
        };
        if (any({ImGuiKey_GamepadL1, ImGuiKey_Q, ImGuiKey_LeftArrow, ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadLStickLeft})) step(-1);
        if (any({ImGuiKey_GamepadR1, ImGuiKey_E, ImGuiKey_RightArrow, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadLStickRight})) step(1);
        to_choose = ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false) || ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
                    ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false) || ImGui::IsKeyPressed(ImGuiKey_Space, false);
        to_cancel = ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false);  // (Esc: menu_handle_event)
    }

    float x0 = wp.x + 18 * u, x1 = wp.x + W - 18 * u, y = wp.y + 16 * u;
    centred(16 * u, y, ov_col(229, 229, 229), tr("What does player 2 play with?"));
    y += 19 * u + 10 * u;
    dl->AddRectFilled(ImVec2(x0, y), ImVec2(x1, y + ln), ov_col(255, 255, 255, 0.18f));
    y += ln + 16 * u;
    // the stage: ‹ the drawing ›
    const float stage_h = 150 * u, dw = 270 * u, dh = 140 * u;
    if (!n) {  // (no controller: player 2 can't have the keyboard either)
        const char *t = tr("Connect a controller for player 2.");
        centred(14 * u, y + stage_h * 0.5f - 7 * u, ov_col(154, 156, 161), t);
    } else {
        const PickItem &x = items[cur];
        for (int side = 0; side < 2; side++) {  // (‹ ›: as the menu's choices, light, gold under the mouse)
            ImVec2 a(side ? x1 - 30 * u : x0, y + stage_h * 0.5f - 30 * u);
            ImGui::SetCursorScreenPos(a);
            ImGui::PushID(side);
            if (ImGui::InvisibleButton("##chev", ImVec2(30 * u, 60 * u)) && n > 1) step(side ? 1 : -1);
            bool hov = ImGui::IsItemHovered() && n > 1;
            ImGui::PopID();
            if (n < 2) continue;
            float mx = a.x + 15 * u, my = a.y + 30 * u, k = side ? 1 : -1;
            ImVec2 pts[3] = {ImVec2(mx - 3 * u * k, my - 8 * u), ImVec2(mx + 3 * u * k, my), ImVec2(mx - 3 * u * k, my + 8 * u)};
            dl->AddPolyline(pts, 3, hov ? ov_col(OV_ACCENT_BRIGHT) : ov_col(184, 186, 192), 0, 2 * u);
        }
        // (a press on it: its drawing glows twice, as the mockup's drop shadow)
        float since = (float)(now - pinged);
        if (since < 1) {
            float k = sinf(fmodf(since, 0.5f) / 0.5f * 3.14159265f);
            for (int i = 0; i < 10; i++)
                dl->AddEllipseFilled(ImVec2(cx, y + stage_h * 0.5f), ImVec2(dw * (0.36f + 0.02f * i), dh * (0.40f + 0.025f * i)),
                                     ov_col(OV_ACCENT, 0.045f * k));
        }
        // the drawing, sliding in from the side it comes from (0.15 s)
        float t = fminf(1, (float)(now - changed) / 0.15f), e = 1 - (1 - t) * (1 - t);
        int v0 = dl->VtxBuffer.Size;
        controls_device_draw(dl, ImVec2(cx - dw * 0.5f, y + (stage_h - dh) * 0.5f), ImVec2(cx + dw * 0.5f, y + (stage_h + dh) * 0.5f), x.style);
        if (e < 1)
            for (int i = v0; i < dl->VtxBuffer.Size; i++) {
                ImDrawVert &vt = dl->VtxBuffer[i];
                vt.pos.x += dir * 14 * u * (1 - e);
                vt.col = (vt.col & ~IM_COL32_A_MASK) | ((ImU32)(((vt.col >> IM_COL32_A_SHIFT) & 0xFF) * e) << IM_COL32_A_SHIFT);
            }
    }
    y += stage_h;
    if (n) {
        const PickItem &x = items[cur];
        centred(14 * u, y, ov_col(229, 229, 229), x.name);
        y += 16.5f * u + 3 * u;
        // the line under it: Player 1 (gold) · the connection · the battery
        float fs = 11 * u, gap = 5 * u, bw = 14 * u, bh = 7 * u;
        const char *parts[3];
        int np = 0;
        if (x.p1) parts[np++] = tr("Player 1");
        if (x.conn) parts[np++] = x.conn == 1 ? "USB" : tr("Wireless");
        char pct[16] = "";
        if (x.bat >= 0) snprintf(pct, sizeof pct, "%d %%", x.bat), parts[np++] = pct;
        float w = 0, dotw = f->CalcTextSizeA(fs, FLT_MAX, 0, "·").x;
        for (int i = 0; i < np; i++)
            w += (i ? gap + dotw + gap : 0) + f->CalcTextSizeA(fs, FLT_MAX, 0, parts[i]).x + (parts[i] == pct ? bw + 4 * u : 0);
        float tx = floorf(cx - w * 0.5f), ty = y + (14.3f * u - fs) * 0.5f;
        const ImU32 dim = ov_col(154, 156, 161);
        for (int i = 0; i < np; i++) {
            if (i) {
                dl->AddText(f, fs, ImVec2(tx + gap, ty), dim, "·");
                tx += gap + dotw + gap;
            }
            if (parts[i] == pct) {  // (a little battery, filled to its charge)
                float by = ty + (fs - bh) * 0.5f + 0.5f * u;
                dl->AddRect(ImVec2(tx, by), ImVec2(tx + bw, by + bh), dim, 2 * u * 0.5f, 0, ln);
                float fw = (bw - 2 * ln - 2) * x.bat / 100.0f;
                if (fw > 0) dl->AddRectFilled(ImVec2(tx + ln + 1, by + ln + 1), ImVec2(tx + ln + 1 + fw, by + bh - ln - 1), dim);
                tx += bw + 4 * u;
            }
            dl->AddText(f, fs, ImVec2(tx, ty), i == 0 && x.p1 ? ov_col(OV_ACCENT_BRIGHT) : dim, parts[i]);
            tx += f->CalcTextSizeA(fs, FLT_MAX, 0, parts[i]).x;
        }
        y += 14.3f * u + 10 * u;
        // a dash for each device, the one shown in gold
        float tw = n * 12 * u + (n - 1) * 6 * u, dx = floorf(cx - tw * 0.5f);
        for (int i = 0; i < n; i++)
            dl->AddRectFilled(ImVec2(dx + i * 18 * u, y), ImVec2(dx + i * 18 * u + 12 * u, y + 3 * u),
                              i == cur ? ov_col(OV_ACCENT) : ov_col(255, 255, 255, 0.22f));
        y += 3 * u + 14 * u;
        // Choose: the installer's button, always with the cursor on it (setup.mm pg_button)
        ImVec2 a(cx - dw * 0.5f, y), b(cx + dw * 0.5f, y + 36 * u);
        ImGui::SetCursorScreenPos(a);
        if (ImGui::InvisibleButton("##choose", ImVec2(dw, 36 * u))) to_choose = true;
        bool held = ImGui::IsItemActive();
        if (held) {  // (pressed: a little smaller)
            float k = 0.01f;
            a = ImVec2(a.x + dw * k, a.y + 36 * u * k), b = ImVec2(b.x - dw * k, b.y - 36 * u * k);
        }
        float o = 1.1f * u, o2 = 2.6f * u;
        dl->AddRectFilled(a, b, ov_col(255, 255, 255), 2 * u);
        dl->AddRectFilled(ImVec2(a.x + o, a.y + o), ImVec2(b.x - o, b.y - o), ov_col(10, 10, 10), 1.5f * u);
        dl->AddRectFilled(ImVec2(a.x + o2, a.y + o2), ImVec2(b.x - o2, b.y - o2), ov_col(OV_ACCENT), 1 * u);
        centred(14 * u, (a.y + b.y) * 0.5f - 7 * u, ov_col(10, 10, 10), tr("Select"));
    } else {
        y += 16.5f * u + 3 * u + 14.3f * u + 10 * u + 3 * u + 14 * u;
        to_choose = false;
    }
    y += 36 * u + 30 * u;

    // the hints, centred: Change, Choose, One player - player 1's own buttons, or the keys (hint_bar_ov's)
    {
        bool pad = hint_force() >= 0 ? hint_force() < 3 : g_last_pad.load();
        int fam = !pad ? 0 : hint_force() >= 0 ? hint_force() : input_pad_family();
        const char *items_h[3][2] = {
            {pad ? (fam == 2 ? "L1 / R1" : fam == 1 ? "LB / RB" : "L / R") : "Q / E", "Change"},
            {pad ? (fam == 2 ? "Cross" : "A") : "Enter", "Select"},
            {pad ? (fam == 2 ? "Circle" : "B") : "Esc", "One player"}};
        float fs = 13 * u, kh = 15 * u, hx[3][2];
        int first = n > 1 ? 0 : n ? 1 : 2;  // (nothing to change between / to choose: those hints left out)
        int v0 = dl->VtxBuffer.Size;
        float hxp = wp.x, cy = y + kh * 0.5f;  // (drawn from the window's left, then centred: text outside it is dropped)
        for (int i = first; i < 3; i++) {
            if (i > first) hxp += 24 * u;
            hx[i][0] = hxp;
            char buf[32];
            snprintf(buf, sizeof buf, "%s", items_h[i][0]);
            for (char *t = buf; t && *t;) {
                char *sep = strstr(t, " / ");
                if (sep) *sep = 0;
                if (pad) hxp += hint_icon(dl, ImVec2(hxp, cy - kh * 0.5f), kh, t, true, fam, scale);
                else hxp += ov_keycap(dl, ImVec2(hxp, cy - kh * 0.5f), t, kh / 17);
                if (sep) hxp += 4 * u;
                t = sep ? sep + 3 : NULL;
            }
            hxp += 7 * u;
            const char *what = tr(items_h[i][1]);
            dl->AddText(f, fs, ImVec2(hxp, cy - fs * 0.55f), ov_col(229, 229, 229), what);
            hxp += f->CalcTextSizeA(fs, FLT_MAX, 0, what).x;
            hx[i][1] = hxp;
        }
        float dx = floorf(cx - (hxp - wp.x) * 0.5f) - wp.x;
        for (int i = v0; i < dl->VtxBuffer.Size; i++) dl->VtxBuffer[i].pos.x += dx;
        for (int i = std::max(first, 1); i < 3; i++) {  // (Choose and One player can be clicked, as the mockup's)
            ImGui::SetCursorScreenPos(ImVec2(dx + hx[i][0], cy - kh * 0.5f));
            ImGui::PushID(i);
            if (ImGui::InvisibleButton("##hint", ImVec2(hx[i][1] - hx[i][0], kh))) (i == 1 ? to_choose : to_cancel) = true;
            ImGui::PopID();
        }
    }

    if (to_choose && n) {
        const PickItem &x = items[cur];
        if (x.id == INPUT_P2_KBM) snprintf(g_pick_choice, sizeof g_pick_choice, "keyboard");
        else input_p2_pad_choice(x.id, g_pick_choice, sizeof g_pick_choice);
        g_pick = 2;
    } else if (to_cancel) g_pick = 3;
    cur_id = n ? items[cur].id : 0;
    was_open = true;
    ImGui::PopFont();
    ImGui::End();
    if (g_pick.load() != 1) was_open = false;
}
// Game thread (hle/input.c ShowControllerSupport): the window over the last frame until a choice is made. true: chosen
// (settings.ini p2_device, saved), false: cancelled.
extern "C" bool menu_p2_pick_run(void) {
    extern void backend_represent(void);
    input_reset();
    g_pick = 1;
    if (getenv("CTOAD_P2_PICK_AUTO")) {  // (tests: the choice given - "keyboard", "virtual", "cancel" or a p2_device)
        const char *v = getenv("CTOAD_P2_PICK_AUTO");
        extern bool input_p2_test_device(uint32_t id);
        extern void input_p2_pad_choice(uint32_t id, char *out, size_t n);
        if (!strcmp(v, "cancel")) g_pick = 3;
        else if (!strcmp(v, "virtual")) {  // (the test's virtual controller: CTOAD_P2_VIRTUAL=2)
            int count = 0;
            SDL_JoystickID *pads = SDL_GetGamepads(&count);
            for (int i = 0; i < count; i++)
                if (input_p2_test_device(pads[i])) input_p2_pad_choice(pads[i], g_pick_choice, sizeof g_pick_choice);
            SDL_free(pads);
            g_pick = 2;
        } else snprintf(g_pick_choice, sizeof g_pick_choice, "%s", v), g_pick = 2;
    }
    while (g_pick.load() == 1 && !g_rt_unwind) {  // ~60 Hz
        uint64_t t0 = SDL_GetTicks();
        backend_represent();
        uint64_t dt = SDL_GetTicks() - t0;
        if (dt < 16) SDL_Delay((uint32_t)(16 - dt));
    }
    bool chosen = g_pick.load() == 2;
    if (chosen) {
        snprintf(g_settings.p2_device, sizeof g_settings.p2_device, "%s", g_pick_choice);
        settings_save();
    }
    g_pick = 0;
    input_reset();  // (the press that chose doesn't reach the game)
    return chosen;
}

// Each player's controls (owner 2026-12-13: overlay-menu/two-players-controls-mockup.html, as a window like player 2's
// device's): in place of the game's own screen for two players (hle/captain_toad.c controls_appear, WindowControls) -
// the Layout tab's stage for each player, side by side, with the device each has (controls_ui.mm controls_player_stage).
// The mouse on a card lights it. A / Enter / a click on Continue (B / Esc too) close it and the game goes on.
extern "C" void controls_player_stage(int player, int style, bool coop, ImVec2 p0, ImVec2 avail, int *active);
static int device_style(uint32_t id) {  // (as pick_items: Nintendo's the Joy-Con, PlayStation's the DualSense, any other the Xbox)
    if (id == INPUT_P2_KBM || !id) return 3;
    SDL_GamepadType t = SDL_GetGamepadTypeForID(id);
    if (t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO || t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT ||
        t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT || t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR) return 2;
    return t == SDL_GAMEPAD_TYPE_PS3 || t == SDL_GAMEPAD_TYPE_PS4 || t == SDL_GAMEPAD_TYPE_PS5 ? 1 : 0;
}
extern "C" int kbprompts_resolved(void);  // (runtime/nvn/kbprompts.c: the PROMPTS_* shown now)
static void two_draw(ImGuiIO &io, float scale) {
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 140));
    // (owner 2026-12-13: larger, the game still seen around it - a dialog; one player at a time, as a carousel)
    float u = 36 * scale / 13;  // (ov_unit with the menu's font)
    const float pad = 18 * u, chev = 30 * u;
    float W = fminf(io.DisplaySize.x * 0.82f, 900 * u);
    float sw = W - 2 * pad - 2 * chev;  // (the stage between the ‹ ›)
    const float fixed = 16 * u + 19 * u + 10 * u + 1 + 12 * u + 30 * u + 10 * u + 3 * u + 22 * u + 15 * u + 12 * u;
    float stage_h = sw * 0.41f + 8 * u + 30 * u;
    if (fixed + stage_h > io.DisplaySize.y * 0.9f) {  // (a short screen: the stage smaller, the window narrower)
        stage_h = io.DisplaySize.y * 0.9f - fixed;
        sw = (stage_h - 38 * u) / 0.41f;
        W = sw + 2 * pad + 2 * chev;
    }
    const float head_h = 30 * u, H = fixed + stage_h;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(W, H), ImGuiCond_Always);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 1));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1, 1, 1, 0.14f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::Begin("##twoctl", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                       ImGuiWindowFlags_NoNav);
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
    ImGui::PushFont(g_menu_font);
    u = ov_unit();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImFont *f = ImGui::GetFont();
    ImVec2 wp = ImGui::GetWindowPos();
    float cx = wp.x + W * 0.5f;
    auto centred = [&](float size, float x, float y, ImU32 c, const char *t) {
        dl->AddText(f, size, ImVec2(floorf(x - f->CalcTextSizeA(size, FLT_MAX, 0, t).x * 0.5f), y), c, t);
    };
    static int cur, dir = 1, active[2] = {-1, -1};
    static double changed;
    static bool was_open;
    double now = ImGui::GetTime();
    if (!was_open) cur = 0, dir = 1, changed = now, active[0] = active[1] = -1;
    auto step = [&](int d) { dir = d, cur = (cur + d + 2) % 2, changed = now; };
    {
        auto any = [](std::initializer_list<ImGuiKey> ks) {
            for (ImGuiKey k : ks) if (ImGui::IsKeyPressed(k)) return true;
            return false;
        };
        if (any({ImGuiKey_GamepadL1, ImGuiKey_Q, ImGuiKey_LeftArrow, ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadLStickLeft})) step(-1);
        if (any({ImGuiKey_GamepadR1, ImGuiKey_E, ImGuiKey_RightArrow, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadLStickRight})) step(1);
    }
    float y = wp.y + 16 * u;
    centred(16 * u, cx, y, ov_col(229, 229, 229), tr("Each player's controls"));
    y += 19 * u + 10 * u;
    dl->AddRectFilled(ImVec2(wp.x + pad, y), ImVec2(wp.x + W - pad, y + ov_line(u)), ov_col(255, 255, 255, 0.18f));
    y += 1 + 12 * u;
    // the players' devices: player 2's its own (input_players.c); player 1 the rest - its controller, or the keyboard
    // and mouse when that is what it plays with
    uint32_t p2 = input_p2_id(), p1 = input_primary_id();
    int st[2];
    st[1] = device_style(p2);
    st[0] = p2 == INPUT_P2_KBM || (p1 && kbprompts_resolved() != PROMPTS_KEYBOARD) ? device_style(p1) : 3;
    const ImU32 pc[2] = {ov_col(95, 180, 255), ov_col(255, 122, 156)};  // (Toad's blue, Toadette's pink: the J1 / J2 rings)
    const int p = cur;
    // (the page slides in from the side it comes from, 0.15 s, as player 2's device's carousel)
    float t = fminf(1, (float)(now - changed) / 0.15f), e = 1 - (1 - t) * (1 - t);
    int v0 = dl->VtxBuffer.Size;
    {   // the head: J1 / J2 in a ring, "Player 1", its device
        char who[32], dev[128];
        snprintf(who, sizeof who, "%s", tr(p ? "Player 2" : "Player 1"));
        uint32_t id = p ? p2 : p1;
        const char *nm = st[p] == 3 ? tr("Keyboard and mouse") : SDL_GetGamepadNameForID(id);
        snprintf(dev, sizeof dev, "%s", nm ? nm : tr("Controller"));
        float fs = 14 * u, ds = 12 * u, r = 11 * u, gap = 8 * u;
        float ww = f->CalcTextSizeA(fs, FLT_MAX, 0, who).x, dw = f->CalcTextSizeA(ds, FLT_MAX, 0, dev).x;
        float tw = 2 * r + gap + ww + gap + dw, hx = floorf(cx - tw * 0.5f), hy = y + head_h * 0.5f - 6 * u;
        dl->AddCircle(ImVec2(hx + r, hy), r, pc[p], 0, 1.6f * u);
        char badge[4] = {'J', (char)('1' + p), 0};
        dl->AddText(f, 11 * u, ImVec2(hx + r - f->CalcTextSizeA(11 * u, FLT_MAX, 0, badge).x * 0.5f, hy - 5.5f * u), pc[p], badge);
        dl->AddText(f, fs, ImVec2(hx + 2 * r + gap, hy - fs * 0.55f), ov_col(229, 229, 229), who);
        dl->AddText(f, ds, ImVec2(hx + 2 * r + gap + ww + gap, hy - ds * 0.5f), ov_col(154, 156, 161), dev);
    }
    float sx = wp.x + pad + chev, sy = y + head_h;
    controls_player_stage(p, st[p], g_ctl_coop, ImVec2(sx, sy), ImVec2(sw, stage_h), &active[p]);
    if (e < 1)
        for (int i = v0; i < dl->VtxBuffer.Size; i++) {
            ImDrawVert &vt = dl->VtxBuffer[i];
            vt.pos.x += dir * 14 * u * (1 - e);
            vt.col = (vt.col & ~IM_COL32_A_MASK) | ((ImU32)(((vt.col >> IM_COL32_A_SHIFT) & 0xFF) * e) << IM_COL32_A_SHIFT);
        }
    for (int side = 0; side < 2; side++) {  // ‹ ›: as player 2's device's carousel
        ImVec2 a(side ? wp.x + W - pad - chev : wp.x + pad, sy + (stage_h - 38 * u) * 0.5f - 30 * u);
        ImGui::SetCursorScreenPos(a);
        ImGui::PushID(side);
        if (ImGui::InvisibleButton("##chev", ImVec2(chev, 60 * u))) step(side ? 1 : -1);
        bool hov = ImGui::IsItemHovered();
        ImGui::PopID();
        float mx = a.x + chev * 0.5f, my = a.y + 30 * u, k = side ? 1 : -1;
        ImVec2 pts[3] = {ImVec2(mx - 3 * u * k, my - 8 * u), ImVec2(mx + 3 * u * k, my), ImVec2(mx - 3 * u * k, my + 8 * u)};
        dl->AddPolyline(pts, 3, hov ? ov_col(OV_ACCENT_BRIGHT) : ov_col(184, 186, 192), 0, 2 * u);
    }
    y = sy + stage_h + 10 * u;
    {   // a dash for each player, the one shown in gold
        float tw = 2 * 12 * u + 6 * u, dx = floorf(cx - tw * 0.5f);
        for (int i = 0; i < 2; i++)
            dl->AddRectFilled(ImVec2(dx + i * 18 * u, y), ImVec2(dx + i * 18 * u + 12 * u, y + 3 * u),
                              i == cur ? ov_col(OV_ACCENT) : ov_col(255, 255, 255, 0.22f));
    }
    y += 3 * u + 22 * u;
    // the hints: L / R (Q / E) Change, A (Enter) Continue - player 1's buttons
    bool close = ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
                 ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false) ||
                 ImGui::IsKeyPressed(ImGuiKey_Space, false);
    {
        bool padsrc = hint_force() >= 0 ? hint_force() < 3 : g_last_pad.load();
        int fam = !padsrc ? 0 : hint_force() >= 0 ? hint_force() : input_pad_family();
        const char *items_h[2][2] = {{padsrc ? (fam == 2 ? "L1 / R1" : fam == 1 ? "LB / RB" : "L / R") : "Q / E", "Change"},
                                     {padsrc ? (fam == 2 ? "Cross" : "A") : "Enter", "Continue"}};
        float kh = 15 * u, fs = 13 * u, x = wp.x, cy = y + kh * 0.5f, hx[2][2];
        int h0 = dl->VtxBuffer.Size;
        for (int i = 0; i < 2; i++) {
            if (i) x += 24 * u;
            hx[i][0] = x;
            char buf[32];
            snprintf(buf, sizeof buf, "%s", items_h[i][0]);
            for (char *tk = buf; tk && *tk;) {
                char *sep = strstr(tk, " / ");
                if (sep) *sep = 0;
                if (padsrc) x += hint_icon(dl, ImVec2(x, cy - kh * 0.5f), kh, tk, true, fam, scale);
                else x += ov_keycap(dl, ImVec2(x, cy - kh * 0.5f), tk, kh / 17);
                if (sep) x += 4 * u;
                tk = sep ? sep + 3 : NULL;
            }
            x += 7 * u;
            const char *what = tr(items_h[i][1]);
            dl->AddText(f, fs, ImVec2(x, cy - fs * 0.55f), ov_col(229, 229, 229), what);
            x += f->CalcTextSizeA(fs, FLT_MAX, 0, what).x;
            hx[i][1] = x;
        }
        float dx = floorf(cx - (x - wp.x) * 0.5f) - wp.x;  // (drawn from the window's left, then centred)
        for (int i = h0; i < dl->VtxBuffer.Size; i++) dl->VtxBuffer[i].pos.x += dx;
        for (int i = 0; i < 2; i++) {
            ImGui::SetCursorScreenPos(ImVec2(dx + hx[i][0], cy - kh * 0.5f));
            ImGui::PushID(10 + i);
            if (ImGui::InvisibleButton("##hint", ImVec2(hx[i][1] - hx[i][0], kh))) {
                if (i) close = true;
                else step(1);
            }
            ImGui::PopID();
        }
    }
    if (close) g_ctl = 2;
    was_open = true;
    ImGui::PopFont();
    ImGui::End();
    if (g_ctl.load() != 1) was_open = false;
}
// Game thread (hle/captain_toad.c controls_appear): the window over the last frame until it is closed. coop: the assist
// mode (player 2 only the cursor), else the journey (two Toads).
extern "C" void menu_two_controls_run(bool coop) {
    extern void backend_represent(void);
    input_reset();
    g_ctl_coop = coop;
    g_ctl = getenv("CTOAD_TWO_CONTROLS_AUTO") ? 2 : 1;  // (tests: closed at once)
    while (g_ctl.load() == 1 && !g_rt_unwind) {  // ~60 Hz
        uint64_t t0 = SDL_GetTicks();
        backend_represent();
        uint64_t dt = SDL_GetTicks() - t0;
        if (dt < 16) SDL_Delay((uint32_t)(16 - dt));
    }
    g_ctl = 0;
    input_reset();  // (the press that closed it doesn't reach the game)
}

// Game thread (runtime/hle/swkbd.c): show the dialog, re-present the last frame until it's answered.
// Returns 1 confirmed (out = text, UTF-8), 0 cancelled.
extern "C" int menu_keyboard_run(const char *initial, int max_len, char *out, int cap) {
    extern void backend_represent(void);
    snprintf(g_kbd_text, sizeof g_kbd_text, "%s", initial ? initial : "");
    g_kbd_max = max_len > 0 && max_len < (int)sizeof g_kbd_text / 4 ? max_len : 8;
    input_reset();
    g_kbd = 1;
    // (test) CTOAD_KBD_AUTO=<text>: answer at once
    if (getenv("CTOAD_KBD_AUTO")) { snprintf(g_kbd_text, sizeof g_kbd_text, "%s", getenv("CTOAD_KBD_AUTO")); g_kbd = 2; }
    while (g_kbd.load() == 1 && !g_rt_unwind) {  // ~60 Hz (a reboot cancels)
        uint64_t t0 = SDL_GetTicks();
        backend_represent();
        uint64_t dt = SDL_GetTicks() - t0;
        if (dt < 16) SDL_Delay((uint32_t)(16 - dt));
    }
    bool ok = g_kbd.load() == 2 && g_kbd_text[0];
    if (ok) snprintf(out, cap, "%s", g_kbd_text);
    g_kbd = 0;
    input_reset();
    return ok;
}

// Draw the settings tabs in the current window, with a Prelaunch tab when the launcher supplies one.
static float hint_icon(ImDrawList *dl, ImVec2 at, float h, const char *tok, bool pad, int fam, float scale);
static int hint_force(void);
static float g_tabbar_ends;  // (the room the L / R icons take at each end of the tab bar)
// The tab bar's ends: the buttons that switch its tabs, the player's own (as the hint bar) - L / R (Q / E), or for a
// page's own tabs (trig: the Layout page's controllers, controls_ui.mm) ZL / ZR (Z / C). Returns the room each end takes.
float menu_bar_ends(ImDrawList *bdl, ImVec2 bp, float bw, float item_h, float scale, bool trig) {
    bool ov = g_ov;
    float u = ov_unit(), fs0 = ImGui::GetFontSize();
    ImGuiContext *gc = ImGui::GetCurrentContext();
    bool padsrc = hint_force() >= 0 ? hint_force() < 3 : gc->NavInputSource == ImGuiInputSource_Gamepad;
    int fam = hint_force() >= 0 && hint_force() < 3 ? hint_force() : input_pad_family();
    const char *lk = trig ? (padsrc ? (fam == 2 ? "L2" : fam == 1 ? "LT" : "ZL") : "Z")
                          : padsrc ? (fam == 2 ? "L1" : fam == 1 ? "LB" : "L") : "Q";
    const char *rk = trig ? (padsrc ? (fam == 2 ? "R2" : fam == 1 ? "RT" : "ZR") : "C")
                          : padsrc ? (fam == 2 ? "R1" : fam == 1 ? "RB" : "R") : "E";
    float ih = fs0 * 1.05f, iy = bp.y + (item_h - ih) * 0.5f;
    auto icon_w = [&](const char *tok) {  // (hint_icon's own widths, to place the right one)
        if (float pw = menu_prompt_icon(NULL, ImVec2(0, 0), ih, tok, padsrc ? fam : -1)) return pw;
        ImFont *f = ImGui::GetFont();
        if (padsrc) return fmaxf(f->CalcTextSizeA(ih * 0.6f, FLT_MAX, 0, tok).x + ih * 0.6f, ih * 1.25f);
        return fmaxf(f->CalcTextSizeA(ih * 0.62f, FLT_MAX, 0, tok).x + ih * 0.56f, ih);
    };
    if (ov) {  // (.keycap-slot: 4 px in from the end, 12 px to the tabs, centred above an 8 px padding)
        // (the room is the widest pair's of all the controllers and the keyboard, each icon centred in it: the tabs
        // keep their size when the player changes device - owner 2026-12-11)
        static const char *const toks[2][4][2] = {{{"L", "R"}, {"LB", "RB"}, {"L1", "R1"}, {"Q", "E"}},
                                                  {{"ZL", "ZR"}, {"LT", "RT"}, {"L2", "R2"}, {"Z", "C"}}};
        ih = 17 * u * 1.15f, iy = bp.y + (item_h - 8 * u - ih) * 0.5f;
        float ky = bp.y + (item_h - 8 * u - 17 * u) * 0.5f, slot = 0;
        for (int i = 0; i < 4; i++)
            for (const char *t : toks[trig][i])
                slot = fmaxf(slot, i == 3 ? ov_keycap(NULL, ImVec2(0, 0), t, u) : menu_prompt_icon(NULL, ImVec2(0, 0), ih, t, i));
        for (int e = 0; e < 2; e++) {
            const char *t = e ? rk : lk;
            float w = padsrc ? icon_w(t) : ov_keycap(NULL, ImVec2(0, 0), t, u);
            slot = fmaxf(slot, w);
            float x = (e ? bp.x + bw - 4 * u - slot : bp.x + 4 * u) + (slot - w) * 0.5f;
            if (padsrc) hint_icon(bdl, ImVec2(x, iy), ih, t, true, fam, scale);
            else ov_keycap(bdl, ImVec2(x, ky), t, u);
        }
        return slot + 16 * u;
    } else {
        float lw = hint_icon(bdl, ImVec2(bp.x + 6 * scale, iy), ih, lk, padsrc, fam, scale);
        float rw = icon_w(rk);
        hint_icon(bdl, ImVec2(bp.x + bw - 6 * scale - rw, iy), ih, rk, padsrc, fam, scale);
        return fmaxf(lw, rw) + 18 * scale;
    }
}

static void tabs_body(float scale, void (*prelaunch)(float)) {
    // (id: the page; -1 = Prelaunch)
    struct Tab { const char *name; int id; bool on; };
    Tab tabs[16];
    int ntabs = 0;
    if (prelaunch) tabs[ntabs++] = {"Prelaunch", -1, true};
    // (ids: the pages below; 5-7 were Link's Awakening's and stay unused, so CTOAD_MENU_TAB numbers keep meaning;
    // the old Video page is Display (0), Graphics (3) and Performance (4) now)
    static const char *names[] = {"Display", "Audio", NULL, "Graphics", "Performance", NULL, NULL, NULL, "Accessibility", "Game",
                                  "Updates", "Language", NULL, "Controls", "Layout"};
    // Display, Graphics, Performance (with 12, Overlay, in it: owner 2026-12-11), Audio, Controls, Accessibility, Language, Quit (2 was Mods; 10, Updates, left out:
    // owner 2026-12-06)
    // (13 Controls, 8 Accessibility: owner 2026-12-06; 14 Layout, in game only: owner 2026-12-06)
    static const int order[] = {0, 3, 4, 1, 13, 14, 8, 11, 9};
    for (int i : order)
        if ((i != 9 || !prelaunch) && (i != 14 || g_ov))
            tabs[ntabs++] = {names[i], i, true};
    int cur = 0;  // g_tab / g_tab_request hold ids
    for (int i = 0; i < ntabs; i++) if (tabs[i].id == g_tab) cur = i;
    if (!tabs[cur].on) cur = 0;
    {   // (the menu recorder)
        static int rec_last = -1000;
        if (g_tab != rec_last) menu_rec("tab \"%s\"", tabs[cur].name ? tabs[cur].name : "?"), rec_last = g_tab;
    }
    // L/R (or Q/E) switch tabs, skipping greyed-out ones (not while typing: Q / E are letters then, and the on-screen
    // keyboard has the controller)
    if (g_tab_request_ext >= 0) { g_tab_request = g_tab_request_ext; g_tab_request_ext = -1; }
    {   // CTOAD_MENU_TAB2=<id> (tests): that tab 30 frames after the menu opened - a page turn to look at
        static const char *tab2 = getenv("CTOAD_MENU_TAB2");
        static int frames;
        if (tab2 && ++frames == 30) g_tab_request = g_focus_tab = atoi(tab2), g_focus_frames = 0;  // (the cursor along, as L / R)
    }
    bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();
    static int focused_tab = -99;  // the tab the controller's cursor is on (from the frame before; -99: none)
    bool lr_in_page = false;  // L / R with the cursor on a row of the page: it goes to the new page's first row
    if (!any_popup && !opt_dropdown_recent() && !typing) {
        int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false) ? 1
                 : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false) ? -1 : 0;
        if (step) {
            static int nlog;
            if (nlog++ < 200) LOG("[menutab] step %d from tab %d (ImGui frame %d)\n", step, tabs[cur].id, ImGui::GetFrameCount());
            int i = cur;
            do i = (i + step + ntabs) % ntabs; while (!tabs[i].on);
            g_tab_request = tabs[i].id;
            // the cursor on the tab bar goes along (left behind, A on it switched straight back; user 2026-10-11)
            if (focused_tab != -99) g_focus_tab = tabs[i].id, g_focus_frames = 0;
            // ... and from a row of the page, to the new page's first row. Left alone, the row it was on disappears
            // with its page, ImGui puts the cursor on the first item it finds - the Display tab - and the cursor
            // arriving on a tab shows that tab: L / R showed the next tab and then Display a frame later (owner's
            // menu recording, 2026-11-21: from Audio, Overlay then Display)
            else if (ImGui::GetCurrentContext()->NavCursorVisible) lr_in_page = true;
        }
    }
    bool down_from_tab = lr_in_page;  // (the sidebar: Down moves between categories; Right / A goes into the page)
    // ---- The sidebar (0.4.1, owner 2026-11-17: "modern, more controller and mouse and keyboard friendly"): the
    // categories in a column on the left, the page on the right. The controller's cursor on a category shows its page
    // at once; A / Enter / a click (or Right) goes into the page; B / Esc in a page comes back here (the menu window:
    // menu_sidebar_focused), B / Esc here closes. L / R (Q / E) switch categories from anywhere.
    // (the categories as tabs along the top, L / R (Q / E) drawn at its ends; the
    // controller's cursor on a tab shows its page, Down / A / a click goes into it, B / Esc in a page comes back up)
    g_sidebar_was = g_sidebar_focused;
    float fs0 = ImGui::GetFontSize(), item_h = fs0 * 1.85f, bar_pad = 7 * scale;
    int show = g_tab_request >= 0 || g_tab_request == -1 ? g_tab_request : tabs[cur].id;  // (the page drawn this frame)
    bool enter_page = down_from_tab;
    // (the in-game menu, the mockup's .tabs-bar: tabs 30 px high in equal columns between the Q / E key caps, a
    // hairline under them)
    bool ov = g_ov;
    float u = ov_unit(), ln = ov_line(u);
    if (ov) item_h = 30 * u, bar_pad = 0;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ov ? ImVec4(0, 0, 0, 0) : g_theme.Cover);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, (g_theme.light ? 18 : 10) * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(bar_pad, bar_pad));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
    ImGui::BeginChild("##nav", ImVec2(0, item_h + 2 * bar_pad + (ov ? ln : 0)), ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NavFlattened | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImDrawList *bdl = ImGui::GetWindowDrawList();
    ImVec2 bp = ImGui::GetCursorScreenPos();
    float bw = ImGui::GetContentRegionAvail().x;
    g_tabbar_ends = menu_bar_ends(bdl, bp, bw, item_h, scale, false);  // (L / R at the ends)
    // the tabs centred between them, fitted: less padding first, then a smaller font (down to 70%)
    float lo = bp.x + g_tabbar_ends, hi = bp.x + bw - g_tabbar_ends, room = hi - lo;
    float textsum = 0;
    for (int k = 0; k < ntabs; k++) textsum += ImGui::CalcTextSize(tr(tabs[k].name)).x;
    // (a gap between the tabs, so a lit tab never touches the one beside it)
    float tpad = 18 * scale, fsc = 1, tgap = 8 * scale, gaps = tgap * (ntabs - 1);
    if (textsum + 2 * ntabs * tpad + gaps > room) tpad = fmaxf(5 * scale, (room - gaps - textsum) / (2 * ntabs));
    if (textsum + 2 * ntabs * tpad + gaps > room) fsc = fmaxf(0.7f, (room - gaps - 2 * ntabs * tpad) / textsum);
    float total = textsum * fsc + 2 * ntabs * tpad + gaps, tx = lo + fmaxf(0, (room - total) * 0.5f);
    // (the mockup: equal columns, the names in capitals, 13 px, letter-spacing 0.06em, fitted down to 70%)
    // (in game, owner 2026-12-06: about 5 tabs at a time, the shown one in the middle - Q / E and the cursor slide them)
    int vis = ov ? (ntabs < 5 ? ntabs : 5) : ntabs, first = 0;
    if (ov) {
        int si = 0;
        for (int k = 0; k < ntabs; k++) if (tabs[k].id == show) si = k;
        first = si - vis / 2;
        if (first > ntabs - vis) first = ntabs - vis;
        if (first < 0) first = 0;
    }
    float colw = room / vis, ov_fs = 13 * u;
    char upn[16][48];
    bool lit[16] = {};  // (in game: under the mouse)
    if (ov) {
        ImFont *f = ImGui::GetFont();
        for (int k = 0; k < ntabs; k++) {
            snprintf(upn[k], sizeof upn[k], "%s", tr(tabs[k].name));
            tr_upper(upn[k]);
            float tw = ov_text_w(f, 13 * u, upn[k], 0.06f);
            if (tw > colw - 16 * u && tw > 0) ov_fs = fminf(ov_fs, fmaxf(0.7f * 13 * u, 13 * u * (colw - 16 * u) / tw));
        }
    }
    for (int k = 0; k < ntabs; k++) {
        if (ov && (k < first || k >= first + vis)) continue;
        const Tab &t = tabs[k];
        ImGui::PushID(t.id + 1000);
        float w = ov ? colw : ImGui::CalcTextSize(tr(t.name)).x * fsc + 2 * tpad;
        ImVec2 p(ov ? lo + (k - first) * colw : tx, bp.y);
        tx += w + tgap;
        ImGui::SetCursorScreenPos(p);
        ImGui::BeginDisabled(!t.on);
        ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));  // (drawn below: the fill and the gold outline)
        bool clicked = ImGui::InvisibleButton("##cat", ImVec2(w, item_h), ImGuiButtonFlags_EnableNav);
        ImGui::PopStyleColor();
        // (no Prelaunch in game: the cursor starts on the category that is shown)
        if (g_focus_tab == -1 && !prelaunch) g_focus_tab = -100;
        bool focus_here = g_focus_tab == t.id || (g_focus_tab == -100 && t.id == show);
        if (focus_here && !any_popup) {  // the controller's cursor starts on this category
            ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
            ImGui::SetNavCursorVisible(true);
            if (++g_focus_frames >= 4) g_focus_tab = -99, g_focus_frames = 0;
            else g_focus_tab = t.id;
        }
        bool hov = ImGui::IsItemHovered(), foc = ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible;
        bool mouse_on = ImGui::IsItemHovered(ImGuiHoveredFlags_NoNavOverride);  // (hov is the cursor's too)
        if (ImGui::IsItemFocused()) {
            static int rec_tab = -1000;
            if ((rec_tab != t.id || !g_sidebar_was) && foc) menu_rec("cursor on tab \"%s\"", t.name), rec_tab = t.id;
            focused_tab = t.id;
        }
        else if (focused_tab == t.id) focused_tab = -99;
        // the cursor arriving on a category shows its page (not the mouse passing over: that only lights it)
        // (Up from a page's first row lands on whichever tab ImGui finds nearest - often another one, whose page then
        // showed; owner 2026-11-24: "going up and down" jumped tabs. Arriving from the page: the page's own tab.)
        if (foc && !g_sidebar_was && t.id != show && g_focus_tab == -99) g_focus_tab = show, g_focus_frames = 0;
        else if (foc && t.on && t.id != show && g_focus_tab == -99) g_tab_request = show = t.id;
        // (Up on the tab bar: nothing above it - ImGui took the nearest item anywhere, the page's last rows)
        if (foc && !any_popup && (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickUp) ||
                                  ImGui::IsKeyPressed(ImGuiKey_UpArrow)))
            ImGui::NavMoveRequestCancel();
        if (clicked && t.on) {
            g_tab_request = show = t.id;
            if (ImGui::GetCurrentContext()->NavCursorVisible) enter_page = true;  // (A / Enter: into the page)
        }
        if (foc && t.on && !any_popup && (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown, false) ||
                                          ImGui::IsKeyPressed(ImGuiKey_GamepadLStickDown, false) ||
                                          ImGui::IsKeyPressed(ImGuiKey_DownArrow, false)))
            enter_page = true;
        bool sel = t.id == show;
        float r = 7 * scale, fs = ImGui::GetFontSize() * fsc;
        ImVec2 q(p.x + w, p.y + item_h);
        // (the shown tab: a lighter surface with a red line under its name; red as an accent, not a fill)
        float ty = p.y + (item_h - fs) * 0.5f;  // (the name's place)
        if (ov) {  // (drawn after the loop: the bar slides)
            lit[k] = mouse_on;  // (not the cursor: back from the page it is on the nearest tab for a frame, then on the shown one)
            ImGui::EndDisabled();
            ImGui::PopID();
            continue;
        } else if (g_theme.light) {  // (the book: the shown tab a gold pill on the red cover, the others cream lettering)
            r = item_h * 0.5f;
            if (sel) bdl->AddRectFilled(p, q, theme_u32(kAccentV), r);
            else if (hov || foc) bdl->AddRectFilled(p, q, IM_COL32(255, 255, 255, 40), r);
        } else if (sel || hov || foc) bdl->AddRectFilled(p, q, theme_u32(sel ? kBoxV : kSurfaceHoverV), r);
        if (sel && !g_theme.light) {
            float lw2 = ImGui::GetFont()->CalcTextSizeA(ImGui::GetFontSize() * fsc, FLT_MAX, 0, tr(t.name)).x;
            float ly = q.y - fmaxf(3, 5 * scale);
            bdl->AddRectFilled(ImVec2(p.x + (w - lw2) * 0.5f, ly), ImVec2(p.x + (w + lw2) * 0.5f, ly + fmaxf(2, 3 * scale)), kText, 2 * scale);
        }
        if (foc) bdl->AddRect(ImVec2(p.x + 1, p.y + 1), ImVec2(q.x - 1, q.y - 1), kGold, r, 0, fmaxf(2, 2.5f * scale));
        ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(fs, FLT_MAX, 0, tr(t.name));
        bdl->AddText(ImGui::GetFont(), fs, ImVec2(p.x + (w - ts.x) * 0.5f, ty),
                     !t.on ? kTextOff : g_theme.light ? (sel ? kText : theme_u32(g_theme.CoverText, foc || hov ? 1.0f : 0.85f))
                                  : sel || foc || hov ? kText : kTextDim, tr(t.name));
        ImGui::EndDisabled();
        ImGui::PopID();
    }
    if (ov) {  // .tab-btn: hairlines between them; the shown one white over a gold glow
        // (owner 2026-12-11: the controller's cursor on the bar, or the mouse in use - the gold glow; in the page -
        // only a faint line under the shown tab. The glow and the row slide, about 0.15 s)
        static float row, at, heat;  // (the first column's tab, the glow's, its strength)
        static int last_frame = -2;
        bool snap = ImGui::GetFrameCount() > last_frame + 1;
        last_frame = ImGui::GetFrameCount();
        bool cursor = ImGui::GetCurrentContext()->NavCursorVisible, on_bar = cursor && focused_tab != -99;
        int si = 0;
        for (int k = 0; k < ntabs; k++) if (tabs[k].id == show) si = k;
        ov_ease(row, (float)first, snap);
        ov_ease(at, (float)si, snap);
        ov_ease(heat, on_bar || !cursor ? 1 : 0, snap);
        float by = bp.y + item_h;
        auto tab_x = [&](float k) { return lo + (k - row) * colw; };
        bdl->PushClipRect(ImVec2(lo, bp.y), ImVec2(hi + ln + 1, by), true);
        for (int k = 0; k <= ntabs; k++)  // (not through the glow while it slides)
            if (fabsf(k - at - 0.5f) > 0.49f) bdl->AddRectFilled(ImVec2(tab_x(k), bp.y + 3 * u), ImVec2(tab_x(k) + ln, by - 10 * u), ov_col(255, 255, 255, 0.22f));
        ImVec2 p(tab_x(at), bp.y), q(p.x + colw, by);
        float ym = by - item_h * 0.58f;
        ImU32 g_hi = ov_col(OV_ACCENT, 0.28f * heat), g_mid = ov_col(OV_ACCENT, 0.06f * heat), g_lo = ov_col(OV_ACCENT, 0);
        bdl->AddRectFilledMultiColor(ImVec2(p.x, ym), q, g_mid, g_mid, g_hi, g_hi);
        bdl->AddRectFilledMultiColor(p, ImVec2(q.x, ym), g_lo, g_lo, g_mid, g_mid);
        bdl->AddRectFilled(ImVec2(p.x, by - (1.5f + 0.5f * heat) * u), q, ov_col(OV_ACCENT, 0.65f + 0.35f * heat));
        ImFont *f = ImGui::GetFont();
        for (int k = 0; k < ntabs; k++) {
            float tw = ov_text_w(f, ov_fs, upn[k], 0.06f);
            ImU32 col = !tabs[k].on ? ov_col(110, 112, 117) : k == si || lit[k] ? ov_col(255, 255, 255) : ov_col(167, 169, 173);
            ov_text(bdl, f, ov_fs, ImVec2(tab_x(k) + (colw - tw) * 0.5f, bp.y + (item_h - 8 * u - ov_fs) * 0.5f), col, upn[k], 0.06f);
        }
        bdl->PopClipRect();
        bdl->AddRectFilled(ImVec2(bp.x, by), ImVec2(bp.x + bw, by + ln), ov_col(255, 255, 255, 0.22f));
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();
    g_sidebar_focused = focused_tab != -99;
    ImVec2 page_size(0, 0);
    g_book_gutter = 0;
    if (ov) ImGui::SetCursorScreenPos(ImVec2(ImGui::GetItemRectMin().x, ImGui::GetItemRectMax().y + 36 * u));  // (.options-header's 28 px + .options-body's 8)
    else ImGui::Dummy(ImVec2(0, 6 * scale));

    // ---- the page
    for (int k = 0; k < ntabs; k++) if (tabs[k].id == show) cur = k;
    g_tab = tabs[cur].id;
    opt_focus_first(enter_page);
    ImGui::BeginChild("##page", page_size, ImGuiChildFlags_None, ImGuiWindowFlags_NavFlattened);
    // pages that aren't option rows (Controls - the bindings table -, Prelaunch): their first control
    if (enter_page && (g_tab == -1 || g_tab == 8 || g_tab == 14 || (g_tab == 13 && !g_ov))) {
        opt_focus_first(false);
        ImGui::SetKeyboardFocusHere();
        ImGui::SetNavCursorVisible(true);
    }
    switch (g_tab) {
    case -1: prelaunch(scale); break;
    case 0: tab_display(); break;
    case 3: tab_graphics(); break;
    case 4: tab_performance(); break;
    case 1: tab_audio(); break;
    case 8: tab_about(); break;
    case 13: tab_controls(); break;
    case 14: controls_layout_page(); break;
    case 9: tab_quit(scale); break;
    case 10: tab_updates(scale); break;
    case 11: tab_language(); break;
    }
    static const char *scroll_test = getenv("CTOAD_MENU_SCROLL");  // test hook: page scroll, 0..1
    if (scroll_test) ImGui::SetScrollY(ImGui::GetScrollMaxY() * (float)atof(scroll_test));
    ImGui::EndChild();
    g_book_gutter = 0;
    g_tab_request = -2;
    opt_focus_first(false);  // (a page without option rows: nothing took it)
}

// ---- The hint bar (0.4.1): at the bottom of the menu, what each button does right now, with the player's own
// buttons - the controller's names when it was used last (Xbox A / B / LB / RB, PlayStation Cross / Circle / L1 / R1,
// Nintendo A / B / L / R), else the keyboard's - as small key caps.
extern "C" int input_pad_family(void);  // runtime/hle/input.c: 1 Xbox, 2 PlayStation, 0 Nintendo / other
// (the start page, setup.mm: its Settings view uses the sidebar too, with its own B / Esc and hint bar)
bool menu_sidebar_focused(void) { return g_sidebar_was; }
void menu_focus_sidebar(void) { g_focus_tab = -100, g_focus_frames = 0; }
float menu_hint_bar_height(float scale) { return g_ov ? 30 * ov_unit() : ImGui::GetFontSize() * 0.8f + 30 * scale; }
static float hint_bar_height(float scale) { return menu_hint_bar_height(scale); }
// The hint bar's icons (0.4.5, owner 2026-11-18: "actual icons that match the controller or the thing being used"),
// drawn here - no artwork is shipped: a controller's face buttons as discs (Xbox: the letter in its colour;
// PlayStation: the cross / circle shapes; Switch: a light disc with the letter, as the game's own icons), its
// shoulder buttons as bumper shapes, Menu / Options / Plus; the keyboard's keys as key caps, the arrows as arrows.
// One token of a hint ("LB", "Cross", "Left", "Enter"...): draws it at `at` in a box `h` high, returns its width.
// CTOAD_MENU_HINTS=pad0 / pad1 / pad2 / keys: the bar as with a Switch / Xbox / PlayStation controller or the keyboard (tests).
static int hint_force(void) {
    static int v = -2;
    if (v == -2) {
        const char *e = getenv("CTOAD_MENU_HINTS");
        v = !e ? -1 : !strcmp(e, "keys") ? 3 : !strncmp(e, "pad", 3) && e[3] >= '0' && e[3] <= '2' ? e[3] - '0' : -1;
    }
    return v;
}
// ---- Button prompt pictures (owner 2026-12-06): Kenney's Input Prompts 1.5 (CC0, runtime/ui/prompts - only the ones
// the menu uses, the 128 px "Double" set), in place of the drawn icons below where there is one. Each is read once
// (SDL_LoadPNG), cut to its opaque part, and made at each height it is drawn at by averaging the source's pixels into
// the target's (alpha-weighted: no dark fringe), so it stays sharp at any menu size without mipmaps.
#ifndef __APPLE__
extern "C" uint64_t vk_imgui_texture_rgba(const void *rgba, int w, int h);  // (nvn/vulkan/imgui_glue.cpp)
#endif
static const char *prompt_file(const char *tok, int fam) {
    if (fam < 0) {  // the keyboard
        static const char *const k[][2] = {{"Q", "keyboard_q"}, {"E", "keyboard_e"}, {"Enter", "keyboard_enter"},
            {"Esc", "keyboard_escape"}, {"Tab", "keyboard_tab"}, {"F11", "keyboard_f11"}, {"Alt", "keyboard_alt"},
            {"Left", "keyboard_arrow_left"}, {"Right", "keyboard_arrow_right"}, {"Up", "keyboard_arrow_up"},
            {"Down", "keyboard_arrow_down"}};
        for (auto &e : k) if (!strcmp(tok, e[0])) return e[1];
        return NULL;
    }
    if (!strcmp(tok, "DLeft") || !strcmp(tok, "DRight")) {  // (the d-pad: the HDR calibration's hints - hdr_cal)
        static const char *const d[3][2] = {{"switch_dpad_left", "switch_dpad_right"}, {"xbox_dpad_left", "xbox_dpad_right"},
                                            {"playstation_dpad_left", "playstation_dpad_right"}};
        return d[fam >= 0 && fam <= 2 ? fam : 0][tok[1] == 'R'];
    }
    bool ok = !strcmp(tok, "A") || !strcmp(tok, "Cross"), no = !strcmp(tok, "B") || !strcmp(tok, "Circle");
    bool lb = !strcmp(tok, "L") || !strcmp(tok, "LB") || !strcmp(tok, "L1");
    bool rb = !strcmp(tok, "R") || !strcmp(tok, "RB") || !strcmp(tok, "R1");
    bool menu = !strcmp(tok, "Menu") || !strcmp(tok, "Options") || !strcmp(tok, "Plus");
    // (the triggers: the Layout page's own tabs - menu_bar_ends)
    bool lt = !strcmp(tok, "ZL") || !strcmp(tok, "LT") || !strcmp(tok, "L2");
    bool rt = !strcmp(tok, "ZR") || !strcmp(tok, "RT") || !strcmp(tok, "R2");
    if (fam == 2) return ok ? "playstation_button_color_cross" : no ? "playstation_button_color_circle" : lb ? "playstation_trigger_l1"
                       : rb ? "playstation_trigger_r1" : menu ? "playstation5_button_options" : lt ? "playstation_trigger_l2"
                       : rt ? "playstation_trigger_r2" : NULL;
    if (fam == 1) return ok ? "xbox_button_color_a" : no ? "xbox_button_color_b" : lb ? "xbox_lb" : rb ? "xbox_rb"
                       : menu ? "xbox_button_menu" : lt ? "xbox_lt" : rt ? "xbox_rt" : NULL;
    return ok ? "switch_button_a" : no ? "switch_button_b" : lb ? "switch_button_l" : rb ? "switch_button_r"
         : menu ? "switch_button_plus" : lt ? "switch_button_zl" : rt ? "switch_button_zr" : NULL;
}
float menu_prompt_icon(ImDrawList *dl, ImVec2 at, float h, const char *tok, int fam) {
    return menu_prompt_png(dl, at, h, prompt_file(tok, fam));
}
float menu_prompt_png(ImDrawList *dl, ImVec2 at, float h, const char *name, ImU32 tint) {
#ifdef __APPLE__
    (void)dl, (void)at, (void)h, (void)name, (void)tint;
    return 0;  // (no texture upload here on the Metal backend: the drawn icons)
#else
    if (!name || h < 4) return 0;
    struct Src { std::vector<uint32_t> px; int w = 0, h = 0; bool ok = false; };  // (the opaque part, RGBA)
    static std::unordered_map<std::string, Src> srcs;
    auto it = srcs.find(name);
    if (it == srcs.end()) {
        Src sr;
        char rel[96], dev[128], path[1100];
        snprintf(rel, sizeof rel, "prompts/%s.png", name);
        snprintf(dev, sizeof dev, "runtime/ui/prompts/%s.png", name);
        if (rt_resource(rel, dev, path, sizeof path))
            if (SDL_Surface *s0 = SDL_LoadPNG(path)) {
                if (SDL_Surface *s = SDL_ConvertSurface(s0, SDL_PIXELFORMAT_ABGR8888)) {
                    int x0 = s->w, y0 = s->h, x1 = -1, y1 = -1;
                    for (int y = 0; y < s->h; y++)
                        for (int x = 0; x < s->w; x++)
                            if (((uint32_t *)((uint8_t *)s->pixels + y * s->pitch))[x] >> 24 > 8)
                                x0 = std::min(x0, x), y0 = std::min(y0, y), x1 = std::max(x1, x), y1 = std::max(y1, y);
                    if (x1 >= x0) {
                        sr.w = x1 - x0 + 1, sr.h = y1 - y0 + 1;
                        sr.px.resize((size_t)sr.w * sr.h);
                        for (int y = 0; y < sr.h; y++)
                            memcpy(&sr.px[(size_t)y * sr.w], (uint8_t *)s->pixels + (y + y0) * s->pitch + x0 * 4, sr.w * 4);
                        sr.ok = true;
                    }
                    SDL_DestroySurface(s);
                }
                SDL_DestroySurface(s0);
            }
        if (!sr.ok) LOG("[menu] button prompt %s: not found or unreadable\n", name);
        it = srcs.emplace(name, std::move(sr)).first;
    }
    const Src &sr = it->second;
    if (!sr.ok) return 0;
    int th = (int)lroundf(h), tw = std::max(1, (int)lroundf((float)sr.w * th / sr.h));
    if (!dl) return (float)tw;
    struct Made { uint64_t tex; };
    static std::unordered_map<std::string, Made> made;  // (name@height)
    std::string key = std::string(name) + "@" + std::to_string(th);
    auto m = made.find(key);
    if (m == made.end()) {
        std::vector<uint32_t> out((size_t)tw * th);
        for (int y = 0; y < th; y++)
            for (int x = 0; x < tw; x++) {  // (the source box this pixel covers, averaged; colour weighted by alpha)
                float fx0 = (float)x * sr.w / tw, fx1 = (float)(x + 1) * sr.w / tw;
                float fy0 = (float)y * sr.h / th, fy1 = (float)(y + 1) * sr.h / th;
                double r = 0, g = 0, b = 0, a = 0, wsum = 0;
                for (int sy = (int)fy0; sy < (int)ceilf(fy1) && sy < sr.h; sy++)
                    for (int sx = (int)fx0; sx < (int)ceilf(fx1) && sx < sr.w; sx++) {
                        float wx = fminf(fx1, sx + 1.0f) - fmaxf(fx0, (float)sx), wy = fminf(fy1, sy + 1.0f) - fmaxf(fy0, (float)sy);
                        float wgt = fmaxf(0, wx) * fmaxf(0, wy);
                        uint32_t p = sr.px[(size_t)sy * sr.w + sx];
                        double pa = (p >> 24) / 255.0 * wgt;
                        r += (p & 255) * pa, g += (p >> 8 & 255) * pa, b += (p >> 16 & 255) * pa, a += pa, wsum += wgt;
                    }
                uint32_t A = wsum > 0 ? (uint32_t)lround(a / wsum * 255) : 0;
                uint32_t R = a > 0 ? (uint32_t)lround(r / a) : 0, G = a > 0 ? (uint32_t)lround(g / a) : 0, B = a > 0 ? (uint32_t)lround(b / a) : 0;
                out[(size_t)y * tw + x] = R | G << 8 | B << 16 | A << 24;
            }
        m = made.emplace(key, Made{vk_imgui_texture_rgba(out.data(), tw, th)}).first;
    }
    if (!m->second.tex) return 0;
    ImVec2 p0(floorf(at.x + 0.5f), floorf(at.y + 0.5f));  // (on whole pixels: one texel a pixel)
    dl->AddImage((ImTextureID)m->second.tex, p0, ImVec2(p0.x + tw, p0.y + th), ImVec2(0, 0), ImVec2(1, 1), tint);
    return (float)tw;
#endif
}

static float hint_icon(ImDrawList *dl, ImVec2 at, float h, const char *tok, bool pad, int fam, float scale) {
    if (float pw = menu_prompt_icon(dl, at, h, tok, pad ? fam : -1)) return pw;
    ImFont *f = ImGui::GetFont();
    const ImU32 dark = IM_COL32(22, 22, 26, 255), light = IM_COL32(236, 236, 240, 255), rim = IM_COL32(236, 236, 240, 90);
    float r = h * 0.5f, th = fmaxf(1.5f, h * 0.085f);
    ImVec2 c(at.x + r, at.y + r);
    auto letter = [&](const char *t, ImVec2 mid, float size, ImU32 col) {
        ImVec2 ts = f->CalcTextSizeA(size, FLT_MAX, 0, t);
        dl->AddText(f, size, ImVec2(mid.x - ts.x * 0.5f, mid.y - size * 0.5f), col, t);
    };
    if (pad) {
        bool a = !strcmp(tok, "A") || !strcmp(tok, "Cross"), b = !strcmp(tok, "B") || !strcmp(tok, "Circle");
        if (a || b) {  // a face button
            if (fam == 2) {  // PlayStation: the shape, in its colour
                ImU32 col = a ? IM_COL32(124, 178, 232, 255) : IM_COL32(255, 102, 102, 255);
                dl->AddCircleFilled(c, r, dark, 32);
                dl->AddCircle(c, r - th * 0.3f, rim, 32, fmaxf(1, th * 0.6f));
                float q = r * 0.42f;
                if (a) {
                    dl->AddLine(ImVec2(c.x - q, c.y - q), ImVec2(c.x + q, c.y + q), col, th);
                    dl->AddLine(ImVec2(c.x - q, c.y + q), ImVec2(c.x + q, c.y - q), col, th);
                } else {
                    dl->AddCircle(c, r * 0.5f, col, 24, th);
                }
            } else if (fam == 1) {  // Xbox: a dark disc, the letter in the button's colour
                ImU32 col = a ? IM_COL32(120, 200, 80, 255) : IM_COL32(236, 80, 70, 255);
                dl->AddCircleFilled(c, r, dark, 32);
                dl->AddCircle(c, r - th * 0.3f, col, 32, fmaxf(1, th * 0.6f));
                letter(a ? "A" : "B", c, h * 0.68f, col);
            } else {  // Switch: a light disc, the letter dark
                dl->AddCircleFilled(c, r, light, 32);
                letter(a ? "A" : "B", c, h * 0.68f, dark);
            }
            return h;
        }
        if (!strcmp(tok, "Menu") || !strcmp(tok, "Options")) {  // three lines: in a disc (Xbox), in a pill (PlayStation)
            float w = fam == 2 ? h * 0.72f : h, x0 = at.x;
            if (fam == 2) {
                dl->AddRectFilled(ImVec2(x0, at.y), ImVec2(x0 + w, at.y + h), dark, w * 0.5f);
                dl->AddRect(ImVec2(x0, at.y), ImVec2(x0 + w, at.y + h), rim, w * 0.5f, 0, fmaxf(1, th * 0.6f));
            } else {
                dl->AddCircleFilled(c, r, dark, 32);
                dl->AddCircle(c, r - th * 0.3f, rim, 32, fmaxf(1, th * 0.6f));
            }
            float mx = x0 + w * 0.5f, q = w * 0.24f;
            for (int k = -1; k <= 1; k++)
                dl->AddLine(ImVec2(mx - q, c.y + k * h * 0.17f), ImVec2(mx + q, c.y + k * h * 0.17f), light, fmaxf(1, th * 0.8f));
            return w;
        }
        if (!strcmp(tok, "Plus")) {
            dl->AddCircleFilled(c, r, light, 32);
            float q = r * 0.5f;
            dl->AddLine(ImVec2(c.x - q, c.y), ImVec2(c.x + q, c.y), dark, th * 1.2f);
            dl->AddLine(ImVec2(c.x, c.y - q), ImVec2(c.x, c.y + q), dark, th * 1.2f);
            return h;
        }
        // a shoulder button: a bumper, rounder on its outer top corner
        bool left = tok[0] == 'L';
        ImDrawFlags outer = left ? ImDrawFlags_RoundCornersTopLeft : ImDrawFlags_RoundCornersTopRight;
        float fs = h * 0.6f, w = fmaxf(f->CalcTextSizeA(fs, FLT_MAX, 0, tok).x + h * 0.6f, h * 1.25f);
        ImU32 fill = fam == 0 ? light : dark, ink = fam == 0 ? dark : light;
        ImVec2 p0(at.x, at.y + h * 0.1f), p1(at.x + w, at.y + h * 0.9f);
        dl->AddRectFilled(p0, p1, fill, h * 0.14f);
        dl->AddRectFilled(p0, p1, fill, h * 0.4f, outer);
        if (fam != 0) dl->AddRect(p0, p1, rim, h * 0.4f, outer, fmaxf(1, th * 0.6f));
        letter(tok, ImVec2(at.x + w * 0.5f, c.y), fs, ink);
        return w;
    }
    // the keyboard: a key cap; arrows and Enter as pictures
    int arrow = !strcmp(tok, "Left") ? 0 : !strcmp(tok, "Right") ? 1 : !strcmp(tok, "Up") ? 2 : !strcmp(tok, "Down") ? 3 : -1;
    bool enter = !strcmp(tok, "Enter");
    float fs = h * 0.62f, tw = arrow >= 0 ? 0 : f->CalcTextSizeA(fs, FLT_MAX, 0, tok).x;
    float w = arrow >= 0 ? h : fmaxf(tw + h * 0.56f + (enter ? h * 0.62f : 0), h);
    ImVec2 p1(at.x + w, at.y + h);
    dl->AddRectFilled(ImVec2(at.x, at.y + h * 0.08f), p1, IM_COL32(236, 236, 240, 70), h * 0.2f);  // (the cap's side, below)
    dl->AddRectFilled(at, ImVec2(p1.x, p1.y - h * 0.1f), theme_u32(kSurfaceHoverV), h * 0.2f);
    dl->AddRect(at, ImVec2(p1.x, p1.y - h * 0.1f), theme_u32(kTextV, 0.35f), h * 0.2f, 0, fmaxf(1, scale));
    ImVec2 m(at.x + w * 0.5f, at.y + h * 0.45f);
    if (arrow >= 0) {
        float q = h * 0.2f, k = q * 0.7f;
        ImVec2 t0, t1, t2;
        if (arrow == 0) t0 = ImVec2(m.x - q, m.y), t1 = ImVec2(m.x + k, m.y - q), t2 = ImVec2(m.x + k, m.y + q);
        else if (arrow == 1) t0 = ImVec2(m.x + q, m.y), t1 = ImVec2(m.x - k, m.y + q), t2 = ImVec2(m.x - k, m.y - q);
        else if (arrow == 2) t0 = ImVec2(m.x, m.y - q), t1 = ImVec2(m.x + q, m.y + k), t2 = ImVec2(m.x - q, m.y + k);
        else t0 = ImVec2(m.x, m.y + q), t1 = ImVec2(m.x - q, m.y - k), t2 = ImVec2(m.x + q, m.y - k);
        dl->AddTriangleFilled(t0, t1, t2, kText);
    } else {
        dl->AddText(f, fs, ImVec2(enter ? at.x + h * 0.28f : m.x - tw * 0.5f, m.y - fs * 0.5f), kText, tok);
        if (enter) {  // the return arrow: down, then left
            float x1 = p1.x - h * 0.3f, x0 = x1 - h * 0.34f, y0 = m.y - h * 0.18f, y1 = m.y + h * 0.1f, q = h * 0.11f;
            dl->AddLine(ImVec2(x1, y0), ImVec2(x1, y1), kText, th * 0.8f);
            dl->AddLine(ImVec2(x1, y1), ImVec2(x0, y1), kText, th * 0.8f);
            dl->AddTriangleFilled(ImVec2(x0 - q * 0.6f, y1), ImVec2(x0 + q, y1 - q), ImVec2(x0 + q, y1 + q), kText);
        }
    }
    return w;
}
// One hint: its icons (the key string's parts, "LB / RB" -> two icons), then what they do.
static void key_cap(ImDrawList *dl, ImVec2 &at, const char *key, const char *what, float scale) {
    ImGuiContext *g = ImGui::GetCurrentContext();
    bool pad = hint_force() >= 0 ? hint_force() < 3 : g->NavInputSource == ImGuiInputSource_Gamepad;
    int fam = !pad ? 0 : hint_force() >= 0 ? hint_force() : input_pad_family();
    ImFont *f = ImGui::GetFont();
    float fs = ImGui::GetFontSize() * 0.8f, h = fs + 10 * scale;
    char buf[64];
    snprintf(buf, sizeof buf, "%s", key);
    for (char *t = buf; t && *t;) {
        char *sep = strstr(t, " / ");
        if (sep) *sep = 0;
        at.x += hint_icon(dl, at, h, t, pad, fam, scale) + (sep ? 5 * scale : 0);
        t = sep ? sep + 3 : NULL;
    }
    ImVec2 ws = f->CalcTextSizeA(fs, FLT_MAX, 0, tr(what));
    dl->AddText(f, fs, ImVec2(at.x + 8 * scale, at.y + (h - fs) * 0.5f), kTextDim, tr(what));
    at.x += 8 * scale + ws.x + 26 * scale;
}
// mode: 0 the menu in game, 1 the start page's settings, 2 the start page's home (Play / Settings / Exit)
void menu_hint_bar(float scale, int mode);
static void hint_bar(float scale, bool in_game) { menu_hint_bar(scale, in_game ? 0 : 1); }
// The in-game menu's footer (the mockup's .options-footer): the hints centred, 24 px apart, each its key caps (light,
// 13 px - the text's height, owner 2026-12-06; a controller's own buttons) 7 px before what they do, 13 px text, 12 px under the page. (Owner 2026-12-06: the
// mockup's Reset All / Reset Category / right-click Back are not added - the hints stay the menu's own.)
// mode: 0 / 1 the menu's (the settings view of the start page too), 2 the start page's Home (Select, Play), 3 the install and
// shader pages (Move, Select), 4 the same with Back, 5 with Left / Right (buttons side by side) - setup.mm; all centred
static void hint_bar_ov(float scale, int mode = 0) {
    ImGuiContext *g = ImGui::GetCurrentContext();
    bool pad = hint_force() >= 0 ? hint_force() < 3 : g->NavInputSource == ImGuiInputSource_Gamepad;
    int fam = !pad ? 0 : hint_force() >= 0 ? hint_force() : input_pad_family();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImFont *f = ImGui::GetFont();
    float u = ov_unit(), fs = 13 * u, kh = 13 * u;  // (the icons as high as the text: owner 2026-12-06)
    ImVec2 at = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x, cy = at.y + 12 * u + 9 * u;
    const char *back = g_sidebar_focused || !g->NavCursorVisible ? "Close" : "Back";
    const char *items[5][2];
    int n = 0;
    bool layout = g_tab == 14 && mode < 2;  // (the Layout page: its own tabs, the controllers' drawings - controls_ui.mm)
    if (mode >= 6) {  // (the HDR calibration: 6 its steps with a slider, 7 the first of them, 8 its summary - hdr_cal)
        const char *ok = !pad ? "Enter" : fam == 2 ? "Cross" : "A", *no = !pad ? "Esc" : fam == 2 ? "Circle" : "B";
        items[n][0] = pad ? "DLeft / DRight" : "Left / Right", items[n++][1] = mode == 8 ? "Move" : "Adjust";
        items[n][0] = ok, items[n++][1] = mode == 8 ? "Select" : "Next";
        items[n][0] = no, items[n++][1] = mode == 7 ? "Skip" : "Back";
    } else if (mode >= 2) {  // (the start pages: setup.mm)
        if (pad) {
            items[n][0] = fam == 2 ? "Cross" : "A", items[n++][1] = "Select";
            if (mode == 2) items[n][0] = fam == 2 ? "Options" : fam == 1 ? "Menu" : "Plus", items[n++][1] = "Play";
        } else {
            items[n][0] = mode == 5 ? "Left / Right" : "Up / Down", items[n++][1] = "Move";
            items[n][0] = "Enter", items[n++][1] = "Select";
        }
        if (mode == 4) items[n][0] = !pad ? "Esc" : fam == 2 ? "Circle" : "B", items[n++][1] = "Back";
    } else if (pad) {
        const char *ok = fam == 2 ? "Cross" : "A", *no = fam == 2 ? "Circle" : "B";
        items[n][0] = fam == 2 ? "L1 / R1" : fam == 1 ? "LB / RB" : "L / R", items[n++][1] = "Category";
        if (layout) items[n][0] = fam == 2 ? "L2 / R2" : fam == 1 ? "LT / RT" : "ZL / ZR", items[n++][1] = "Controller";
        items[n][0] = ok, items[n++][1] = "Select";
        items[n][0] = no, items[n++][1] = back;
    } else {
        items[n][0] = "Q / E", items[n++][1] = "Category";
        if (layout) items[n][0] = "Z / C", items[n++][1] = "Controller";
        items[n][0] = "Enter", items[n++][1] = "Select";
        items[n][0] = "Left / Right", items[n++][1] = "Change";
        items[n][0] = "Esc", items[n++][1] = back;
    }
    // drawn from x 0, then moved to be centred (a controller's icons measure themselves as they are drawn)
    int v0 = dl->VtxBuffer.Size;
    float x = 0;
    for (int i = 0; i < n; i++) {
        if (i) x += 24 * u;
        char buf[64];
        snprintf(buf, sizeof buf, "%s", items[i][0]);
        for (char *t = buf; t && *t;) {
            char *sep = strstr(t, " / ");
            if (sep) *sep = 0;
            if (pad) x += hint_icon(dl, ImVec2(x, cy - kh * 0.5f), kh, t, true, fam, scale);
            else x += ov_keycap(dl, ImVec2(x, cy - kh * 0.5f), t, kh / 17);
            if (sep) x += 4 * u;
            t = sep ? sep + 3 : NULL;
        }
        x += 7 * u;
        const char *what = tr(items[i][1]);
        dl->AddText(f, fs, ImVec2(x, cy - fs * 0.55f), ov_col(229, 229, 229), what);
        x += f->CalcTextSizeA(fs, FLT_MAX, 0, what).x;
    }
    float dx = at.x + floorf((w - x) * 0.5f);
    for (int i = v0; i < dl->VtxBuffer.Size; i++) dl->VtxBuffer[i].pos.x += dx;
    ImGui::Dummy(ImVec2(w, hint_bar_height(scale)));
}
void menu_hint_bar(float scale, int mode) {
    if (g_ov) { hint_bar_ov(scale, mode); return; }
    ImGuiContext *g = ImGui::GetCurrentContext();
    bool pad = hint_force() >= 0 ? hint_force() < 3 : g->NavInputSource == ImGuiInputSource_Gamepad;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 at = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x;
    dl->AddLine(ImVec2(at.x, at.y + 4 * scale), ImVec2(at.x + w, at.y + 4 * scale), theme_u32(kLineV), fmaxf(1, scale));
    at.y += 14 * scale;
    const char *back = g_sidebar_focused || !g->NavCursorVisible ? (mode == 0 ? "Close" : "Back") : "Back";
    if (mode == 2) {  // (home: the buttons only)
        int fam = hint_force() >= 0 && hint_force() < 3 ? hint_force() : input_pad_family();
        if (pad) key_cap(dl, at, fam == 2 ? "Cross" : "A", "Select", scale), key_cap(dl, at, fam == 2 ? "Options" : fam == 1 ? "Menu" : "Plus", "Play", scale);
        else key_cap(dl, at, "Up / Down", "Move", scale), key_cap(dl, at, "Enter", "Select", scale);
    } else if (pad) {
        int fam = hint_force() >= 0 && hint_force() < 3 ? hint_force() : input_pad_family();
        const char *ok = fam == 2 ? "Cross" : "A", *no = fam == 2 ? "Circle" : "B";
        const char *lr = fam == 2 ? "L1 / R1" : fam == 1 ? "LB / RB" : "L / R";
        key_cap(dl, at, lr, "Category", scale);
        key_cap(dl, at, ok, "Select", scale);
        key_cap(dl, at, no, back, scale);
    } else {
        key_cap(dl, at, "Q / E", "Category", scale);
        key_cap(dl, at, "Enter", "Select", scale);
        key_cap(dl, at, "Left / Right", "Change", scale);
        key_cap(dl, at, "Esc", back, scale);
    }
    ImGui::Dummy(ImVec2(w, hint_bar_height(scale)));
}

void menu_tabs_draw(float scale, ImFont *font, ImFont *font_big, bool, void (*prelaunch)(float)) {
    ImFont *f0 = g_font, *f1 = g_font_big;
    g_font = font, g_font_big = font_big;
    ImGuiStyle saved = ImGui::GetStyle();  // the menu's look (another UI may have its own style)
    style_init();
    ImGui::GetStyle().ScaleAllSizes(scale);
    tabs_body(scale, prelaunch);
    restore_dialog_ingame(scale);  // (the configuration page before the game shows the Quit tab too - #133)
    ImGui::GetStyle() = saved;
    g_font = f0, g_font_big = f1;
}

// ---- HDR calibration (1.1.0, owner 2026-12-11: the mockup overlay-menu/hdr-calibration-mockup.html): three steps in
// the menu window, then a summary - 1 Peak brightness: a white square at the display's brightest (10000 nits: the
// display clips it to its own), a star in it at the value chosen, raised until the star disappears; 2 Game brightness:
// the live game through the menu (its HDR picture, as in play) with a card at the game's white beside it; 3 UI
// brightness: the menu itself, with a few of its rows over the game. ui_hdr.frag draws the square and the card in nits
// (exec.c vk_hdr_cal), the rest of the menu at UI brightness. It opens by itself the first time HDR is turned on
// (settings hdr_calibrated), and from Display > HDR. B / Esc: back a step; on the first, skipped (the values as before).
#ifndef __APPLE__
extern "C" void vk_hdr_cal(const float r[11]);  // (nvn/vulkan/exec.c)
#else
static void vk_hdr_cal(const float *) {}
#endif
extern "C" float renderer_picture_aspect(void);
static void hdr_cal_end(bool keep) {
    if (!keep) g_settings.hdr_peak = g_cal_saved[0], g_settings.hdr_game_white = g_cal_saved[1], g_settings.hdr_ui_white = g_cal_saved[2];
    g_settings.hdr_calibrated = true;
    settings_save();
    g_cal = -1;
    vk_hdr_cal(NULL);
    LOG("[hdr] calibration %s: peak %d, game %d, UI %d nits\n", keep ? "done" : "skipped", g_settings.hdr_peak,
        g_settings.hdr_game_white, g_settings.hdr_ui_white);
}
static void hdr_cal_start(void) {
    g_cal_saved[0] = g_settings.hdr_peak, g_cal_saved[1] = g_settings.hdr_game_white, g_cal_saved[2] = g_settings.hdr_ui_white;
    g_settings.hdr_peak = 400;  // (the star shows at first: raised until it disappears)
    g_cal = 0, g_cal_btn = 0;
    LOG("[hdr] calibration\n");
}
// text centred on cx, wrapped at `wrap`; returns its height
static float cal_text(ImDrawList *dl, ImFont *f, float size, float cx, float y, float wrap, ImU32 col, const char *s) {
    const char *t = s, *end = s + strlen(s);
    float y0 = y, lh = size * 1.45f;
    while (t < end) {
        const char *e = f->CalcWordWrapPositionA(size / f->FontSize, t, end, wrap);
        if (e <= t) e = t + 1;
        const char *le = e;
        while (le > t && (le[-1] == ' ' || le[-1] == '\n')) le--;
        float w = f->CalcTextSizeA(size, FLT_MAX, 0, t, le).x;
        dl->AddText(f, size, ImVec2(floorf(cx - w * 0.5f), y), col, t, le);
        y += lh;
        t = e;
        while (t < end && (*t == ' ' || *t == '\n')) t++;
    }
    return y - y0;
}
static void hdr_cal_draw(float scale) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImFont *f = ImGui::GetFont();
    ImGuiIO &io = ImGui::GetIO();
    float u = ov_unit(), ln = ov_line(u);
    ImVec2 p0 = ImGui::GetCursorScreenPos(), av = ImGui::GetContentRegionAvail();
    float hint_h = hint_bar_height(scale), W = av.x, cx = p0.x + W * 0.5f, bottom = p0.y + av.y - hint_h;
    struct Val { int *v; int lo, hi, step; } vals[3] = {{&g_settings.hdr_peak, 400, 2000, 50},  // (2000: the star may never disappear where the system compresses)
                                                        {&g_settings.hdr_game_white, 80, 500, 5},
                                                        {&g_settings.hdr_ui_white, 80, 500, 5}};
    static const char *const names[4] = {"Peak brightness", "Game brightness", "UI brightness", "Done"};
    float cal[11] = {0};
    // ---- the keys (d-pad / stick / arrows adjust, A / Enter on, B / Esc back)
    auto pressed = [](ImGuiKey k) { return ImGui::IsKeyPressed(k, true); };
    int dir = pressed(ImGuiKey_RightArrow) || pressed(ImGuiKey_GamepadDpadRight) || pressed(ImGuiKey_GamepadLStickRight) ? 1
            : pressed(ImGuiKey_LeftArrow) || pressed(ImGuiKey_GamepadDpadLeft) || pressed(ImGuiKey_GamepadLStickLeft) ? -1 : 0;
    bool ok = ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false) ||
              ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false);
    bool back = ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false);
    int step = g_cal;
    if (step < 3 && dir) {
        Val &v = vals[step];
        *v.v = std::max(v.lo, std::min(v.hi, (*v.v / v.step + dir) * v.step));
    }
    if (step == 3 && dir) g_cal_btn = dir > 0 ? 1 : 0;
    // ---- the steps along the top (the tabs' look: equal columns, capitals, the shown one over a gold glow)
    float item_h = 30 * u, colw = W / 4, by = p0.y + item_h, fs = 13 * u;
    for (int k = 0; k < 4; k++) {
        ImVec2 a(p0.x + k * colw, p0.y), z(a.x + colw, by);
        bool cur = k == step, past = k < step;
        bool hov = ImGui::IsMouseHoveringRect(a, z);
        if (hov && ImGui::IsMouseClicked(0)) g_cal = k;
        if (k) dl->AddRectFilled(ImVec2(a.x, a.y + 3 * u), ImVec2(a.x + ln, by - 10 * u), ov_col(255, 255, 255, 0.22f));
        if (cur) {
            float ym = by - item_h * 0.58f;
            ImU32 g_hi = ov_col(OV_ACCENT, 0.28f), g_mid = ov_col(OV_ACCENT, 0.06f), g_lo = ov_col(OV_ACCENT, 0);
            dl->AddRectFilledMultiColor(ImVec2(a.x, ym), z, g_mid, g_mid, g_hi, g_hi);
            dl->AddRectFilledMultiColor(a, ImVec2(z.x, ym), g_lo, g_lo, g_mid, g_mid);
            dl->AddRectFilled(ImVec2(a.x, by - 2 * u), z, ov_col(OV_ACCENT));
        }
        char up[64];
        snprintf(up, sizeof up, "%s", tr(names[k]));
        tr_upper(up);
        float tw = ov_text_w(f, fs, up, 0.06f), r = 7.5f * u, gap = 6 * u;
        float sx = a.x + (colw - tw - 2 * r - gap) * 0.5f, ty = a.y + (item_h - 8 * u - fs) * 0.5f;
        ImU32 col = cur || hov ? ov_col(255, 255, 255) : past ? ov_col(201, 203, 208) : ov_col(139, 142, 148);
        ImVec2 cc(sx + r, ty + fs * 0.55f);
        if (past) {
            dl->AddCircleFilled(cc, r, col, 24);
            ImVec2 tick[3] = {ImVec2(cc.x - r * 0.45f, cc.y), ImVec2(cc.x - r * 0.1f, cc.y + r * 0.38f),
                              ImVec2(cc.x + r * 0.48f, cc.y - r * 0.38f)};
            dl->AddPolyline(tick, 3, ov_col(0, 0, 0), 0, 1.6f * u);
        } else {
            dl->AddCircle(cc, r, cur ? ov_col(OV_ACCENT) : col, 24, 1.3f * u);
            char num[4];
            snprintf(num, sizeof num, "%d", k + 1);
            float nw = f->CalcTextSizeA(10 * u, FLT_MAX, 0, num).x;
            dl->AddText(f, 10 * u, ImVec2(cc.x - nw * 0.5f, cc.y - 5.5f * u), cur ? ov_col(OV_ACCENT) : col, num);
        }
        ov_text(dl, f, fs, ImVec2(sx + 2 * r + gap, ty), col, up, 0.06f);
    }
    dl->AddRectFilled(ImVec2(p0.x, by), ImVec2(p0.x + W, by + ln), ov_col(255, 255, 255, 0.22f));
    step = g_cal;
    // ---- the title and what to do
    float y = by + 26 * u;
    {
        const char *t = tr(step < 3 ? names[step] : "Done");
        float ts = 20 * u, tw = f->CalcTextSizeA(ts, FLT_MAX, 0, t).x;
        ov_text(dl, f, ts, ImVec2(floorf(cx - tw * 0.5f), y), ov_col(255, 255, 255), t, 0, true);
        y += ts + 12 * u;
    }
    static const char *const leads[4] = {
        "Raise the value bit by bit and stop just as the star disappears into the square: the game then knows how bright "
        "your display goes.",
        "Adjust until the white card looks like a sheet of white paper in your room: bright, but not dazzling. The game's "
        "whites are this bright.",
        "The HUD, the game's menus and this menu. Adjust until they read well without glaring next to the game.",
        "You can change these values at any time in Display > HDR, or calibrate again from there."};
    y += cal_text(dl, f, 14 * u, cx, y, fminf(W * 0.62f, 560 * u), ov_col(198, 200, 205), tr(leads[step])) + 18 * u;
    // ---- the slider (steps 1-3), at the bottom
    float sl_y = bottom - 46 * u;
    auto slider = [&](Val &v, const char *label) {
        float bw = 260 * u, lw = 120 * u, vw = 90 * u, gap = 18 * u, total = lw + gap + bw + gap + vw;
        float sx = cx - total * 0.5f, bx0 = sx + lw + gap, bx1 = bx0 + bw;
        const char *l = tr(label);
        float fsl = 14 * u, lwid = f->CalcTextSizeA(fsl, FLT_MAX, 0, l).x;
        dl->AddText(f, fsl, ImVec2(bx0 - gap - lwid, sl_y - fsl * 0.55f), ov_col(229, 229, 229), l);
        static bool drag;
        ImVec2 ha(bx0 - 8 * u, sl_y - 12 * u), hz(bx1 + 8 * u, sl_y + 12 * u);
        if (ImGui::IsMouseClicked(0) && ImGui::IsMouseHoveringRect(ha, hz)) drag = true;
        if (!ImGui::IsMouseDown(0)) drag = false;
        if (drag) {
            float t = std::max(0.0f, std::min(1.0f, (io.MousePos.x - bx0) / bw));
            *v.v = (int)lroundf((v.lo + t * (v.hi - v.lo)) / v.step) * v.step;
        }
        float t = (float)(*v.v - v.lo) / (v.hi - v.lo);
        t = std::max(0.0f, std::min(1.0f, t));
        dl->AddRectFilled(ImVec2(bx0, sl_y - 1.5f * u), ImVec2(bx1, sl_y + 1.5f * u), ov_col(255, 255, 255, 0.18f), 1.5f * u);
        dl->AddRectFilled(ImVec2(bx0, sl_y - 1.5f * u), ImVec2(bx0 + t * bw, sl_y + 1.5f * u), ov_col(OV_ACCENT), 1.5f * u);
        dl->AddCircleFilled(ImVec2(bx0 + t * bw, sl_y), 9 * u, ov_col(OV_ACCENT, 0.4f), 24);
        dl->AddCircleFilled(ImVec2(bx0 + t * bw, sl_y), 6.5f * u, ov_col(255, 255, 255), 24);
        char vt[32];
        snprintf(vt, sizeof vt, "%d nits", *v.v);
        ov_text(dl, f, 16 * u, ImVec2(bx1 + gap, sl_y - 16 * u * 0.55f), ov_col(OV_ACCENT), vt, 0, true);
    };
    if (step == 0) {
        // the pattern: a black field, the square in it at the display's brightest, the star at the value chosen
        float fw = 400 * u, fh = std::min(250 * u, sl_y - 44 * u - y), bs = std::min(140 * u, fh * 0.62f);
        ImVec2 fa(cx - fw * 0.5f, y), fz(cx + fw * 0.5f, y + fh);
        dl->AddRectFilled(fa, fz, ov_col(5, 5, 5));
        ImVec2 ba(floorf(cx - bs * 0.5f), floorf(y + (fh - bs) * 0.5f)), bz(ba.x + bs, ba.y + bs);
        dl->AddRectFilled(ba, bz, ov_col(255, 255, 255));
        ImVec2 sc((ba.x + bz.x) * 0.5f, (ba.y + bz.y) * 0.5f + bs * 0.03f);
        float ro = bs * 0.33f, ri = ro * 0.42f;
        ImVec2 pt[10];
        for (int i = 0; i < 10; i++) {
            float a = 3.14159265f * (-0.5f + i * 0.2f), r = i & 1 ? ri : ro;
            pt[i] = ImVec2(sc.x + cosf(a) * r, sc.y + sinf(a) * r);
        }
        ImDrawListFlags fl = dl->Flags;
        dl->Flags &= ~ImDrawListFlags_AntiAliasedFill;  // (no seams between the star's pieces)
        ImVec2 inner[5] = {pt[1], pt[3], pt[5], pt[7], pt[9]};
        dl->AddConvexPolyFilled(inner, 5, ov_col(0, 0, 0));
        for (int i = 0; i < 5; i++) dl->AddTriangleFilled(pt[i * 2 + 1], pt[i * 2], pt[(i * 2 + 9) % 10], ov_col(0, 0, 0));
        dl->Flags = fl;
        cal[0] = ba.x, cal[1] = ba.y, cal[2] = bz.x, cal[3] = bz.y;
        cal[8] = 10000, cal[9] = (float)g_settings.hdr_peak;
        cal_text(dl, f, 12 * u, cx, sl_y + 20 * u, W * 0.7f, ov_col(125, 128, 135),
                 tr("If the star never disappears, leave the highest value: your display goes brighter."));
    } else if (step <= 2) {
        // the game, live, through the menu (its HDR picture as in play)
        extern bool menu_live_picture(float x0, float y0, float x1, float y1);
        float asp = renderer_picture_aspect();
        if (asp < 0.5f || asp > 6) asp = 16.0f / 9;
        float ph = sl_y - 34 * u - y, pw = ph * asp;
        if (pw > W * 0.62f) pw = W * 0.62f, ph = pw / asp;
        float px0 = floorf(cx - pw * 0.5f), py0 = floorf(y), px1 = px0 + floorf(pw), py1 = py0 + floorf(ph);
        if (menu_live_picture(px0, py0, px1, py1))
            dl->AddRect(ImVec2(px0 - ln, py0 - ln), ImVec2(px1 + ln, py1 + ln), ov_col(255, 255, 255, 0.14f), 0, 0, ln);
        if (step == 1) {  // the card: the game's white
            float cw = pw * 0.12f, ch = cw * 1.3f;
            ImVec2 ca(px1 - cw - pw * 0.03f, py0 + ph * 0.12f), cz(ca.x + cw, ca.y + ch);
            dl->AddRectFilled(ImVec2(ca.x + 2 * u, ca.y + 3 * u), ImVec2(cz.x + 2 * u, cz.y + 3 * u), ov_col(0, 0, 0, 0.45f), 2 * u);
            dl->AddRectFilled(ca, cz, ov_col(255, 255, 255), 2 * u);
            cal[4] = ca.x, cal[5] = ca.y, cal[6] = cz.x, cal[7] = cz.y;
            cal[10] = (float)g_settings.hdr_game_white;
        } else {  // a few of the menu's rows over the game
            float rw = std::min(230 * u, pw * 0.45f), rh = 24 * u, pad = 10 * u;
            ImVec2 ma(px0 + pw * 0.03f, py1 - ph * 0.04f - (16 * u + 3 * rh + 2 * pad)), mz(ma.x + rw, py1 - ph * 0.04f);
            dl->AddRectFilled(ma, mz, ov_col(10, 10, 12, 0.86f), 3 * u);
            char t[48];
            snprintf(t, sizeof t, "%s", tr("Display"));
            tr_upper(t);
            ov_text(dl, f, 10 * u, ImVec2(ma.x + pad, ma.y + pad), ov_col(201, 203, 208), t, 0.14f);
            float ry = ma.y + pad + 16 * u;
            dl->AddRectFilled(ImVec2(ma.x + pad, ry - 3 * u), ImVec2(mz.x - pad, ry - 3 * u + ln), ov_col(255, 255, 255, 0.15f));
            char v1[32], v2[32];
            snprintf(v1, sizeof v1, "%d nits", g_settings.hdr_peak);
            snprintf(v2, sizeof v2, "%d nits", g_settings.hdr_game_white);
            const char *rows[3][2] = {{"HDR", tr("On")}, {tr("Peak brightness"), v1}, {tr("Game brightness"), v2}};
            for (int i = 0; i < 3; i++, ry += rh) {
                if (!i) dl->AddRectFilledMultiColor(ImVec2(ma.x + pad, ry), ImVec2(mz.x - pad, ry + rh), ov_col(OV_ACCENT, 0.22f),
                                                    ov_col(OV_ACCENT, 0), ov_col(OV_ACCENT, 0), ov_col(OV_ACCENT, 0.22f));
                if (!i) dl->AddRectFilled(ImVec2(ma.x + pad, ry), ImVec2(ma.x + pad + 2 * u, ry + rh), ov_col(OV_ACCENT));
                float rf = 12 * u, vw2 = f->CalcTextSizeA(rf, FLT_MAX, 0, rows[i][1]).x;
                dl->AddText(f, rf, ImVec2(ma.x + pad + 7 * u, ry + (rh - rf) * 0.5f), ov_col(255, 255, 255), rows[i][0]);
                dl->AddText(f, rf, ImVec2(mz.x - pad - 5 * u - vw2, ry + (rh - rf) * 0.5f), ov_col(201, 203, 208), rows[i][1]);
            }
        }
    }
    if (step < 3) slider(vals[step], names[step]);
    else {  // the summary: the three values, Done / Start over
        float rw = 380 * u, rh = 36 * u;
        y += 10 * u;
        for (int i = 0; i < 3; i++, y += rh) {
            const char *l = tr(names[i]);
            char v[32];
            snprintf(v, sizeof v, "%d nits", *vals[i].v);
            float rf = 16 * u, vw = f->CalcTextSizeA(rf, FLT_MAX, 0, v).x;
            dl->AddText(f, rf, ImVec2(cx - rw * 0.5f + 12 * u, y + (rh - rf) * 0.5f), ov_col(229, 229, 229), l);
            ov_text(dl, f, rf, ImVec2(cx + rw * 0.5f - 12 * u - vw, y + (rh - rf) * 0.5f), ov_col(OV_ACCENT), v, 0, true);
            dl->AddRectFilled(ImVec2(cx - rw * 0.5f, y + rh - ln), ImVec2(cx + rw * 0.5f, y + rh), ov_col(255, 255, 255, 0.1f));
        }
        y += 34 * u;
        static const char *const bn[2] = {"Done", "Start over"};
        float bw = 170 * u, bh = 36 * u, gap = 14 * u, bx = cx - bw - gap * 0.5f;
        for (int i = 0; i < 2; i++) {
            ImVec2 a(bx + i * (bw + gap), y), z(a.x + bw, y + bh);
            if (ImGui::IsMouseHoveringRect(a, z) && ImGui::IsMouseClicked(0)) g_cal_btn = i, ok = true;
            bool sel = g_cal_btn == i;
            if (sel) dl->AddRectFilledMultiColor(a, z, ov_col(OV_ACCENT, 0.04f), ov_col(OV_ACCENT, 0.04f), ov_col(OV_ACCENT, 0.26f),
                                                 ov_col(OV_ACCENT, 0.26f));
            dl->AddRect(a, z, sel ? ov_col(OV_ACCENT) : ov_col(255, 255, 255, 0.22f), 2 * u, 0, sel ? 1.5f * u : ln);
            char up[48];
            snprintf(up, sizeof up, "%s", tr(bn[i]));
            tr_upper(up);
            float tf = 13 * u, tw = ov_text_w(f, tf, up, 0.1f);
            ov_text(dl, f, tf, ImVec2(a.x + (bw - tw) * 0.5f, a.y + (bh - tf) * 0.5f), sel ? ov_col(255, 255, 255) : ov_col(201, 203, 208),
                    up, 0.1f);
        }
    }
    // ---- the hints, the menu's own bar
    ImGui::SetCursorScreenPos(ImVec2(p0.x, bottom));
    hint_bar_ov(scale, step == 3 ? 8 : step == 0 ? 7 : 6);
    vk_hdr_cal(step == 0 || step == 1 ? cal : NULL);
    if (ok) {
        if (step < 3) g_cal = step + 1;
        else if (g_cal_btn == 0) hdr_cal_end(true);
        else g_cal = 0, g_cal_btn = 0, g_settings.hdr_peak = 400;
    } else if (back) {
        if (step == 0) hdr_cal_end(false);
        else g_cal = step - 1;
    }
}

// ---- the performance overlay: rows of a coloured label and up to three values, the frame time graph, then the
// hardware's names, the upscaler and resolution, and Mario's position. Each part has its switch (Performance tab).
#ifdef _WIN32  // (the temporal upscalers are Windows only)
extern "C" bool vk_temporal_enabled(void);
extern "C" bool vk_fsr4_available(void);
#endif
extern "C" float vk_display_frame_ms(void);
#define PERF_COLS 18.6f  // the overlay's width in font heights

static void perf_row(const char *label, ImVec4 color, const char *a, const char *b, const char *c) {
    float em = ImGui::GetFontSize(), x0 = ImGui::GetCursorPosX();
    ImGui::TextColored(color, "%s", label);
    if (a) { ImGui::SameLine(x0 + em * 3.3f); ImGui::TextUnformatted(a); }
    if (b) { ImGui::SameLine(x0 + em * 7.5f); ImGui::TextUnformatted(b); }
    if (c) { ImGui::SameLine(x0 + em * 12.1f); ImGui::TextUnformatted(c); }
}

// "43%" / "40 C": the value with its unit, or "-" where this PC doesn't tell
static const char *perf_num(char *buf, size_t n, int v, const char *unit) {
    if (v < 0) return "-";
    snprintf(buf, n, "%d%s", v, unit);
    return buf;
}

static void draw_performance(void) {
    // (white on black - owner 2026-12-09 -, not the theme's brown ink: the text's colour is set where this is drawn)
    const ImVec4 white(1, 1, 1, 1);
    char a[48], b[48], c[48];
    float em = ImGui::GetFontSize();
    // frame times of the last 180 presents
    static float times[180];
    static int at, filled;
    float dt = ImGui::GetIO().DeltaTime * 1000.0f;
    float shown = vk_display_frame_ms();  // (the display's own spacing where the driver reports it: pacing.c)
    if (shown > 0) dt = shown;
    times[at] = dt, at = (at + 1) % 180;
    if (filled < 180) filled++;
    float worst = 0, sum = 0, recent = 0;
    int n_recent = 0;
    for (int i = 0; i < filled; i++) {
        float t = times[(at - 1 - i + 360) % 180];
        if (t > worst) worst = t;
        sum += t;
        if (recent < 500.0f) recent += t, n_recent++;  // (the average over the last half second)
    }
    float ms = n_recent ? recent / n_recent : 0;
#ifndef __APPLE__
    VulkanOverlayStats s = vk_overlay_stats();
    if (g_settings.overlay_gpu) {
        char t[16], w[16];
        perf_row("GPU", white, perf_num(a, sizeof a, s.gpu_usage, "%"), perf_num(t, sizeof t, s.gpu_temp_c, " C"),
                 perf_num(w, sizeof w, s.gpu_power_w, " W"));
        if (s.vram_budget_mib) {
            snprintf(a, sizeof a, "%.2f GB", s.vram_mib / 1024.0);
            snprintf(b, sizeof b, "/ %.1f GB", s.vram_budget_mib / 1024.0);
            perf_row("VRAM", white, a, b, s.gpu_clock_mhz > 0 ? perf_num(c, sizeof c, s.gpu_clock_mhz, " MHz") : NULL);
        }
    }
    if (g_settings.overlay_cpu) {
        char t[16];
        if (s.game_cpu_usage >= 0) snprintf(c, sizeof c, "game %d%%", s.game_cpu_usage);
        perf_row("CPU", white, perf_num(a, sizeof a, s.cpu_usage, "%"), perf_num(t, sizeof t, s.cpu_temp_c, " C"),
                 s.game_cpu_usage >= 0 ? c : NULL);
    }
    if (g_settings.overlay_ram && s.ram_total_mib) {
        snprintf(a, sizeof a, "%.1f GB", s.ram_used_mib / 1024.0);
        snprintf(b, sizeof b, "/ %.1f GB", s.ram_total_mib / 1024.0);
        snprintf(c, sizeof c, "game %.1f GB", s.game_ram_mib / 1024.0);
        perf_row("RAM", white, a, b, s.game_ram_mib ? c : NULL);
    }
#endif
    if (ms > 0) {
        snprintf(a, sizeof a, "%.0f", 1000.0f / ms);
        snprintf(b, sizeof b, "%.1f ms", ms);
        snprintf(c, sizeof c, "max %.1f ms", worst);
        perf_row("FPS", white, a, b, c);
    } else perf_row("FPS", white, "-", NULL, NULL);
    if (g_settings.overlay_graph) {
        // the frame times as a line: flat when every frame takes as long, a spike at a hitch
        ImGui::Dummy(ImVec2(0, em * 0.25f));
        ImVec2 p = ImGui::GetCursorScreenPos(), size(em * PERF_COLS, em * 2.2f);
        ImDrawList *dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), ov_col(255, 255, 255, 0.07f), em * 0.3f);
        dl->AddRect(p, ImVec2(p.x + size.x, p.y + size.y), ov_col(255, 255, 255, 0.22f), em * 0.3f);
        float top = filled ? sum / filled * 2.0f : 33.4f;
        if (top < worst * 1.1f) top = worst * 1.1f;
        if (top < 1) top = 1;
        ImVec2 pts[180];
        float pad = em * 0.6f;
        for (int i = 0; i < filled; i++) {
            float t = times[(at - filled + i + 360) % 180];
            pts[i] = ImVec2(p.x + pad + (size.x - 2 * pad) * (filled > 1 ? (float)i / (filled - 1) : 0),
                            p.y + size.y - pad * 0.5f - (size.y - pad) * (t / top));
        }
        if (filled > 1) dl->AddPolyline(pts, filled, ov_col(OV_ACCENT), 0, em * 0.07f < 1 ? 1 : em * 0.07f);
        ImGui::Dummy(size);
        ImGui::Dummy(ImVec2(0, em * 0.15f));
    } else ImGui::Dummy(ImVec2(em * PERF_COLS, 0));  // (the overlay keeps its width)
#ifndef __APPLE__
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + em * PERF_COLS);
    if (g_settings.overlay_hardware) {
        if (s.gpu_name && *s.gpu_name) ImGui::TextColored(white, "%s", s.gpu_name);
        if (s.cpu_name && *s.cpu_name) ImGui::TextColored(white, "%s", s.cpu_name);
    }
    if (g_settings.overlay_render) {
        const char *up = g_settings.res_mode == RES_MATCH ? "Off" : g_settings.upscaler == UPSCALE_FSR1 ? "FSR 1" :
                         g_settings.upscaler == UPSCALE_MITCHELL ? "Mitchell" : "Bilinear";
        const char *aa = g_settings.antialias == AA_SMAA ? "SMAA" : g_settings.antialias == AA_FXAA ? "FXAA" : "Off";
#ifndef __APPLE__  // (temporal upscaling: Windows, and FSR 2 on Linux)
        char name[48];
        if (vk_temporal_enabled()) {
            static const char *const modes[DLSS_MODE_COUNT] = {"", "Native AA", "Quality", "Balanced", "Performance"};
            int backend = g_settings.temporal_backend, mode = *settings_temporal_mode();
            const char *tech = "DLSS";
            if (backend == TEMPORAL_XESS) tech = "XeSS";
#ifdef _WIN32
            else if (backend == TEMPORAL_FSR4) tech = vk_fsr4_available() ? "FSR 4" : "FSR 3.1";
#endif
            else if (backend == TEMPORAL_FSR3) tech = "FSR 3.1";
            else if (backend == TEMPORAL_FSR2) tech = "FSR 2";
            if (mode < 0 || mode >= DLSS_MODE_COUNT) mode = 0;
            snprintf(name, sizeof name, "%s %s", tech, backend == TEMPORAL_DLSS && mode == DLSS_DLAA ? "DLAA" : modes[mode]);
            up = name, aa = "Temporal";
        }
#endif
        ImGui::TextColored(white, tr_fmt("Upscaler: %s | Anti-aliasing: %s"), up, aa);
        if (s.render_w && s.out_w) ImGui::TextColored(white, "%u x %u -> %u x %u", s.render_w, s.render_h, s.out_w, s.out_h);
    }
    ImGui::PopTextWrapPos();
#endif
}
#ifdef __APPLE__
void menu_render(id<MTLDevice> dev, id<MTLCommandBuffer> cb, id<MTLTexture> target) {
    const double tw = target.width, th = target.height;
#else
void menu_render(void *cmd, uint32_t target_w, uint32_t target_h) {
    const double tw = target_w, th = target_h;
#endif
    // the zoom: closing done - the picture fills its place again - the menu closes now; opening done - still
    float zoom = -1;  // (0 the picture in its place in the window .. 1 in the menu; -1 no zoom this frame)
    // (closing done: this frame is still drawn as the zoom's end - the picture over its whole place - and the menu closes
    // after it. Closed here, before drawing, the frame the game had already drawn for the open menu - its picture only
    // in the book's place - showed alone for a frame; owner 2026-12-04)
    bool close_after = false;
    if (int zd = g_zoom_dir.load()) {
        double p = zoom_progress();
        static const char *hold = getenv("CTOAD_MENU_ZOOM_AT");  // (test: hold the opening at this point, 0..1)
        if (hold && zd == 1) p = atof(hold);
        if (p >= 1 && zd == -1) close_after = true, zoom = 0;
        else if (p >= 1) g_zoom_dir = 0;
        else {
            float e = (float)(p * p * (3 - 2 * p));
            zoom = zd == 1 ? e : 1 - e;
        }
    }
    vk_hdr_cal(NULL);  // (the HDR calibration's regions: only while it is drawn - hdr_cal_draw)
    bool open = g_open.load(), setup = g_setup.load();
    bool kbd = g_kbd.load() == 1, note = g_note.load() == 1, pick = g_pick.load() == 1, ctl = g_ctl.load() == 1;
    if (!open && g_cal >= 0) hdr_cal_end(false);  // (the menu closed over it: skipped)
    if (!open && !kbd && !note && !pick && !ctl && !setup && !menu_stats_visible()) {
        if (g_inited) { pthread_mutex_lock(&q_lock); q_events.clear(); pthread_mutex_unlock(&q_lock); }
        return;
    }
#ifdef __APPLE__
    if (!g_inited) init(dev);
#else
    if (!g_inited) init();
#endif
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)tw, (float)th);
    io.DisplayFramebufferScale = ImVec2(1, 1);
    io.MouseDrawCursor = open && !setup && g_draw_mouse_cursor.load();
    static double last;
    double now = SDL_GetTicksNS() / 1e9;
    io.DeltaTime = last > 0 && now > last ? (float)(now - last) : 1.0f / 60;
    last = now;
    drain_events(io);
    // ImGui 1.91.9: a tap of the pad's menu button (Triangle / Y) leaves NavWindowingToggleLayer set with no toggle
    // key; a keyboard navigation key afterwards made NewFrame test that key (ImGuiKey_None) and assert (crash
    // 2026-12-08, the Layout tab with a DualSense). Without a key there is no Alt toggle to finish: clear it.
    if (g_ctx->NavWindowingToggleLayer && g_ctx->NavWindowingToggleKey == ImGuiKey_None && !g_ctx->NavWindowingTarget)
        g_ctx->NavWindowingToggleLayer = false;
    // fonts are built at 34/56 px for a ~1080 px tall output; scale to the window. The menu and overlays at 68% of
    // that (a menu over about 40% of the game's picture); the start pages (the installer, the configuration page: the
    // menu's tabs) a little larger than in play.
    float scale = (float)(th / 1080.0) * (setup ? 0.8f : 0.68f);
    if (scale < 0.45f) scale = 0.45f;
    io.FontGlobalScale = scale;

#ifdef __APPLE__
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
#endif
    // spacing/rounding follow the output size too (style tuned for 1080 p)
    static ImGuiStyle base;
    static float style_scale = -1;
    if (style_scale < 0) base = ImGui::GetStyle();
    if (fabsf(style_scale - scale) > 0.01f) {
        ImGui::GetStyle() = base;
        ImGui::GetStyle().ScaleAllSizes(scale);
        // (ScaleAllSizes rounds the pointer's scale down to a whole number: 0 below a 1.5x scale, so on a 1080p or
        // 1440p screen the menu's pointer was drawn at size 0 - #5, #11. Its size follows the screen, never below 1.)
        ImGui::GetStyle().MouseCursorScale = fmaxf(1.0f, scale / 0.68f);
        style_scale = scale;
    }
    // the in-game menu's look (the owner's mockup) while it is open and on the start pages (setup.mm); the rest keep the book's palette
    g_ov = (open || setup || ((pick || ctl) && !kbd && !note)) && overlay_mode();  // (player 2's window too: pick_draw)
    if (g_ov) theme_overlay();
    else theme_captain_toad();
    style_colors();
#ifndef __APPLE__
    {   // the menu's language changed (Language > Menu language, or System language while it follows the game's):
        // its texts and fonts again, at once (owner 2026-12-06: it applied at the next start). Between frames; the
        // render thread holds the queue here (device.c overlay_draw), which the font upload uses.
        static int lang_m = -999, lang_g = -999;
        int lm = g_settings.menu_language, lg = g_settings.language;
        if (lang_m == -999) lang_m = lm, lang_g = lg;
        else if (lm != lang_m || lg != lang_g) {
            lang_m = lm, lang_g = lg;
            i18n_reload();
            load_fonts();
            ImGui_ImplVulkan_CreateFontsTexture();
            LOG("[i18n] menu language now %s\n", i18n_lang());
        }
    }
#endif
#ifdef __APPLE__
    ImGui_ImplMetal_NewFrame(rp);
#else
    ImGui_ImplVulkan_NewFrame();
#endif
    ImGui::NewFrame();

    if (setup) {
        setup_draw(scale, g_menu_font, g_menu_font_big);
        open = false;
    } else if (stats_wanted() && (!open || !g_settings.performance_overlay)) {
        bool advanced = g_settings.performance_overlay;
        float margin = 16 * scale;
        // the overlay's corner, size and background are the player's choice; the plain FPS counter stays top right
        int corner = advanced ? g_settings.overlay_corner : OVERLAY_TOP_RIGHT;
        bool right = corner == OVERLAY_TOP_RIGHT || corner == OVERLAY_BOTTOM_RIGHT;
        bool bottom = corner == OVERLAY_BOTTOM_RIGHT || corner == OVERLAY_BOTTOM_LEFT;
        static const float sizes[3] = {0.64f, 0.80f, 1.0f};
        ImGui::SetNextWindowPos(ImVec2(right ? io.DisplaySize.x - margin : margin, bottom ? io.DisplaySize.y - margin : margin),
                                ImGuiCond_Always, ImVec2(right ? 1 : 0, bottom ? 1 : 0));
        ImGui::SetNextWindowBgAlpha(advanced ? g_settings.overlay_opacity * 0.01f : 0.8f);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 1));  // (both: white on black, see-through by the opacity)
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1, 1, 1, 0.22f));
        if (advanced) {
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8 * scale, 3 * scale));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16 * scale, 12 * scale));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12 * scale);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1 * scale);
        }
        ImGui::Begin("##fps", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
        ImGui::PushFont(g_menu_font);  // (the menu's font: Roboto Medium)
        ImGui::SetWindowFontScale(advanced ? sizes[g_settings.overlay_size >= 0 && g_settings.overlay_size <= 2 ? g_settings.overlay_size : 1] : 1.0f);
        if (advanced) draw_performance();
        else ImGui::Text("%.0f fps", io.Framerate);
        ImGui::PopFont();
        ImGui::End();
        ImGui::PopStyleColor(3);
        if (advanced) ImGui::PopStyleVar(4);
    }

    if (!setup && !open && ct_sounds_on()) sound_log_overlay(scale);

    if (!setup) {  // a new release found at start: a note in the corner for a few seconds (the menu's Updates page has it)
        static double shown_at = -1;
        UpdStatus us;
        updater_status(&us);
        if (us.state == UPD_AVAILABLE && shown_at < 0) shown_at = now;
        if (shown_at >= 0 && now - shown_at < 12 && !open) {
            float margin = 16 * scale;
            ImGui::SetNextWindowPos(ImVec2(margin, io.DisplaySize.y - margin), ImGuiCond_Always, ImVec2(0, 1));
            ImGui::SetNextWindowBgAlpha(0.85f);
            ImGui::Begin("##update_note", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                                    ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
            ImGui::PushFont(g_menu_font);
            ImGui::Text(tr_fmt("Update %s available"), us.latest);
            ImGui::PushStyleColor(ImGuiCol_Text, kTextDimV);
            ImGui::TextUnformatted(tr("F1 > Updates to install it"));
            ImGui::PopStyleColor();
            ImGui::PopFont();
            ImGui::End();
        }
    }

    if (open) {
        // dim the game behind the menu - all but the live picture's window onto it (last frame's place)
        // The window's size changing (Display mode, a resize): last frame's place for the picture was laid out for the
        // old size - the game, drawn there this frame (device.c), showed through in the middle of the menu. For a few
        // frames after a change the menu is painted whole over it; the picture comes back at its new place.
        static ImVec2 last_size;
        static int settle;
        if (io.DisplaySize.x != last_size.x || io.DisplaySize.y != last_size.y) {
            if (last_size.x > 0) settle = 3;
            last_size = io.DisplaySize;
        }
        bool resized = settle > 0;
        if (settle > 0) settle--;
        bool hole = g_hole_prev_set = g_hole_set && !resized;
        memcpy(g_hole_prev, g_hole, sizeof g_hole);
        g_hole_set = false;
        const float *H = g_hole_prev;
        auto around = [&](ImDrawList *dl, ImVec2 a, ImVec2 z, ImU32 col, float rr) {  // (a rectangle less the hole)
            if (!hole) { dl->AddRectFilled(a, z, col, rr); return; }
            dl->AddRectFilled(a, ImVec2(z.x, H[1]), col, rr, ImDrawFlags_RoundCornersTop);
            dl->AddRectFilled(ImVec2(a.x, H[3]), z, col, rr, ImDrawFlags_RoundCornersBottom);
            dl->AddRectFilled(ImVec2(a.x, H[1]), ImVec2(H[0], H[3]), col);
            dl->AddRectFilled(ImVec2(H[2], H[1]), ImVec2(z.x, H[3]), col);
        };
        around(ImGui::GetBackgroundDrawList(), ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 130), 0);
        // a window in the middle with the game around it: about 68% x 80% of the picture; on small screens (a handheld
        // PC's 1280 x 800) nearly all of it, so the sidebar leaves the rows room (0.4.1)
        // (owner 2026-11-20: the whole screen, the game seen only in the live picture)
        float w = io.DisplaySize.x, h = io.DisplaySize.y;
        ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));  // (painted below, around the live picture)
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
        // (the content out to the screen's edges: a thin margin only - owner 2026-11-21; the mockup: 26 px above, 46 at
        // the sides, 22 below)
        float ou = 36 * scale / 13;  // (ov_unit before the menu's font is pushed: its 13 px)
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, g_ov ? ImVec2(46 * ou, 26 * ou) : ImVec2(14 * scale, 10 * scale));
        ImGui::Begin("##menu", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor();
        {
            ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
            // (square: the window fills the screen - rounded, the game showed in its corners; owner 2026-11-23)
            around(ImGui::GetWindowDrawList(), wp, ImVec2(wp.x + ws.x, wp.y + ws.y), theme_u32(kPanelV), 0);
        }
        ImFont *keep_big = g_font_big;  // (the window in the menu's font; header() uses g_font_big)
        g_font_big = g_menu_font_big;
        ImGui::PushFont(g_menu_font);
        if (g_ov) {  // (owner 2026-12-06: no OPTIONS title - the tabs at the top)
        } else {
        // header: the crescent and the name, a close X in the corner (B / Esc too), a hairline under them
            ImGui::PushFont(g_font_big);
            {
                float lh = ImGui::GetFontSize(), sz = lh * 1.35f;
                ImVec2 lp = ImGui::GetCursorScreenPos();
                // (the icon's pipe, centred on the line)
                theme_logo(ImGui::GetWindowDrawList(), ImVec2(lp.x, lp.y + lh * 0.5f - sz * 0.5f), sz, IM_COL32(59, 196, 90, 255), 0);  // (the icon's pipe green)
                ImGui::Dummy(ImVec2(sz, lh));
                ImGui::SameLine(0, lh * 0.4f);
                ImGui::TextUnformatted(RT_APP_NAME);
            }
            ImGui::PopFont();
            {

                ImGui::SameLine(0, 14 * scale);
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (ImGui::GetFontSize() * 0.45f));
                ImGui::TextDisabled("%s", APP_VERSION);
            }
            {
                float bx = 44 * scale;
                ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bx);
                ImVec2 p = ImGui::GetCursorScreenPos();
                ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
                bool close = ImGui::InvisibleButton("##close", ImVec2(bx, bx));
                ImGui::PopStyleColor();
                bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
                ImU32 col = theme_u32(kTextV, hot ? 1.0f : 0.85f);
                float m = bx * 0.3f, t = (hot ? 3.0f : 2.4f) * scale * 1.5f;
                ImDrawList *dl = ImGui::GetWindowDrawList();
                if (hot) dl->AddRect(p, ImVec2(p.x + bx, p.y + bx), kText, 4 * scale, 0, 2 * scale);  // (white outline)
                dl->AddLine(ImVec2(p.x + m, p.y + m), ImVec2(p.x + bx - m, p.y + bx - m), col, t);
                dl->AddLine(ImVec2(p.x + bx - m, p.y + m), ImVec2(p.x + m, p.y + bx - m), col, t);
                if (close) set_open(false);
            }
            ImGui::Separator();
        }

        if (g_cal_pending) {  // (HDR just turned on: the calibration once the window is HDR10 - a few frames)
            if (vk_hdr_state() == 2) g_cal_pending = false, hdr_cal_start();
            else if (--g_cal_wait <= 0) g_cal_pending = false;
        }
        // CTOAD_HDR_CAL_TEST=<step 1-4> (tests, headless: no HDR10 there): the calibration at that step in SDR, its
        // layout only
        static const char *cal_test = getenv("CTOAD_HDR_CAL_TEST");
        static bool cal_tested;
        if (cal_test && !cal_tested) cal_tested = true, hdr_cal_start(), g_cal = std::max(0, std::min(3, atoi(cal_test) - 1));
        if (g_cal >= 0 && !cal_test && (!g_ov || vk_hdr_state() != 2 || !ct_hdr_offered())) hdr_cal_end(false);  // (HDR off under it: nothing to calibrate)
        if (g_cal >= 0) {
            hdr_cal_draw(scale);
        } else {
        bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();
        float hint_h = hint_bar_height(scale);
        ImGui::BeginChild("##body", ImVec2(0, -hint_h), ImGuiChildFlags_None, ImGuiWindowFlags_NavFlattened);
        tabs_body(scale, NULL);
        ImGui::EndChild();
        if (g_ov) ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetStyle().ItemSpacing.y);  // (the footer right under it)
        hint_bar(scale, true);
            restore_dialog_ingame(scale);
        // B / Esc (not the one that ends typing: typing is from the frame before, so it's still true the frame a field
        // lets go): in a page, back to the sidebar; on the sidebar (or with the mouse), the menu closes
        if (!any_popup && !opt_dropdown_recent() && !typing && !ui_text_busy() && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))) {
            if (!g_sidebar_was && ImGui::GetCurrentContext()->NavCursorVisible) g_focus_tab = -100, g_focus_frames = 0;
            else set_open(false);
        }
        }
        ImGui::PopFont();
        g_font_big = keep_big;
        ImGui::End();
        osk_draw(g_font_big, scale);  // (a text field activated with the controller)
    }

    if (kbd) keyboard_draw(io, scale);
    if (note && !open) notice_draw(io, scale);  // (the menu opened over it: the notice waits behind it)
    if (pick && !open) pick_draw(io, scale);
    if (ctl && !open) two_draw(io, scale);
    ImGui::Render();
    g_text_busy = open && ui_text_busy();
#ifdef __APPLE__
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), cb, enc);
    [enc endEncoding];
#else
    {   // inside the window image's rendering. The zoom: the menu, the black veil and the picture, then the foreground layer
        ImDrawData *dd = ImGui::GetDrawData();
        ImDrawList *fgl = ImGui::GetForegroundDrawList();
        if (zoom < 0) {
            ImGui_ImplVulkan_RenderDrawData(dd, (VkCommandBuffer)cmd);
        } else {
            int fi = -1;
            for (int i = 0; i < dd->CmdLists.Size; i++) if (dd->CmdLists[i] == fgl) fi = i;
            ImDrawData back = *dd;
            if (fi >= 0) {
                back.CmdLists.erase(back.CmdLists.Data + fi);
                back.CmdListsCount = back.CmdLists.Size;
                back.TotalVtxCount -= fgl->VtxBuffer.Size, back.TotalIdxCount -= fgl->IdxBuffer.Size;
            }
            ImGui_ImplVulkan_RenderDrawData(&back, (VkCommandBuffer)cmd);
            float full[4];
            vk_picture_place(full);
            if (zoom >= 0 && open && g_hole_set && full[2] > 0 && full[3] > 0) {
                // the zoom: black over the menu, less as the picture comes into the menu, then the picture between its
                // place in the window and its place in the menu
                static ImDrawList *veil;
                if (!veil) veil = IM_NEW(ImDrawList)(ImGui::GetDrawListSharedData());
                veil->_ResetForNewFrame();
                veil->PushTextureID(io.Fonts->TexID);
                veil->PushClipRect(ImVec2(0, 0), io.DisplaySize);
                veil->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, (int)(255 * (1 - zoom))));
                veil->PopClipRect();
                ImDrawData vd = *dd;
                vd.CmdLists.resize(0);
                vd.CmdLists.push_back(veil);
                vd.CmdListsCount = 1, vd.TotalVtxCount = veil->VtxBuffer.Size, vd.TotalIdxCount = veil->IdxBuffer.Size;
                ImGui_ImplVulkan_RenderDrawData(&vd, (VkCommandBuffer)cmd);
                ImVec2 fb = io.DisplayFramebufferScale;
                float sx = fb.x > 0 ? fb.x : 1, sy = fb.y > 0 ? fb.y : 1;
                float hx = g_hole[0] * sx, hy = g_hole[1] * sy, hw = (g_hole[2] - g_hole[0]) * sx, hh = (g_hole[3] - g_hole[1]) * sy;
                vk_menu_picture(full[0] + (hx - full[0]) * zoom, full[1] + (hy - full[1]) * zoom,
                                full[2] + (hw - full[2]) * zoom, full[3] + (hh - full[3]) * zoom);
            }
            if (fi >= 0) {
                ImDrawData front = *dd;
                front.CmdLists.resize(0);
                front.CmdLists.push_back(fgl);
                front.CmdListsCount = 1, front.TotalVtxCount = fgl->VtxBuffer.Size, front.TotalIdxCount = fgl->IdxBuffer.Size;
                ImGui_ImplVulkan_RenderDrawData(&front, (VkCommandBuffer)cmd);
            }
        }
    }
#endif
    g_drawn = true;
    if (close_after) set_open_now(false);
}
