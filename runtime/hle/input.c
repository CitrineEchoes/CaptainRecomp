// Controller input: SDL keyboard/gamepad -> nn::hid Npad state.
//
// Both go through the player's bindings (runtime/hle/bindings.c, defaults there: keyboard WASD left stick, arrows
// d-pad, K/J/L/I = A/B/X/Y, Q/E = L/R, 1/3 = ZL/ZR, Enter / Backspace = Plus / Minus, numpad 8/4/5/6 right stick;
// controller by position, Switch A = east).
#include <SDL3/SDL.h>
#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../hle.h"
#include "../nvn/nvn.h"
#include "../nvn/renderer.h"
#include "../settings.h"
#include "../input_bind.h"
#include "../input_players.h"
#include "../input_family.h"
#include "../kernel.h"
#include "../nvn/kbprompts.h"
#include "motion_gate.h"
#include "dsu.h"
#include "../switch2.h"
#include "../xinput_fallback.h"

enum {
    BTN_A = 0, BTN_B, BTN_X, BTN_Y, BTN_LSTICK, BTN_RSTICK, BTN_L, BTN_R, BTN_ZL, BTN_ZR, BTN_PLUS, BTN_MINUS,
    BTN_LEFT, BTN_UP, BTN_RIGHT, BTN_DOWN
};

_Static_assert(BTN_DOWN == BIND_DOWN && BTN_ZL == BIND_ZL, "bindings follow the button bits");

static _Atomic uint64_t key_buttons, pad_buttons;
static _Atomic int32_t key_lx, key_ly, key_rx, key_ry, pad_lx, pad_ly, pad_rx, pad_ry;
static uint8_t keys_down[BIND_KEY_CODE_COUNT];  // (keys, then the mouse buttons: input_bind.h)
static _Atomic bool shake_pad_down;  // (the shake button: event thread -> hid_sixaxis_states)
static _Atomic bool shot_pad_pressed, shot_key_pressed;  // (the screenshot's button / key pressed: -> fill_state)
static SDL_Gamepad *pad;
static SDL_JoystickID motion_src_id;  // the controller whose sensors feed the game's motion (pad's, or the DSU server's)
static atomic_uint primary_id;
static uint32_t style_events[8]; // readable guest handles, checked again when signaling
uint32_t input_primary_id(void) { return atomic_load(&primary_id); }
void input_p2_style_changed(void) {
    pthread_mutex_lock(&g_klock);
    for (unsigned i = 0; i < sizeof style_events / sizeof *style_events; i++) {
        KObject *event = handle_get(style_events[i]);
        if (event && event->type == KOBJ_EVENT) kernel_signal(event);
    }
    pthread_mutex_unlock(&g_klock);
}
static _Atomic int64_t sampling;

// Host keys / buttons held by a test script (CTOAD_HOST_INPUT, input_frame): they go through the bindings
static uint8_t test_keys[BIND_KEY_CODE_COUNT];
static _Atomic uint32_t test_pad;
static _Atomic int32_t test_lx, test_ly;  // (a resting stick's drift: "lstick" in CTOAD_HOST_INPUT)
static bool host_test;  // (then a real controller is left out: the player's own pad must not spoil the test)

static int held_key(int sc) { return sc > 0 && sc < BIND_KEY_CODE_COUNT && (keys_down[sc] || test_keys[sc]); }
static _Atomic uint64_t wheel_release_ns[2];  // a wheel turn is a press this long (BIND_WHEEL_UP / _DOWN)
#define WHEEL_PRESS_NS 80000000ull


static uint64_t menu_mouse_bits(void);  // (the mouse in the game's menus: below)
static void ct_wheel_notch(int down);    // (Captain Toad: the wheel zooms, below)
static bool menu_mouse_owns(int sc);    // a mouse button held as a menu button (its own binding then sleeps)
static int bound_key(int sc) { return held_key(sc) && !menu_mouse_owns(sc); }
// (a key given to an extra action - shake, spin throw, screenshot - doesn't also press the game input it is bound to)
static int game_key(int sc) { return bound_key(sc) && !bind_action_owns_key(sc); }

// Through the bindings (runtime/hle/bindings.c: g_bind_key), read on every key event, so a rebind applies at once.
static void recompute_keyboard(void) {
    uint64_t b = menu_mouse_bits();
    for (int i = 0; i < BIND_PAD_COUNT; i++)
        if (game_key(g_bind_key[i])) b |= 1ull << i;
    atomic_store(&key_buttons, b);
    key_lx = (game_key(g_bind_key[BIND_LS_RIGHT]) - game_key(g_bind_key[BIND_LS_LEFT])) * 32767;
    key_ly = (game_key(g_bind_key[BIND_LS_UP]) - game_key(g_bind_key[BIND_LS_DOWN])) * 32767;
    key_rx = (game_key(g_bind_key[BIND_RS_RIGHT]) - game_key(g_bind_key[BIND_RS_LEFT])) * 32767;
    key_ry = (game_key(g_bind_key[BIND_RS_UP]) - game_key(g_bind_key[BIND_RS_DOWN])) * 32767;
    // the screenshot's key: its press (taken by fill_state)
    static bool shot_was;
    bool shot = bound_key(g_settings.shot_key);
    if (shot && !shot_was) atomic_store(&shot_key_pressed, true);
    shot_was = shot;
}

// The Controls tab's stick deadzone and range (percent, each stick: input_bind.h stick_shape). The SDL gamepad is read
// directly, so a deadzone set elsewhere (Steam Input's) doesn't apply.
void stick_shape(float *x, float *y, bool right) {
    float dz = (right ? g_settings.stick_deadzone_r : g_settings.stick_deadzone_l) / 100.0f;
    float range = (right ? g_settings.stick_range_r : g_settings.stick_range_l) / 100.0f;
    float r = sqrtf(*x * *x + *y * *y);
    if (r <= dz || r <= 0) { *x = *y = 0; return; }
    float m = fminf((r - dz) / (1 - dz), 1) * range;  // (the new length)
    float k = (m > 1 ? 1 : m) / r;  // (a full tilt at most: the game's sticks go no further)
    *x *= k, *y *= k;
}
// (the Controls tab) what the game gets from a controller stick now, -1..1 (0 without a controller)
void input_stick_now(int right, float *x, float *y) {
    *x = (right ? pad_rx : pad_lx) / 32767.0f, *y = (right ? pad_ry : pad_ly) / 32767.0f;
}
static void deadzone(int32_t *x, int32_t *y, bool right) {
    float fx = *x / 32767.0f, fy = *y / 32767.0f;
    stick_shape(&fx, &fy, right);
    *x = (int32_t)lroundf(fx * 32767), *y = (int32_t)lroundf(fy * 32767);
}
// The right stick's lone drops to the centre bridged: a handheld's touchpad as Steam's virtual right stick (Legion Go 2,
// Steam Input on or off) mixes values near the centre into a moving finger (23 0 23 23 0 ... as read, 2-6 a second) and
// the camera jumped. A drop to the centre keeps the last value until it has lasted RSTICK_BRIDGE_NS; a real stick goes
// back through small values, so what it keeps then is small. CTOAD_RSTICK_BRIDGE=0: off.
#define RSTICK_BRIDGE_NS 30000000ull
static _Atomic int32_t rstick_kept_x, rstick_kept_y;  // the last value off the centre
static _Atomic uint64_t rstick_centre_ns;            // when it went to the centre (0: it isn't there)
static void rstick_note(int32_t x, int32_t y) {  // (recompute_pad: the right stick's value after the dead zone)
    static int on = -1;
    if (on < 0) { const char *e = getenv("CTOAD_RSTICK_BRIDGE"); on = !e || atoi(e) != 0; }
    if (x || y) { atomic_store(&rstick_kept_x, x), atomic_store(&rstick_kept_y, y), atomic_store(&rstick_centre_ns, 0); return; }
    if (on && !atomic_load(&rstick_centre_ns) && (atomic_load(&rstick_kept_x) || atomic_load(&rstick_kept_y)))
        atomic_store(&rstick_centre_ns, plat_now_ns());
    else if (!on) atomic_store(&rstick_kept_x, 0), atomic_store(&rstick_kept_y, 0);
}
static void rstick_bridge(int32_t *x, int32_t *y) {  // (where the right stick is read)
    if (*x || *y) return;
    uint64_t since = atomic_load(&rstick_centre_ns);
    if (!since) return;
    if (plat_now_ns() - since >= RSTICK_BRIDGE_NS) {
        atomic_store(&rstick_kept_x, 0), atomic_store(&rstick_kept_y, 0), atomic_store(&rstick_centre_ns, 0);
        return;
    }
    *x = atomic_load(&rstick_kept_x), *y = atomic_load(&rstick_kept_y);
}

// Captain Toad: the touchpad touches at the gyro cursor (ZR) - pressed in, or tapped - unless its button is bound
static _Atomic bool touchpad_clicked;          // the touchpad was pressed in during the current touch
static _Atomic uint64_t touchpad_tap_until;    // a tap's ZR press lasts until then (plat_now_ns)
#define TOUCHPAD_TAP_NS 200000000ull           // a touch shorter than this ...
#define TOUCHPAD_TAP_MOVE 0.03f                // ... that moved less than this (of the touchpad's width / height) is a tap
#define TOUCHPAD_TAP_PRESS_NS 80000000ull      // its press (as long as a wheel turn's)
int input_ct_aim(void);
static bool touchpad_touches(void) {
    // (not with the right stick aiming: owner 2026-12-07 - R2 / ZR touches then; the gyro or the touchpad: it does)
    if (!game_is_captain_toad() || bind_action_owns_pad(SDL_GAMEPAD_BUTTON_TOUCHPAD) || input_ct_aim() == 1) return false;
    for (int i = 0; i < BIND_PAD_COUNT; i++) if (g_bind_pad[i] == SDL_GAMEPAD_BUTTON_TOUCHPAD) return false;
    return true;
}
static uint64_t touchpad_tap_buttons(void) {
    uint64_t until = atomic_load(&touchpad_tap_until);
    return until && plat_now_ns() < until ? 1ull << BIND_ZR : 0;
}

// Captain Toad, the cursor aimed with the right stick (input_ct_aim: chosen in Accessibility, or a controller without
// what was chosen - an Xbox controller, Motion controls off): holding ZL lets the right stick move it (not the camera,
// meanwhile); ZR touches, as in the game (owner 2026-12-07: aim with L2, touch with R2, as a shooter - it was ZR held +
// the right stick's click to touch). The cursor stays shown, where it was left (input_ct_cursor_aimable). ZL doesn't
// reach the game then: the left stick's click is its ZL instead ("line the camera up behind Toad"; owner: L3 - a short
// tap of ZL was tried first). captain_toad.c moves the cursor (ct_drc_diff_angle: input_ct_stick_cursor).
static _Atomic bool stick_cursor_on;           // ZL held in that mode
static _Atomic int32_t stick_cursor_x, stick_cursor_y;  // the right stick then (up positive)
bool input_ct_gyro(void);
// Player 1's way to aim the cursor (owner 2026-12-07: one at a time, Accessibility > "Move the cursor with"): 0 the
// gyro, 1 the right stick with ZL held, 2 the touchpad - the right stick when the controller lacks the one chosen. The
// others don't move it then (captain_toad.c ct_drc_diff_angle); pressing / tapping the touchpad touches, but not with
// the stick (touchpad_touches).
int input_ct_aim(void) {
    int a = g_settings.cursor_aim;
    if (a == 0 && !input_ct_gyro()) a = 1;
    if (a == 2 && !(pad && SDL_GetNumGamepadTouchpads(pad) > 0)) a = 1;
    return a;
}
// R2's adaptive trigger answers what player 1's / 2's cursor touches (renhdrum.c, on a DualSense): with Accessibility's
// "Adaptive triggers" on, and the cursor moved by the gyro or the right stick - not the touchpad, nor the keyboard and
// mouse used last (owner 2026-12-09). Player 2: its gyro or its stick cursor (input_p2_aim).
bool input_ct_triggers(int player) {
    extern bool input_p2_gyro(void), input_kbm_last(void);
    if (!g_settings.adaptive_triggers) return false;
    extern int input_p2_aim(void);
    return player ? input_p2_aim() == 0 || input_p2_aim() == 1 : !input_kbm_last() && input_ct_aim() != 2;
}
// CTOAD_CT_STICK_CURSOR=0: never (ZL and L3 the game's own again).
static bool stick_cursor_mode(void) {
    static int force = -2;
    if (force == -2) { const char *e = getenv("CTOAD_CT_STICK_CURSOR"); force = e ? atoi(e) != 0 : -1; }
    return game_is_captain_toad() && pad && !host_test && force != 0 && input_ct_aim() == 1;
}

// Controller buttons (and the triggers as buttons) -> Switch buttons through g_bind_pad; the sticks stay the sticks.
static _Atomic uint64_t pad_back, pad_start;  // (pad_buttons' bits from Back / Start alone)
// pad_buttons for the game, Back and Start held back for the menu's shortcut (runtime/ui/menu.mm)
static uint64_t game_pad_buttons(void) {
    extern uint64_t menu_middle_buttons(int player, uint64_t b, uint64_t back, uint64_t start);
    return host_test || test_pad ? pad_buttons : menu_middle_buttons(0, pad_buttons, pad_back, pad_start);
}
static void recompute_pad(void) {
    uint32_t host = test_pad;
    if (pad && !host_test) {
        for (int i = 0; i < SDL_GAMEPAD_BUTTON_COUNT; i++)
            if (SDL_GetGamepadButton(pad, (SDL_GamepadButton)i)) host |= 1u << i;
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000) host |= 1u << PADB_LTRIGGER;
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000) host |= 1u << PADB_RTRIGGER;
    }
    uint64_t b = 0;
    for (int i = 0; i < BIND_PAD_COUNT; i++)
        if (g_bind_pad[i] >= 0 && g_bind_pad[i] < PADB_HOST_COUNT && (host >> g_bind_pad[i] & 1) &&
            !bind_action_owns_pad(g_bind_pad[i])) b |= 1ull << i;  // (an extra action's button isn't a game button)
    uint64_t middle[2] = {0, 0};  // (pressed or not: a short press reaches the game after it was let go)
    for (int i = 0; i < BIND_PAD_COUNT; i++)
        if (!bind_action_owns_pad(g_bind_pad[i]))
            middle[0] |= (uint64_t)(g_bind_pad[i] == SDL_GAMEPAD_BUTTON_BACK) << i,
            middle[1] |= (uint64_t)(g_bind_pad[i] == SDL_GAMEPAD_BUTTON_START) << i;
    atomic_store(&pad_back, middle[0]), atomic_store(&pad_start, middle[1]);
    // (Captain Toad: pressing the touchpad in touches at the gyro cursor - ZR, the game's touch in the TV mode - unless
    // the touchpad button is bound to something)
    if (host >> SDL_GAMEPAD_BUTTON_TOUCHPAD & 1) {
        atomic_store(&touchpad_clicked, true);  // (this touch was a click: its lift is no tap too)
        if (touchpad_touches()) b |= 1ull << BIND_ZR;
    }
    bool sc = false;
    if (stick_cursor_mode()) {  // (ZL: the cursor shown and aimed; the left stick's click: the game's ZL)
        bool l3 = b >> BIND_LSTICK & 1;
        sc = b >> BIND_ZL & 1;
        b &= ~(1ull << BIND_ZL | 1ull << BIND_LSTICK);
        if (l3) b |= 1ull << BIND_ZL;
    }
    atomic_store(&stick_cursor_on, sc);
    atomic_store(&pad_buttons, b);
    if (!pad || host_test) { pad_lx = test_lx, pad_ly = test_ly, pad_rx = pad_ry = 0; return; }
    int32_t x = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX), y = -SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY);
    deadzone(&x, &y, false);
    pad_lx = x, pad_ly = y;
    x = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX), y = -SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY);
    deadzone(&x, &y, true);
    rstick_note(x, y);
    stick_cursor_x = x, stick_cursor_y = y;
    if (sc) x = y = 0;  // (the stick moves the cursor, not the camera)
    pad_rx = x, pad_ry = y;
}
// The stick cursor's movement since the last call (dx, dy: fractions of the screen's width / height, up positive),
// false when it isn't in use. A full tilt crosses the screen in about a second; the tilt is squared, for small moves.
bool input_ct_stick_cursor(float *dx, float *dy) {
    static uint64_t last;
    uint64_t now = plat_now_ns();
    float dt = last ? fminf(0.05f, (now - last) / 1e9f) : 0;
    last = now;
    *dx = *dy = 0;
    if (!atomic_load(&stick_cursor_on)) return false;
    int32_t sx = atomic_load(&stick_cursor_x), sy = atomic_load(&stick_cursor_y);
    rstick_bridge(&sx, &sy);
    float x = sx / 32767.0f, y = sy / 32767.0f, m = hypotf(x, y);
    const float speed = 0.9f;  // (screen widths a second)
    *dx = x * m * speed * dt, *dy = y * m * speed * dt * (16.0f / 9.0f);  // (as fast up and down, in pixels)
    return true;
}

// Mouse camera: while the game has the window and no
// menu is up, the pointer is held in the window (SDL relative mode, input_mouse_window) and its movement turns the
// camera: the speed of the movement, sampled every ~12 ms (the game reads it several times a frame), is a stick's
// tilt. MOUSE_FULL counts a second make a full tilt at 100% sensitivity; any movement tilts at least MOUSE_MIN, past
// the camera's own threshold, so a slow movement still turns it.
// It is the right stick, up to full tilt.
// CTOAD_MOUSE_FULL / CTOAD_MOUSE_MIN (0..0.9) / CTOAD_MOUSE_OVER (1..40) override them (tuning).
#define MOUSE_FULL 400.0f
#define MOUSE_MIN 0.25f
#define MOUSE_OVER 10.0f
// (Captain Toad: its camera doesn't read a stick of ours. A level being played - runtime/hle/captain_toad.c - says the
// mouse is in play instead; until its camera takes the mouse directly, the mouse is the right stick, which wakes it.)
static _Atomic uint64_t g_playing_ns;
void input_game_playing(void) { atomic_store(&g_playing_ns, plat_now_ns()); }
static _Atomic int32_t mouse_acc_x, mouse_acc_y;  // movement since the last sample, in 1/16 counts
static _Atomic bool mouse_held;                   // the pointer is held: its movement goes to the camera
static void mouse_add(float dx, float dy) {
    atomic_fetch_add(&mouse_acc_x, (int32_t)lroundf(dx * 16));
    atomic_fetch_add(&mouse_acc_y, (int32_t)lroundf(dy * 16));
}
static void mouse_forget(void) { atomic_store(&mouse_acc_x, 0), atomic_store(&mouse_acc_y, 0); }

// The mouse in the game's own menus (#64; Controls > "Mouse in menus", `mouse_menus` in powermoon.ini): while the
// game's camera isn't reading its stick - the title and file select, the pause menu, shops, dialogue, but not while
// the game is being played - the mouse buttons act as the menu's buttons: left click A (confirm), right click and the Back
// button B (back), and each wheel notch the wheel hasn't been bound to one D-pad step up or down. The buttons do so
// even when they are bound for play (#90: Mouse Left bound to Y left the menus without a click); while one is held as
// a menu button its binding gives nothing, so the menu doesn't also see Y. On the map (A does nothing there) a bound
// left click keeps its binding: Y opens the map's lists; right click stays B there (it closes the lists and the map).
// Whether a press is a menu
// press is decided when it starts, so a click begun in a menu ends as it began; a click that focuses the window is
// not a press. CTOAD_LOG_MOUSE=1 logs the switches between menu and play.
#define MENU_MOUSE_CAMERA_NS 250000000ull  // the camera this long silent: not playing (it reads its stick every update)
#define MENU_WHEEL_HOLD_NS 50000000ull     // a wheel step: the D-pad this long held, then as long released
static const struct { int code, bit; } k_menu_mouse[] = {
    {BIND_MOUSE_LEFT, BIND_A}, {BIND_MOUSE_RIGHT, BIND_B}, {BIND_MOUSE_X1, BIND_B}};
static uint8_t menu_mouse_latch[3];          // the button each mouse button gives while held: bit + 1, 0xff none, 0 up
static _Atomic uint64_t menu_wheel_bit;      // the D-pad bit a wheel step holds now
static _Atomic int menu_wheel_steps[2];      // wheel notches waiting: up, down
static _Atomic uint64_t window_focus_ns;     // when the window last came to the front
static bool mouse_code_bound(int code) {
    for (int i = 0; i < BIND_KEY_COUNT; i++)
        if (g_bind_key[i] == code) return true;
    return bind_action_owns_key(code);
}
static bool in_game_menu(void) {
    extern bool menu_input_captured(void);
    if (!g_settings.mouse_menus || menu_input_captured()) return false;
    return plat_now_ns() - atomic_load(&g_playing_ns) > MENU_MOUSE_CAMERA_NS;
}
// Captain Toad with the mouse camera on: the left button touches the touch screen at the pointer (input_ct_touch) and
// dragging with the right button turns the camera (input_mouse_window); the pointer is shown while playing.
static bool ct_touch_mode(void) { return game_is_captain_toad(); }
// Captain Toad in first person (the minecart: captain_toad.c subjective_update marks each update of that camera): the
// mouse is held without a button and turns the view, as in a shooter (input_mouse_window); its cursor is at the middle
// of the picture, where the view looks (input_ct_mouse_cursor), and the left button is ZR - the game's touch at that
// cursor, which throws the turnips (the touch screen doesn't: a touch there threw nothing) - not a touch.
extern _Atomic uint64_t g_ct_first_person_ns;  // (captain_toad.c)
static bool ct_first_person(void) {
    return ct_touch_mode() && plat_now_ns() - atomic_load(&g_ct_first_person_ns) < 200000000ull;
}
static bool ct_mouse_aims_first_person(void) { return atomic_load(&mouse_held) && ct_first_person(); }
// The left button throws a turnip (ZR) rather than touching: in first person, where the mouse turns the view, and on a
// minecart aimed with the cursor (captain_toad.c ct_truck_cursor_riding), where the throw goes to the cursor. The mouse
// player 2's, in play always: ZR is player 2's touch at its cursor; the touch screen has no player. And player 1's with
// two players: the game plays two as on a TV, each with their cursor and ZR - the touch screen hid player 1's cursor and
// a valve could not be turned with it (owner 2026-12-13, the valve's tutorial).
static bool ct_click_throws(void) {
    extern bool ct_two_players(void);
    if ((input_p2_kbm() || (input_p2_id() && ct_two_players())) && game_is_captain_toad() &&
        plat_now_ns() - atomic_load(&g_playing_ns) < 250000000ull)
        return true;
    extern bool ct_truck_cursor_riding(void);
    return ct_mouse_aims_first_person() || (game_is_captain_toad() && ct_truck_cursor_riding());
}
// The assist mode (the game's shared play: player 1 the character, player 2 the cursor), the mouse player 1's: the left
// button does nothing - no cursor to touch with; as ZR it pulled turnips, the Joy-Con's ▶ (joycon_sideways), which A
// already does (owner 2026-12-14). Not a touch either (ct_click_throws stays true for it).
static bool ct_click_idle(void) {
    extern bool ct_shared_play(void);
    return game_is_captain_toad() && !input_p2_kbm() && ct_shared_play();
}
// Captain Toad's zoom with the wheel (owner 2026-12-05: smooth, at once, like zooming a document - not the game's
// three steps on X): while playing - the wheel not bound to anything, not in a menu - its turns (notches, or a part of
// one from a touchpad's scroll; up +) add up here and the level camera's update (captain_toad.c brigade_update) takes
// them.
static _Atomic int ct_wheel_milli;  // (notches x 1000)
static _Atomic uint64_t ct_wheel_ns;
static void ct_wheel_turn(float notches) {
    int up = notches > 0;
    if (!ct_touch_mode() || mouse_code_bound(up ? BIND_WHEEL_UP : BIND_WHEEL_DOWN) || in_game_menu()) return;
    atomic_fetch_add(&ct_wheel_milli, (int)lrintf(notches * 1000));
    atomic_store(&ct_wheel_ns, plat_now_ns());
}
static void ct_wheel_notch(int down) { ct_wheel_turn(down ? -1.0f : 1.0f); }
// The touchpad's two-finger scroll (touchpad_event), as wheel notches: while playing, not in the overlay menu
static void ct_scroll_turn(float notches) {
    extern bool menu_input_captured(void);
    if (!game_is_captain_toad() || menu_input_captured() || !notches) return;
    atomic_fetch_add(&ct_wheel_milli, (int)lrintf(notches * 1000));
    atomic_store(&ct_wheel_ns, plat_now_ns());
}
// The wheel's turn since the last call, in notches (0 when older than 0.3 s: turned outside the level's camera)
float input_ct_wheel_take(void) {
    int m = atomic_exchange(&ct_wheel_milli, 0);
    return m && plat_now_ns() - atomic_load(&ct_wheel_ns) < 300000000ull ? m / 1000.0f : 0;
}
// The game's button the mouse adds: the left button where it throws (ZR)
static uint64_t ct_mouse_buttons(void) {
    uint64_t b = 0;
    if (ct_click_throws() && !ct_click_idle() && held_key(BIND_MOUSE_LEFT) && !mouse_code_bound(BIND_MOUSE_LEFT)) b |= 1ull << BIND_ZR;
    return b;
}
// Player 1's buttons (its controller, and the keyboard and mouse while they aren't player 2's)
static uint64_t player1_buttons(void) {
    return game_pad_buttons() | touchpad_tap_buttons() | (input_p2_kbm() ? 0 : key_buttons | ct_mouse_buttons());
}
// The pointer (prototype; the pointer hooks): in a menu the pointer is free and shown, and its place in
// the game's layout coordinates (1280 x 720, the origin in the middle, y up - the space the game's layouts use) is
// kept for the menus that know where their items are (the pointer hooks).
static _Atomic double pic[6];                 // the picture in the window's pixels: x, y, w, h; the drawable's w, h
static _Atomic float pointer_lx, pointer_ly;  // the pointer in layout coordinates
static _Atomic uint64_t pointer_moved_ns;     // when it last moved (inside the picture)
static _Atomic uint64_t pointer_in_picture_ns;  // (the same, for the touch screen: input_ct_touch)
static _Atomic bool pointer_outside;          // the pointer's last move left the picture
void input_set_picture(double vx, double vy, double vw, double vh, double dw, double dh) {
    atomic_store(&pic[0], vx), atomic_store(&pic[1], vy), atomic_store(&pic[2], vw), atomic_store(&pic[3], vh);
    atomic_store(&pic[4], dw), atomic_store(&pic[5], dh);
}
static void pointer_motion(SDL_Window *w, float x, float y) {
    int ww = 0, wh = 0, pw = 0, ph = 0;
    if (!w || !SDL_GetWindowSize(w, &ww, &wh) || !SDL_GetWindowSizeInPixels(w, &pw, &ph) || ww <= 0 || wh <= 0) return;
    double px = x * pw / ww, py = y * ph / wh, vw = atomic_load(&pic[2]), vh = atomic_load(&pic[3]);
    if (vw <= 0 || vh <= 0) return;
    double u = (px - atomic_load(&pic[0])) / vw, v = (py - atomic_load(&pic[1])) / vh;
    atomic_store(&pointer_outside, u < 0 || u > 1 || v < 0 || v > 1);
    if (u < 0 || u > 1 || v < 0 || v > 1) return;
    atomic_store(&pointer_lx, (float)(u * 1280 - 640));
    atomic_store(&pointer_ly, (float)(360 - v * 720));
    atomic_store(&pointer_moved_ns, plat_now_ns());
    atomic_store(&pointer_in_picture_ns, plat_now_ns());
}
// Where the pointer is in the game's layout space, if it moved lately in a menu (a still pointer doesn't take the
// selection back from the keys / controller)
bool input_pointer_layout(float *x, float *y) {
    if (!in_game_menu() || plat_now_ns() - atomic_load(&pointer_moved_ns) > 400000000ull) return false;
    *x = atomic_load(&pointer_lx), *y = atomic_load(&pointer_ly);
    return true;
}
// Which device was used last for pointing: a controller (or the keyboard) press hides the game menus' pointer until the
// mouse moves, clicks or scrolls again. Hidden at the start (it shows on the first mouse use). The settings menu (F1)
// draws its own pointer regardless (runtime/ui/menu.mm).
static _Atomic bool pointer_pad_last = true;
static _Atomic uint64_t pointer_mode_ns;  // when the pointer was last held / freed (the warp back isn't a mouse use)
static _Atomic uint64_t pointer_used_ns;  // the mouse's last move / click / wheel (#109: idle, the pointer hides)
static void pointer_note_device(bool is_pad) {
    if (!is_pad) atomic_store(&pointer_used_ns, plat_now_ns());
    if (atomic_load(&pointer_pad_last) == is_pad) return;
    atomic_store(&pointer_pad_last, is_pad);
    static int lm = -1;
    if (lm < 0) lm = getenv("CTOAD_LOG_MOUSE") != NULL;
    if (lm) LOG("[input] menu pointer: %s\n", is_pad ? "hidden (controller / keys)" : "shown (mouse)");
}
// The system pointer shown over the game (runtime/ui/menu.mm): in its menus, where the pointer isn't held, and only
// while the mouse is the device in use - moved, clicked or scrolled in the last 3 s. (#109: the game doesn't ask for
// the camera in a cutscene either, which counts as a menu; the pointer showed over cutscenes.)
// Captain Toad: not while a level is played - the game's own cursor is under the mouse there and the pointer showed
// over it (owner 2026-12-11); in its menus (no cursor of the game's) it shows, also with "Mouse in menus" off.
#define POINTER_IDLE_NS 3000000000ull
bool input_pointer_visible(void) {
    bool playing = plat_now_ns() - atomic_load(&g_playing_ns) <= MENU_MOUSE_CAMERA_NS;
    bool v = !atomic_load(&mouse_held) && !atomic_load(&pointer_pad_last) &&
             (in_game_menu() || (ct_touch_mode() && !playing)) &&
             plat_now_ns() - atomic_load(&pointer_used_ns) < POINTER_IDLE_NS;
    static int lm = -1, was = -1;
    if (lm < 0) lm = getenv("CTOAD_LOG_MOUSE") != NULL;
    if (lm && v != was) LOG("[input] game menu pointer %s\n", v ? "visible" : "hidden"), was = v;
    return v;
}
// Captain Toad's gyro cursor (the pointer of the TV mode: the controller's motion aims it, ZR shows it) with the keyboard
// and mouse: where the mouse pointer is, in the picture (u right, v down, 0..1), while the keyboard / mouse is the device
// used last (a key, a click, the wheel or a real move; a controller's button or stick hands it back to the gyro) and the
// pointer has been in the picture. runtime/hle/captain_toad.c puts the game's cursor there.
static _Atomic bool kbm_last;
// (player 1's: with the keyboard and mouse player 2's, player 1 has its controller only)
bool input_kbm_last(void) { return atomic_load(&kbm_last) && !input_p2_kbm(); }
// The last click or drag a handheld's touch screen's (note_pointer): player 1 is on the handheld then, its controller
// and screen - for the player 2's device to come, the keyboard and mouse stay free (hle/input_players.c). Each touch on
// the Legion Go 2 made it the controller, each stick move the keyboard again: all the icons drawn anew, 100-200 ms
// a time (owner 2026-12-17)
static _Atomic bool touch_last;
bool input_touch_last(void) { return atomic_load(&touch_last); }
// player: whose cursor asks (0, 1) - the one's who has the keyboard and mouse
// The left button held as ZR, the mouse's player's (ct_click_throws): what grabs a valve with two players
bool input_ct_mouse_zr_held(int player) {
    return held_key(BIND_MOUSE_LEFT) && !mouse_code_bound(BIND_MOUSE_LEFT) && ct_click_throws() && !ct_click_idle() &&
           (player ? input_p2_kbm() : !input_p2_kbm());
}
bool input_ct_mouse_cursor(int player, float *u, float *v) {
    if (!ct_touch_mode() || !(player ? input_p2_kbm() : input_kbm_last())) return false;
    if (ct_mouse_aims_first_person()) { *u = *v = 0.5f; return true; }  // (first person: the middle)
    if (!atomic_load(&pointer_in_picture_ns)) return false;
    *u = (atomic_load(&pointer_lx) + 640) / 1280, *v = (360 - atomic_load(&pointer_ly)) / 720;
    return true;
}
// The touchpad (a DualSense's, a DualShock 4's) moves Captain Toad's gyro cursor like a laptop's: the first finger's
// movement on the active controller's first touchpad, in the touchpad's own units (0..1 across and down), summed
// until captain_toad.c takes it. Using it makes the controller the device in use.
// A tap - a short touch that hardly moved, without pressing the touchpad in - touches at the cursor too, like a
// laptop's tap to click: ZR for TOUCHPAD_TAP_PRESS_NS (touchpad_tap_buttons).
// Two fingers scroll the zoom, as a laptop's touchpad scrolls (owner 2026-12-05; as the wheel's: captain_toad.c
// brigade_update): up zooms in, down out - the touchpad's whole height is TOUCHPAD_SCROLL_NOTCHES wheel notches;
// meanwhile the first finger doesn't move the cursor and the touch is no tap.
#define TOUCHPAD_SCROLL_NOTCHES 10.0f
static void ct_scroll_turn(float notches);
static bool touchpad_second;                 // (the second finger is on the touchpad)
static float touchpad_second_x, touchpad_second_y, touchpad_scroll_y = -1;  // (its place; the fingers' last mean height)
static _Atomic bool touchpad_down;
static _Atomic int32_t touchpad_acc_x, touchpad_acc_y;  // (1/65536 of the touchpad)
static float touchpad_last_x, touchpad_last_y;
static float touchpad_start_x, touchpad_start_y, touchpad_moved;  // (the touch's start and its farthest distance from it)
static uint64_t touchpad_start_ns;
// Linux also makes the DualSense's touchpad a PC touchpad: a finger moves the desktop's pointer and two fingers scroll,
// and SDL hands those on as the mouse's - which showed the mouse's pointer and zoomed twice. While a finger is on the
// active controller's touchpad, and 0.25 s after, the mouse's events are dropped (input_handle_event).
static _Atomic uint64_t touchpad_touch_ns;  // (the last touchpad event with a finger on it, or its lift)
static bool touchpad_owns_mouse(const SDL_Event *e) {
    if (e->type != SDL_EVENT_MOUSE_MOTION && e->type != SDL_EVENT_MOUSE_BUTTON_DOWN && e->type != SDL_EVENT_MOUSE_BUTTON_UP &&
        e->type != SDL_EVENT_MOUSE_WHEEL)
        return false;
    if (e->type == SDL_EVENT_MOUSE_MOTION && e->motion.which == 0x7E57u) return false;  // (a test's: TEST_DEVICE)
    if ((e->type == SDL_EVENT_MOUSE_BUTTON_DOWN || e->type == SDL_EVENT_MOUSE_BUTTON_UP) && e->button.which == 0x7E57u) return false;
    extern bool input_p2_touching(void);
    return atomic_load(&touchpad_down) || plat_now_ns() - atomic_load(&touchpad_touch_ns) < 250000000ull || input_p2_touching();
}
static void touchpad_event(const SDL_Event *e) {
    if (pad && e->gtouchpad.which == SDL_GetGamepadID(pad)) atomic_store(&touchpad_touch_ns, plat_now_ns());
    if (!pad || e->gtouchpad.which != SDL_GetGamepadID(pad) || e->gtouchpad.touchpad != 0) return;
    float x = e->gtouchpad.x, y = e->gtouchpad.y;
    if (e->gtouchpad.finger == 1) {  // (the second finger: the scroll)
        touchpad_second = e->type != SDL_EVENT_GAMEPAD_TOUCHPAD_UP;
        if (e->type == SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN) touchpad_scroll_y = -1;
        touchpad_second_x = x, touchpad_second_y = y;
        touchpad_moved = 1;  // (this touch is no tap)
    }
    if (e->gtouchpad.finger > 1) return;
    if (e->gtouchpad.finger == 0) {
        if (e->type == SDL_EVENT_GAMEPAD_TOUCHPAD_UP) touchpad_second = false;  // (the scroll ends with the first finger)
    }
    if (touchpad_second && atomic_load(&touchpad_down)) {
        float fy = e->gtouchpad.finger == 0 ? y : touchpad_last_y;
        float my = (fy + touchpad_second_y) / 2;  // (the two fingers' mean height: 0 top, 1 bottom)
        if (touchpad_scroll_y >= 0) ct_scroll_turn((touchpad_scroll_y - my) * TOUCHPAD_SCROLL_NOTCHES);
        touchpad_scroll_y = my;
        if (e->gtouchpad.finger == 0) touchpad_last_x = x, touchpad_last_y = y;  // (no cursor movement meanwhile)
        atomic_store(&kbm_last, false);
        pointer_note_device(true);
        return;
    }
    if (e->gtouchpad.finger != 0) return;
    if (atomic_load(&touchpad_down))
        touchpad_moved = fmaxf(touchpad_moved, fmaxf(fabsf(x - touchpad_start_x), fabsf(y - touchpad_start_y)));
    if (e->type == SDL_EVENT_GAMEPAD_TOUCHPAD_UP) {
        uint64_t now = plat_now_ns();
        if (atomic_exchange(&touchpad_down, false) && !atomic_load(&touchpad_clicked) && touchpad_moved < TOUCHPAD_TAP_MOVE &&
            now - touchpad_start_ns < TOUCHPAD_TAP_NS && touchpad_touches())
            atomic_store(&touchpad_tap_until, now + TOUCHPAD_TAP_PRESS_NS);
        return;
    }
    if (e->type == SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION && atomic_load(&touchpad_down)) {
        atomic_fetch_add(&touchpad_acc_x, (int32_t)lroundf((x - touchpad_last_x) * 65536));
        atomic_fetch_add(&touchpad_acc_y, (int32_t)lroundf((y - touchpad_last_y) * 65536));
    }
    if (e->type == SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN) {
        atomic_store(&touchpad_down, true);
        touchpad_start_x = x, touchpad_start_y = y, touchpad_moved = 0, touchpad_start_ns = plat_now_ns();
        atomic_store(&touchpad_clicked, pad && SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_TOUCHPAD));
    }
    touchpad_last_x = x, touchpad_last_y = y;
    atomic_store(&kbm_last, false);
    pointer_note_device(true);
}
// The movement since the last call (dx, dy: the touchpad's width / height) and whether a finger is on it
bool input_ct_touchpad(float *dx, float *dy) {
    *dx = atomic_exchange(&touchpad_acc_x, 0) / 65536.0f, *dy = atomic_exchange(&touchpad_acc_y, 0) / 65536.0f;
    return atomic_load(&touchpad_down);
}
// A wheel notch (0 up, 1 down): one D-pad step in a menu, if the wheel isn't bound to anything
static void menu_wheel_notch(int down) {
    if (mouse_code_bound(down ? BIND_WHEEL_DOWN : BIND_WHEEL_UP) || !in_game_menu()) return;
    if (atomic_load(&menu_wheel_steps[down]) < 8) atomic_fetch_add(&menu_wheel_steps[down], 1);
}
static uint64_t menu_mouse_bits(void) {
    uint64_t b = 0, now = plat_now_ns();
    for (int i = 0; i < 3; i++) {
        uint8_t *l = &menu_mouse_latch[i];
        // (Captain Toad: its menus take touches - the left button is a finger there too, input_ct_touch - not A)
        if (k_menu_mouse[i].code == BIND_MOUSE_LEFT && ct_touch_mode()) { *l = 0; continue; }
        if (!held_key(k_menu_mouse[i].code)) *l = 0;
        else if (!*l) {
            bool focus_click = now - atomic_load(&window_focus_ns) < 300000000ull;
            // (#151: a mouse button bound to the game's A or B is that in the menus too - as the game's button prompts
            // show it)
            int code = k_menu_mouse[i].code;
            int bit = g_bind_key[BIND_A] == code ? BIND_A : g_bind_key[BIND_B] == code ? BIND_B : k_menu_mouse[i].bit;
            *l = !focus_click && in_game_menu() ? (uint8_t)(bit + 1) : 0xff;
        }
        if (*l && *l != 0xff) b |= 1ull << (*l - 1);
    }
    static bool test_wheel[2];  // (a test's "key:Wheel Up": a notch when it starts)
    for (int d = 0; d < 2; d++) {
        bool t = test_keys[d ? BIND_WHEEL_DOWN : BIND_WHEEL_UP];
        if (t && !test_wheel[d]) menu_wheel_notch(d), ct_wheel_notch(d);
        test_wheel[d] = t;
    }
    return b | atomic_load(&menu_wheel_bit);
}
static bool menu_mouse_owns(int sc) {
    for (int i = 0; i < 3; i++)
        if (k_menu_mouse[i].code == sc) return menu_mouse_latch[i] && menu_mouse_latch[i] != 0xff;
    return false;
}
static void recompute_keyboard(void);
// Every frame: the wheel's queued steps, one at a time (each a press the game sees, however fast the wheel turned)
static void menu_mouse_frame(void) {
    static uint64_t until;  // the step's end: held until until - MENU_WHEEL_HOLD_NS, then released until until
    uint64_t now = plat_now_ns();
    static int log = -1, was = -1;
    if (log < 0) log = getenv("CTOAD_LOG_MOUSE") != NULL;
    if (log) {
        int m = in_game_menu();
        if (m != was) LOG("[input] mouse in menus: %s\n", m ? "menu (clicks and wheel are menu buttons)" : "playing");
        was = m;
    }
    if (until && now < until) {
        if (atomic_load(&menu_wheel_bit) && now >= until - MENU_WHEEL_HOLD_NS) {
            atomic_store(&menu_wheel_bit, 0);
            recompute_keyboard();
        }
        return;
    }
    until = 0;
    for (int d = 0; d < 2; d++) {
        int n = atomic_load(&menu_wheel_steps[d]);
        if (n > 0 && atomic_compare_exchange_strong(&menu_wheel_steps[d], &n, n - 1)) {
            if (!in_game_menu()) { atomic_store(&menu_wheel_steps[d], 0); continue; }  // (the menu closed meanwhile)
            atomic_store(&menu_wheel_bit, 1ull << (d ? BIND_DOWN : BIND_UP));
            until = now + 2 * MENU_WHEEL_HOLD_NS;
            recompute_keyboard();
            return;
        }
    }
}

// The mouse as a stick now (y up): its tilt, up to MOUSE_OVER (several readers in a frame see the same sample)
static void mouse_tilt(float *ox, float *oy) {
    static float full = 0, mn = -1, over = 0;
    if (mn < 0) {
        const char *f = getenv("CTOAD_MOUSE_FULL"), *m = getenv("CTOAD_MOUSE_MIN"), *o = getenv("CTOAD_MOUSE_OVER");
        full = f && atof(f) > 0 ? (float)atof(f) : MOUSE_FULL;
        mn = m ? fminf(fmaxf((float)atof(m), 0), 0.9f) : MOUSE_MIN;
        over = o ? fminf(fmaxf((float)atof(o), 1), 40) : MOUSE_OVER;
    }
    static uint64_t last;
    static float sx, sy;  // the last sample's tilt
    uint64_t now = plat_now_ns();
    double dt = last ? (now - last) / 1e9 : 0;
    *ox = *oy = 0;
    if (!last || dt > 0.25) { last = now; mouse_forget(); sx = sy = 0; return; }  // (first read, or after a pause)
    if (dt >= 0.012) {
        float dx = atomic_exchange(&mouse_acc_x, 0) / 16.0f, dy = atomic_exchange(&mouse_acc_y, 0) / 16.0f;
        last = now;
        float k = 1.0f / 100.0f / full / (float)dt;  // counts -> tilt
        float vx = dx * k * g_settings.mouse_sensitivity * (g_settings.mouse_invert_x ? -1 : 1);
        float vy = -dy * k * g_settings.mouse_sensitivity_y * (g_settings.mouse_invert_y ? -1 : 1);  // screen y is down
        float r = sqrtf(vx * vx + vy * vy);
        if (r > 0) {  // the direction kept, the size from MOUSE_MIN up (past 1: as fast as it moved, to MOUSE_OVER)
            float t = r <= 1 ? mn + (1 - mn) * r : fminf(r, over);
            vx *= t / r, vy *= t / r;
        }
        sx = vx, sy = vy;
    }
    *ox = sx, *oy = sy;
}

// The mouse's share of the right stick (nn::hid units)
// A wheel (TouchRotatePanel) with two players: the game turns it as on a TV - ZR held while the right stick goes round
// (its guide, TouchRotatePanelGuide_Tabletop). The mouse's player, the left button held as ZR (ct_click_throws), gets
// the right stick tilted all the way the way the mouse moves: circles with the mouse go round as the stick would
// (owner 2026-12-13, the wheel's tutorial). Its last way is kept a moment after the mouse stops.
static bool mouse_wheel_stick(int player, int32_t *rx, int32_t *ry) {
    extern bool input_ct_mouse_zr_held(int player);
    static struct { bool on; float x, y; int32_t sx, sy; uint64_t moved_ns; } w[2];
    __typeof__(w[0]) *m = &w[player != 0];
    if (!input_ct_mouse_zr_held(player)) { m->on = false; return false; }
    float x = atomic_load(&pointer_lx), y = atomic_load(&pointer_ly);  // (layout units, 1280 x 720; up +)
    uint64_t now = plat_now_ns();
    if (!m->on) m->on = true, m->x = x, m->y = y, m->sx = m->sy = 0, m->moved_ns = 0;
    float dx = x - m->x, dy = y - m->y, d = sqrtf(dx * dx + dy * dy);
    if (d > 6) {  // (far enough to tell its way)
        m->sx = (int32_t)lroundf(dx / d * 32767), m->sy = (int32_t)lroundf(dy / d * 32767);
        m->x = x, m->y = y, m->moved_ns = now;
    }
    if (now - m->moved_ns > 150000000ull) m->sx = m->sy = 0;
    *rx = m->sx, *ry = m->sy;
    return true;
}
static void mouse_stick(int32_t *rx, int32_t *ry) {
    extern _Atomic uint64_t g_mouse_direct_ns;
    if (plat_now_ns() - atomic_load(&g_mouse_direct_ns) < 100000000ull) return;  // (the follow camera takes it directly)
    if (host_test && ct_touch_mode() && !test_keys[BIND_MOUSE_RIGHT]) { mouse_forget(); return; }  // (as input_mouse_direct)
    float x, y;
    mouse_tilt(&x, &y);
    float r = sqrtf(x * x + y * y);
    if (r > 1) x /= r, y /= r;  // (a stick's reach)
    *rx += (int32_t)lroundf(x * 32767), *ry += (int32_t)lroundf(y * 32767);
}

// The mouse for the game's camera, once per camera update (its several reads in one update come within a moment of
// each other and get the same): exactly the movement since the last update, as the tilt that turns the camera that
// far at 60 updates a second - no smoothing over time and no minimum, so a sideways movement stays sideways and the
// camera goes as far as the mouse did. The camera ignores a tilt under its threshold (0.3, the game's
// CameraPoserFollowLimitFunction::getRotateStickThreshold): a smaller movement is kept and given with the next ones
// once they add up past it (and forgotten after a pause), so slow movements turn the camera too.
#define CAMERA_THRESHOLD 0.32f
// The follow camera turned by the mouse directly (#52): each camera update takes the
// horizontal movement since the last as degrees (MOUSE_DEG_PER_COUNT at 100% speed), added to that update's turn as it
// is - no easing, no threshold. While it does, the stick path below leaves the horizontal movement alone.
#define MOUSE_DEG_PER_COUNT 0.2f
_Atomic uint64_t g_mouse_direct_ns;  // the follow camera last took the mouse
bool input_mouse_direct(float *dh, float *dv) {
    *dh = *dv = 0;
    extern bool menu_input_captured(void);
    if (!(atomic_load(&mouse_held) || host_test) || menu_input_captured()) return false;
    if (host_test && ct_touch_mode() && !test_keys[BIND_MOUSE_RIGHT]) {  // (a test drags with "key:Mouse Right")
        mouse_forget();
        return false;
    }
    uint64_t now = plat_now_ns();
    static uint64_t last;
    bool stale = now - last > 250000000ull;  // (after a pause: what piled up meanwhile is old)
    last = now;
    float cx = atomic_exchange(&mouse_acc_x, 0) / 16.0f, cy = atomic_exchange(&mouse_acc_y, 0) / 16.0f;
    atomic_store(&g_mouse_direct_ns, now);
    // Mouse smoothing (Controls, #123): each update's movement blended with the ones before (an exponential average:
    // the camera still turns as far in total, the steps between updates are evened out, later by a few updates)
    static float sx, sy;
    if (stale) { sx = sy = 0; return true; }
    float sm = g_settings.mouse_smoothing / 100.0f;
    if (sm > 0) {
        sx = sx * sm + cx * (1 - sm), sy = sy * sm + cy * (1 - sm);
        cx = sx, cy = sy;
    } else sx = sy = 0;
    float k = MOUSE_DEG_PER_COUNT * g_settings.mouse_sensitivity / 100.0f;
    *dh = -cx * k * (g_settings.mouse_invert_x ? -1 : 1);  // (the game's angle grows to the left)
    *dv = cy * MOUSE_DEG_PER_COUNT * g_settings.mouse_sensitivity_y / 100.0f * (g_settings.mouse_invert_y ? -1 : 1);
    return true;
}
// The mouse is turning the camera (held in the window, playing) and nothing else is: the right stick and its keys rest
bool input_mouse_has_camera(void) {
    extern bool menu_input_captured(void);
    if (!(atomic_load(&mouse_held) || host_test) || menu_input_captured()) return false;
    return abs(pad_rx) < 2000 && abs(pad_ry) < 2000 && !key_rx && !key_ry;
}
// Main thread, every pass of the window's event loop: the pointer is held while the game has it (the window in front,
// no menu / name entry / installer up); otherwise it is free and shown as usual.
extern bool menu_input_captured(void);  // runtime/ui/menu.mm: overlay menu or name entry up (it has the keys / pad)
void input_mouse_window(SDL_Window *w) {
    input_p2_service(input_primary_id());
    bool want = w && !host_test && !menu_input_captured() && SDL_GetKeyboardFocus() == w &&
                !in_game_menu();  // (in the game's menus the pointer is free: it points at their items)
    // (Captain Toad: the pointer is free to touch with, and held - turning the camera - only while the right button is;
    // in first person always: ct_first_person)
    if (ct_touch_mode())
        want = want && (ct_first_person() ||
                        ((SDL_GetMouseState(NULL, NULL) & SDL_BUTTON_RMASK) && !mouse_code_bound(BIND_MOUSE_RIGHT)));
    if (want == SDL_GetWindowRelativeMouseMode(w)) { mouse_held = want; return; }
    static float held_x, held_y;  // (Captain Toad: where the pointer was when the drag began - it goes back there)
    if (want && ct_touch_mode()) SDL_GetMouseState(&held_x, &held_y);
    if (!SDL_SetWindowRelativeMouseMode(w, want)) {
        static int nlog;
        if (nlog++ < 3) LOG("[input] mouse camera: relative mode %s failed: %s\n", want ? "on" : "off", SDL_GetError());
        return;
    }
    mouse_held = want;
    mouse_forget();
    atomic_store(&pointer_mode_ns, plat_now_ns());
    if (!want && ct_touch_mode()) SDL_WarpMouseInWindow(w, held_x, held_y);
    static int nlog;
    if (nlog++ < 8) LOG("[input] mouse camera: pointer %s\n", want ? "held (moves the camera)" : "free");
}

// Forget held keys (the menu took focus); the gamepad is re-read on its next event.
void input_reset(void) {
    memset(keys_down, 0, sizeof keys_down);
    recompute_keyboard();
    mouse_forget();
}

volatile int g_debug_frame_request;  // F9: dump the next frame's passes (build/pass_*.png) + draw log

// Events a test pushes (CTOAD_HOST_INPUT type: / sdlkey: / sdlpad:) carry this device id: they go the whole way, menu first.
#define TEST_DEVICE 0x7E57u
static bool test_event(const SDL_Event *e) {
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: return e->key.which == TEST_DEVICE;
    case SDL_EVENT_TEXT_INPUT: return e->text.windowID == TEST_DEVICE;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP:
        return e->gbutton.which == TEST_DEVICE || input_p2_test_device(e->gbutton.which);
    case SDL_EVENT_GAMEPAD_ADDED: case SDL_EVENT_GAMEPAD_REMOVED: return input_p2_test_device(e->gdevice.which);
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: return input_p2_test_device(e->gaxis.which);
    case SDL_EVENT_MOUSE_MOTION: return e->motion.which == TEST_DEVICE;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: return e->button.which == TEST_DEVICE;
    default: return false;
    }
}

// Scripted test runs ignore the user's own input (a key or stick touched while a test drives Link spoils it):
// CTOAD_NO_USER_INPUT=1, on by default whenever CTOAD_INPUT / CTOAD_DOORJUMP_TEST / CTOAD_PLACE is set
// (or CTOAD_HOST_INPUT / CTOAD_BIND_TEST; CTOAD_NO_USER_INPUT=0 lets it through again).
bool input_user_blocked(const SDL_Event *e) {
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("CTOAD_NO_USER_INPUT");
        on = v ? atoi(v) != 0 : (getenv("CTOAD_INPUT") || getenv("CTOAD_DOORJUMP_TEST") || getenv("CTOAD_PLACE") ||
                                 getenv("CTOAD_HOST_INPUT") || getenv("CTOAD_BIND_TEST"));
        if (on) LOG("[input] scripted run: keyboard, mouse and controllers ignored\n");
    }
    if (!on) return false;
    if (test_event(e)) return false;  // (CTOAD_HOST_INPUT type: / sdlkey: / sdlpad: - the test's own presses)
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: case SDL_EVENT_TEXT_INPUT: case SDL_EVENT_TEXT_EDITING:
    case SDL_EVENT_MOUSE_MOTION: case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
    case SDL_EVENT_MOUSE_WHEEL:
    case SDL_EVENT_GAMEPAD_ADDED: case SDL_EVENT_GAMEPAD_AXIS_MOTION: case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: case SDL_EVENT_JOYSTICK_ADDED: case SDL_EVENT_JOYSTICK_AXIS_MOTION:
    case SDL_EVENT_JOYSTICK_BUTTON_DOWN: case SDL_EVENT_JOYSTICK_BUTTON_UP:
        return true;
    default:
        return false;
    }
}

// Controller family for the button prompts (runtime/nvn/texpatch.c): 0 Nintendo / other / none, 1 Xbox, 2 PlayStation.
// CTOAD_PAD_TYPE=xbox|playstation|nintendo pretends one is attached (tests).
static _Atomic int pad_family;
// The style the game is told player 1 holds: a Pro Controller (FullKey, 1) - unless the active controller is a pair
// of Joy-Cons (SDL combines them into one gamepad): then JoyDual (4), so the game's own text and motion are a Joy-Con
// pair's. A single Joy-Con stays FullKey (SDL turns it sideways into a small full controller). The game hears of a
// change through its style set update event. CTOAD_PAD_STYLE=dual|fullkey forces one (tests).
static _Atomic uint32_t pad_style = 1;
static void note_style(void) {
    static int env = -2;
    if (env == -2) {
        const char *e = getenv("CTOAD_PAD_STYLE");
        env = !e ? -1 : !strcmp(e, "dual") ? 4 : 1;
    }
    uint32_t st = env >= 0 ? (uint32_t)env : pad && SDL_GetGamepadType(pad) == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR ? 4u : 1u;
    if (st == atomic_exchange(&pad_style, st)) return;
    LOG("[input] the game sees %s\n", st == 4 ? "a pair of Joy-Cons" : "a Pro Controller");
    input_p2_style_changed();
}
static void note_family(void) {
    int f = input_controller_family(pad);
    if (f != pad_family) LOG("[input] button prompts: %s controller\n", f == 1 ? "Xbox" : f == 2 ? "PlayStation" : "Nintendo / other");
    pad_family = f;
    note_style();
}
int input_pad_family(void) {
    static int env = -2;
    if (env == -2) {
        const char *e = getenv("CTOAD_PAD_TYPE");
        env = !e ? -1 : !strcmp(e, "xbox") ? 1 : !strcmp(e, "playstation") || !strcmp(e, "ps") ? 2 : 0;
    }
    return env >= 0 ? env : pad_family;
}

// ---------------------------------------------------------------- motion (the game's six-axis sensor)
// Odyssey reads the controller's motion for its motion moves (a shake throws the cap at a homing target, spins,
// tilting): nn::hid GetSixAxisSensorStates. It comes from the active controller's gyro and accelerometer (SDL),
// turned into the Switch's axes and units (as Switch emulators do: acceleration in G, rotation in turns a second,
// the angle and orientation integrated from it). Controls tab "Motion controls" (`motion` in settings.ini).
static pthread_mutex_t motion_lock = PTHREAD_MUTEX_INITIALIZER;
#define GRAVITY_ALIGN 250  // (samples, 1 s of the DualSense's: gravity_correct)
static struct {
    bool on;              // the active pad has a gyro or an accelerometer
    float accel[3], gyro[3], angle[3], dir[9];
    uint64_t gyro_ns;     // the last gyro sample's time (sensor clock)
    int64_t sampling;
    uint64_t last_read_ns;
    MotionGate gate;
    MotionBias bias;
    uint64_t calibrate_until_ns;  // (Calibrate gyro: learning the offset at rest until then)
    bool calibrated;
    bool has_gyro;
    int align;            // (gravity_correct)
    // The Switch's sensor history: the hid service samples the controller every 5 ms (200 Hz) and the game reads
    // the last 16 states each frame (Odyssey asks for 16), each with its sampling number - a flick between two frames
    // is in it. Filled at the sensor's own clock while it sends (motion_event), else at the game's (hid_sixaxis_states).
    struct { float f[18]; int64_t sampling; } hist[32];
    int hist_n, hist_head;
    uint64_t tick_sensor_ns, last_push_ns;
    unsigned shake_ticks;
} mot = {.dir = {1, 0, 0, 0, 1, 0, 0, 0, 1},
         .gate.last = {[2] = -1, [9] = 1, [13] = 1, [17] = 1}};

#define MOTION_TICK_NS 5000000ull  // (200 Hz, as the Switch's)
// The Shake button / key shaking now (or a homing throw's short shake). While it does, the motion states come from the
// game's clock alone, 200 a second as without a gyro: with a gyro controller they came at the sensor's clock, in its
// Bluetooth bursts, mixed with the game's clock whenever the sensor went quiet for 20 ms - one counter flipped the shake
// every third state of either, so the 15 ms rhythm the game takes for a spin came out uneven (#204: the spin 20% of the
// time; #168: holding it rolled less and less). Without a gyro (the clock that worked) nothing changes.
static bool shake_held(uint64_t now) {
    (void)now;
    return atomic_load(&shake_pad_down) || bound_key(g_settings.motion_shake_key);
}
// One 5 ms state into the history (motion_lock held): the readings now, through the menu gate, or the shake
static void motion_push(uint64_t now) {
    float f[18] = {0};
    bool live = mot.on && g_settings.motion && !menu_input_captured();
    if (live) {
        memcpy(f, mot.accel, 12);
        // Shake threshold (#107): the controller's own rumble shook it hard enough for the game to see a shake.
        // The jolt - what the accelerometer reads beyond gravity, where the orientation puts it - is
        // passed on only past the threshold, less the threshold (a soft step, no jump at the edge).
        float th = g_settings.motion_shake_threshold / 10.0f;
        if (th > 0) {
            float gv[3] = {-mot.dir[6], -mot.dir[7], -mot.dir[8]}, d[3], dn = 0;
            for (int i = 0; i < 3; i++) d[i] = f[i] - gv[i], dn += d[i] * d[i];
            dn = sqrtf(dn);
            float k = dn > th ? (dn - th) / dn : 0;
            for (int i = 0; i < 3; i++) f[i] = gv[i] + d[i] * k;
        }
        memcpy(f + 3, mot.gyro, 12);
        memcpy(f + 6, mot.angle, 12);
        // The direction as nn::hid has it: its rows the controller's X, Y and Z axes in the world - the transpose of
        // mot.dir (controller -> world: its columns are those axes, as rotate_dir turns it and the gravity correction
        // reads it). It was handed over as it is, the opposite rotation: through binoculars the view turned left when
        // the controller turned right (#53). Savage Wind Recomp (MIT; BOTW's motion aiming through the same nn::hid
        // states, motion.c fill: dir[i][k] = m[k][i]) hands it over transposed, and its aiming works.
        // CTOAD_MOTION_DIR_ROWS=0: as before (untransposed).
        static int rows = -1;
        if (rows < 0) { const char *e = getenv("CTOAD_MOTION_DIR_ROWS"); rows = !e || atoi(e) != 0; }
        if (rows) {
            for (int i = 0; i < 3; i++)
                for (int k = 0; k < 3; k++) f[9 + i * 3 + k] = mot.dir[k * 3 + i];
        } else memcpy(f + 9, mot.dir, 36);
        // (an identity direction means "no data" to the game - Savage Wind: lying exactly flat and facing ahead, turn it
        // a hair)
        if (f[9] == 1 && f[13] == 1 && f[17] == 1 && !f[10] && !f[11] && !f[12] && !f[14] && !f[15] && !f[16])
            f[10] = 1e-6f, f[12] = -1e-6f;
        // Left and right the other way round, as one consistent mirror (#53): looking around through binoculars turned
        // the view left when the controller turned right - up and down were right (the owner's handheld 2026-11-19,
        // and the reporter's DualSense and Direwolf 3). Invert gyro Y fixed the direction but felt jerky: flipping one
        // turn rate alone isn't a rotation, and the gravity correction fought it. Here the whole frame the game gets is
        // mirrored across its y axis: the accelerometer's y, the turn rates and angles about x and z, and the
        // orientation conjugated (M R M, M = diag(1, -1, 1)) - still a rotation, so nothing fights. (Across x instead -
        // the first try - fixed left / right but turned up / down the other way and tilted the view while
        // turning: the binoculars look along the game's x axis.)
        // CTOAD_MOTION_MIRROR=0: as before.
        // (Mirrors were tried first: across x - up / down reversed, turning tilted the view; across y -
        // turning wobbled up and down, and the flipped accelerometer made every movement a shake.) Now only the
        // orientation is converted, the way Switch emulators hand it to games (yuzu MotionInput::GetOrientation: its
        // orientation starts turned half a turn about z; the quaternion's parts reordered x' = -y, y' = -x, z' = -w,
        // w' = -z; its matrix taken by columns; the z cross terms negated). Worked through, that is the transpose
        // mirrored across y: D = My R^T My, My = diag(1, -1, 1) - turning about the controller's long axis (left /
        // right with it held up, as through binoculars) the other way, the rest unchanged, at rest the identity as
        // before. The accelerometer and the turn rates stay as they were.
        // NOT SOLVED - off by default, the motion the game gets is as before. On the owner's handheld (2026-11-19), with
        // the binoculars, the tries gave: x mirror (accel x, rates y z, dir M R M) - up/down reversed, turning tilted;
        // y mirror (accel y, rates x z, dir) - left/right right but wobbling, and every move was a shake; dir only
        // My R^T My - as before (left/right reversed, smooth); Mz R^T Mz - left/right right, up/down reversed;
        // My R My - up/down right, left/right jumpy; rate about y only (try 6) - the two directions swapped and a
        // throw at the start. CTOAD_MOTION_MIRROR=1 with CTOAD_MOTION_TRY=6/7/8 for the next round.
        static int conv = -1;
        if (conv < 0) { const char *e = getenv("CTOAD_MOTION_MIRROR"); conv = e && atoi(e) != 0; }
        if (conv) {
            static int mode = -1;  // (CTOAD_MOTION_TRY=<n>: which flip, while it is tested)
            if (mode < 0) mode = getenv("CTOAD_MOTION_TRY") ? atoi(getenv("CTOAD_MOTION_TRY")) : 6;
            if (mode == 6) f[4] = -f[4];  // the turn rate about the long axis only
            else if (mode == 7) f[5] = -f[5];  // the turn rate about the face's axis only
            else if (mode == 8) f[4] = -f[4], f[7] = -f[7];  // ... and its angle
        }
    } else {
        f[2] = -1;  // (no motion: a controller lying still, so the game sees no shake)
        f[9] = f[13] = f[17] = 1;
    }
    // Preserve the last pose rather than injecting a sudden gravity/orientation change when the menu takes control;
    // discard menu movement on resume.
    motion_gate_sample(&mot.gate, f, !live, now);
    // The shake button / key (Controls: Shake button, Shake key - #39, #27): while held, the controller is shaken hard
    // up and down (+-3.5 G, the direction flipping every 15 ms) - the game's motion cap throw, spin and shake moves -
    // with or without a gyro, and with Motion controls off.
    bool held = shake_held(now);
    if (held && !menu_input_captured()) {
        // (no turn, no direction: a plain shake)
        bool flip = (mot.shake_ticks++ / 3) & 1;
        f[0] = 0, f[1] = flip ? 3.5f : -3.5f, f[2] = -1;
        f[3] = 0, f[4] = 0, f[5] = flip ? 1.5f : -1.5f;
        static int keep_pose = -1;  // (CTOAD_SHAKE_KEEP_POSE=1: the real pose kept, as before)
        if (keep_pose < 0) keep_pose = getenv("CTOAD_SHAKE_KEEP_POSE") && atoi(getenv("CTOAD_SHAKE_KEEP_POSE"));
        if (!keep_pose) {
            f[6] = f[7] = f[8] = 0;
            for (int i = 0; i < 9; i++) f[9 + i] = i % 4 == 0 ? 1.0f : 0.0f;
            f[10] = 1e-6f, f[12] = -1e-6f;  // (exactly the identity reads as "no data": see above)
        }
    } else mot.shake_ticks = 0;
    mot.hist_head = (mot.hist_head + 1) % 32;
    memcpy(mot.hist[mot.hist_head].f, f, sizeof f);
    mot.hist[mot.hist_head].sampling = ++mot.sampling;
    if (mot.hist_n < 32) mot.hist_n++;
    mot.last_push_ns = now;
}

// Captain Toad's gyro cursor has something to aim it: the mouse (the keyboard and mouse used last) or the controller's
// motion (its gyro, or the DSU server's, with Motion controls on) or its touchpad. captain_toad.c hides the cursor otherwise, so a
// controller without a gyro doesn't leave one standing in the middle of the screen.
// A gyro feeds the game: the controller's (or the DSU server's) with Motion controls on
bool input_ct_gyro(void) {
    pthread_mutex_lock(&motion_lock);
    bool g = mot.on && mot.has_gyro;
    pthread_mutex_unlock(&motion_lock);
    return g && g_settings.motion;
}
bool input_ct_cursor_aimable(void) {
    if (input_kbm_last() || input_p2_kbm() || atomic_load(&stick_cursor_on)) return true;
    // (the gyro, the touchpad, the stick: shown - the stick's too, owner 2026-12-07: shown only while ZL was held, the
    // game put it back in the middle each time it came back)
    return input_ct_aim() != 1 || pad;
}

void input_motion_settle(void) {
    pthread_mutex_lock(&motion_lock);
    motion_gate_settle(&mot.gate, plat_now_ns());
    mot.gyro_ns = 0;
    pthread_mutex_unlock(&motion_lock);
}

// Calibrate gyro (Controls tab, #53): the controller lies still for 2 s; the offset its gyro reports at rest is learned
// (as at every settle, motion_bias_sample) from scratch, then kept in settings.ini (motion_gyro_bias).
// input_motion_calibration: 0 none, 1 running, 2 done, -1 this controller has no gyro.
void input_motion_calibrate(void) {
    pthread_mutex_lock(&motion_lock);
    uint64_t now = plat_now_ns();
    memset(&mot.bias, 0, sizeof mot.bias);
    motion_gate_settle(&mot.gate, now);
    mot.gate.settle_until_ns = now + 2000000000ull;
    mot.calibrate_until_ns = now + 2000000000ull;
    mot.calibrated = false;
    pthread_mutex_unlock(&motion_lock);
}
int input_motion_calibration(void) {
    pthread_mutex_lock(&motion_lock);
    int r = !mot.on ? -1 : mot.calibrate_until_ns ? 1 : mot.calibrated ? 2 : 0;
    pthread_mutex_unlock(&motion_lock);
    return r;
}

static void motion_open(void) {
    bool a = false, g = false;
    SDL_Gamepad *src = pad;
    if (src) {
        a = SDL_GamepadHasSensor(src, SDL_SENSOR_ACCEL) && SDL_SetGamepadSensorEnabled(src, SDL_SENSOR_ACCEL, true);
        g = SDL_GamepadHasSensor(src, SDL_SENSOR_GYRO) && SDL_SetGamepadSensorEnabled(src, SDL_SENSOR_GYRO, true);
    }
    motion_src_id = src ? SDL_GetGamepadID(src) : 0;
    pthread_mutex_lock(&motion_lock);
    mot.on = a || g;
    memset(mot.accel, 0, sizeof mot.accel);
    mot.accel[2] = -1;  // (at rest, lying flat)
    memset(mot.gyro, 0, sizeof mot.gyro);
    memset(mot.angle, 0, sizeof mot.angle);
    static const float id[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    memcpy(mot.dir, id, sizeof id);
    mot.align = GRAVITY_ALIGN;
    mot.gyro_ns = 0;
    motion_gate_init(&mot.gate);
    memset(&mot.bias, 0, sizeof mot.bias);
    memcpy(mot.bias.bias, g_settings.motion_gyro_bias, sizeof mot.bias.bias);  // (a saved calibration, else 0)
    motion_gate_settle(&mot.gate, plat_now_ns());
    mot.has_gyro = g;
    mot.tick_sensor_ns = 0;
    pthread_mutex_unlock(&motion_lock);
    if (pad) LOG("[input] motion: %s%s%s\n", a ? "accelerometer" : "", a && g ? " and " : "", g ? "gyro" : a ? "" : "none on this controller");
}

// Orientation drift corrected by gravity (a Mahony filter, proportional only): where the orientation says gravity is,
// in the controller's axes (R^T (0, 0, -1): -the third row), against where the accelerometer feels it; their cross
// product, added to the turn rates w (rad/s), turns the orientation towards it. Only while the controller is about still
// (turning under 0.03 turns a second) and the accelerometer reads gravity alone (1 G within 10%): a turn's own
// acceleration read as a tilt pulled Captain Toad's gyro cursor down while it moved, and the integral term (0.005,
// unbounded while the error stayed over 0.05) kept turning it after the controller stopped.
// At rest (the rates 0) none: it moved the cursor of a controller held still, up to a degree a second (owner
// 2026-12-09, thought to be R2's vibration; CTOAD_LOG_GYRO: 2.3 degrees in 4 s with the gyro at 0). While turning, at
// most a tenth of the turn. *align: the samples left of the first alignment, after the controller is taken (the
// orientation begins flat): fast, whatever the rates.
// CTOAD_MOTION_GRAVITY=<gain>: the gain (0.1; 0: none).
static void gravity_correct(float w[3], const float *dir, const float accel[3], const float gyro[3], int *align) {
    static float kp = -1;
    if (kp < 0) {
        const char *e = getenv("CTOAD_MOTION_GRAVITY");
        kp = e ? (float)atof(e) : 0.1f;
        if (kp < 0) kp = 0;
    }
    float an = sqrtf(accel[0] * accel[0] + accel[1] * accel[1] + accel[2] * accel[2]);
    float wn = sqrtf(gyro[0] * gyro[0] + gyro[1] * gyro[1] + gyro[2] * gyro[2]);
    if (kp <= 0 || an <= 0.9f || an >= 1.1f || wn >= 0.03f || (wn == 0 && *align <= 0)) return;
    float a[3] = {accel[0] / an, accel[1] / an, accel[2] / an}, v[3] = {-dir[6], -dir[7], -dir[8]};
    float err[3] = {a[1] * v[2] - a[2] * v[1], a[2] * v[0] - a[0] * v[2], a[0] * v[1] - a[1] * v[0]};
    float k = kp, en = sqrtf(err[0] * err[0] + err[1] * err[1] + err[2] * err[2]);
    if (*align > 0) --*align, k = 5;
    else if (k * en > 0.1f * wn * 6.28318531f) k = 0.1f * wn * 6.28318531f / en;
    for (int i = 0; i < 3; i++) w[i] += k * err[i];
}

// A rotation of the orientation by w (radians) about each axis: R' = R * exp([w]x) (Rodrigues), kept orthonormal
static void rotate_dir(float *R, const float w[3]) {
    float th = sqrtf(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
    if (th < 1e-9f) return;
    float k[3] = {w[0] / th, w[1] / th, w[2] / th}, c = cosf(th), s = sinf(th), t = 1 - c;
    float M[9] = {t * k[0] * k[0] + c,        t * k[0] * k[1] - s * k[2], t * k[0] * k[2] + s * k[1],
                  t * k[0] * k[1] + s * k[2], t * k[1] * k[1] + c,        t * k[1] * k[2] - s * k[0],
                  t * k[0] * k[2] - s * k[1], t * k[1] * k[2] + s * k[0], t * k[2] * k[2] + c};
    float o[9];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) o[i * 3 + j] = R[i * 3] * M[j] + R[i * 3 + 1] * M[3 + j] + R[i * 3 + 2] * M[6 + j];
    for (int i = 0; i < 3; i++) {  // (Gram-Schmidt on the rows)
        float *a = o + i * 3;
        for (int j = 0; j < i; j++) {
            float *b = o + j * 3, d = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
            for (int q = 0; q < 3; q++) a[q] -= d * b[q];
        }
        float n = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
        if (n > 1e-6f) for (int q = 0; q < 3; q++) a[q] /= n;
    }
    memcpy(R, o, sizeof o);
}

// Motion from a DSU server (#156, hle/dsu.c): its samples arrive as sensor events from DSU_JOYSTICK_ID. The first one
// makes it the motion source (the controller's own sensors switched off); SDL_SENSOR_INVALID from it (the server quiet
// for a second, or the setting off) gives the controller's own back (motion_open).
static void motion_use_dsu(void) {
    if (motion_src_id && motion_src_id != DSU_JOYSTICK_ID) {
        SDL_Gamepad *g = SDL_GetGamepadFromID(motion_src_id);
        if (g) SDL_SetGamepadSensorEnabled(g, SDL_SENSOR_ACCEL, false), SDL_SetGamepadSensorEnabled(g, SDL_SENSOR_GYRO, false);
    }
    motion_src_id = DSU_JOYSTICK_ID;
    pthread_mutex_lock(&motion_lock);
    mot.on = true;
    memset(mot.accel, 0, sizeof mot.accel);
    mot.accel[2] = -1;
    memset(mot.gyro, 0, sizeof mot.gyro);
    memset(mot.angle, 0, sizeof mot.angle);
    static const float id[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    memcpy(mot.dir, id, sizeof id);
    mot.align = GRAVITY_ALIGN;
    mot.gyro_ns = 0;
    motion_gate_init(&mot.gate);
    memset(&mot.bias, 0, sizeof mot.bias);
    memcpy(mot.bias.bias, g_settings.motion_gyro_bias, sizeof mot.bias.bias);
    motion_gate_settle(&mot.gate, plat_now_ns());
    mot.has_gyro = true;
    mot.tick_sensor_ns = 0;
    pthread_mutex_unlock(&motion_lock);
    LOG("[input] motion: from the DSU server\n");
}

// Captain Toad's gyro cursor crept while R2 vibrated (owner 2026-12-09: a coin held spinning): the shaking went over the
// rest threshold (2.5 degrees a second, motion_event) on one side more than on the other, and what passed added up.
// While R2 vibrates, and 0.15 s after, the rates are judged by their mean over the last 64 ms - two turns of the spin's 32 Hz, which
// cancel out - and count as a turn from 2 degrees a second until they fall under 1.2. Measured on the owner's DualSense
// (CTOAD_LOG_GYRO), this run over it: 0.7 and 0.6 degrees of creep in 4 s became under 0.1. The rest of the time the gyro is as it was.
// The mean only tells rest from a turn: a turn keeps the samples as they come. Given the mean, rubbing fast lost part of
// each swing but not the roll that goes with it, and the orientation rolled over: on the dragon boss the cursor went
// sideways when the controller was tilted (owner 2026-12-09; simulated, circles of 12 degrees at 3 a second: 11 degrees
// in 5 s, 0 with the samples).
// True: told (g as it came, or 0 at rest). CTOAD_GYRO_STEADY=0: off. Under that player's motion lock.
static bool gyro_steady(int player, float g[3], uint64_t sensor_ns, uint64_t now) {
    extern bool renhdrum_ct_vibrates(int player);
    static struct {
        struct { uint64_t ns; float g[3]; } last[128];  // (64 ms at up to 1000 samples a second and over)
        unsigned n;
        uint64_t until;
        bool turning;
    } players[2];
    __typeof__(players[0]) *s = &players[player];
    static int on = -1;
    if (on < 0) { const char *e = getenv("CTOAD_GYRO_STEADY"); on = !e || atoi(e) != 0; }
    s->last[s->n % 128].ns = sensor_ns;  // (its own clock: the samples reach here several at once)
    memcpy(s->last[s->n++ % 128].g, g, sizeof s->last[0].g);
    if (renhdrum_ct_vibrates(player)) s->until = now + 150000000ull;
    if (!on || now >= s->until) { s->turning = false; return false; }
    float sum[3] = {0}, rate = 0;
    unsigned k = 0;
    for (; k < 128 && k < s->n; k++) {
        const unsigned i = (s->n - 1 - k) % 128;
        if (sensor_ns < s->last[i].ns || sensor_ns - s->last[i].ns >= 64000000ull) break;  // (under: another controller's)
        for (int a = 0; a < 3; a++) sum[a] += s->last[i].g[a];
    }
    for (int a = 0; a < 3; a++) rate += sum[a] / (float)k * (sum[a] / (float)k);
    s->turning = sqrtf(rate) * 360.0f >= (s->turning ? 1.2f : 2.0f);
    if (!s->turning) g[0] = g[1] = g[2] = 0;
    return true;
}

// CTOAD_LOG_GYRO=<file>: every gyro sample, as CSV - the sensor's time, the turn rates as read (turns/s, the Switch's
// axes, before the offset at rest), the offset, the rates given to the game, the acceleration (G), the orientation,
// what R2 answers (renhdrum_ct_state) and how far R2 is pressed. For the cursor's drift while R2 vibrates (owner
// 2026-12-09). Under motion_lock.
static void gyro_log(uint64_t t, const float raw[3]) {
    static FILE *f;
    static int on = -1;
    static unsigned n;
    if (on < 0) {
        const char *e = getenv("CTOAD_LOG_GYRO");
        on = e && *e && (f = fopen(e, "w")) != NULL;
        if (on) {
            fprintf(f, "t_ns,raw_x,raw_y,raw_z,bias_x,bias_y,bias_z,out_x,out_y,out_z,acc_x,acc_y,acc_z");
            for (int i = 0; i < 9; i++) fprintf(f, ",dir%d", i);
            fprintf(f, ",r2_state,r2_axis,sens\n");
            LOG("[input] motion: every gyro sample written to %s\n", e);
        }
    }
    if (!on) return;
    extern int renhdrum_ct_state(int player);
    fprintf(f, "%llu,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.4f,%.4f,%.4f", (unsigned long long)t, raw[0], raw[1], raw[2],
            mot.bias.bias[0], mot.bias.bias[1], mot.bias.bias[2], mot.gyro[0], mot.gyro[1], mot.gyro[2], mot.accel[0], mot.accel[1],
            mot.accel[2]);
    for (int i = 0; i < 9; i++) fprintf(f, ",%.6f", mot.dir[i]);
    fprintf(f, ",%d,%d,%d\n", renhdrum_ct_state(0), pad ? SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) : 0,
            g_settings.motion_gyro_sens);
    if (++n % 100 == 0) fflush(f);
}

static void motion_event(const SDL_GamepadSensorEvent *e) {
    bool dsu = e->which == DSU_JOYSTICK_ID;
    if ((!pad && !dsu) || !motion_src_id || motion_src_id != e->which) return;
    const float G = SDL_STANDARD_GRAVITY, TURN = 6.28318531f;
    pthread_mutex_lock(&motion_lock);
    // SDL: x right, y up, z toward the player (m/s^2, rad/s). The Switch: x = -x, y = z, z = -y (a mirror: the
    // rotation's axes the other way round)
    if (menu_input_captured()) mot.gate.blocked = true;
    if (e->sensor == SDL_SENSOR_ACCEL) {
        mot.accel[0] = -e->data[0] / G, mot.accel[1] = e->data[2] / G, mot.accel[2] = -e->data[1] / G;
        for (int i = 0; i < 3; i++) mot.accel[i] = fmaxf(-7.0f, fminf(7.0f, mot.accel[i]));  // (the sensor's range)
    } else if (e->sensor == SDL_SENSOR_GYRO) {
        float g[3] = {e->data[0], -e->data[2], e->data[1]};  // rad/s
        for (int i = 0; i < 3; i++) mot.gyro[i] = fmaxf(-5.0f, fminf(5.0f, g[i] / TURN));
        uint64_t host_now = plat_now_ns();
        const float raw[3] = {mot.gyro[0], mot.gyro[1], mot.gyro[2]};
        motion_bias_sample(&mot.bias, mot.accel, mot.gyro, true, host_now);
        if (mot.calibrate_until_ns && host_now >= mot.calibrate_until_ns) {  // (Calibrate gyro: the learned offset kept)
            mot.calibrate_until_ns = 0;
            mot.calibrated = mot.bias.learned > 0;
            if (mot.calibrated) memcpy(g_settings.motion_gyro_bias, mot.bias.bias, sizeof mot.bias.bias);
            else {  // (it wasn't lying still: the offset kept before stays)
                memcpy(mot.bias.bias, g_settings.motion_gyro_bias, sizeof mot.bias.bias);
                LOG("[input] motion: calibration: the controller wasn't still\n");
            }
            LOG("[input] motion: gyro calibrated, offset %.4f %.4f %.4f turns/s\n", mot.bias.bias[0], mot.bias.bias[1],
                mot.bias.bias[2]);
        }
        bool steady = gyro_steady(0, mot.gyro, e->sensor_timestamp, host_now);
        // (#53) Invert gyro X / Y: pitch (tilting forward / back: the Switch's x) and yaw (turning: its z) the other way
        if (g_settings.motion_invert_x) mot.gyro[0] = -mot.gyro[0];
        if (g_settings.motion_invert_y) mot.gyro[2] = -mot.gyro[2];
        // a controller at rest reports 0 (the noise left after the offset, under 0.007 turns/s: as Switch emulators)
        if (!steady && mot.gyro[0] * mot.gyro[0] + mot.gyro[1] * mot.gyro[1] + mot.gyro[2] * mot.gyro[2] < 0.007f * 0.007f)
            memset(mot.gyro, 0, sizeof mot.gyro);
        // Gyro sensitivity (Controls, #107): the turn rates the game gets, so aiming with motion turns more or less
        if (g_settings.motion_gyro_sens != 100)
            for (int i = 0; i < 3; i++) mot.gyro[i] = fmaxf(-5.0f, fminf(5.0f, mot.gyro[i] * g_settings.motion_gyro_sens / 100.0f));
        uint64_t t = e->sensor_timestamp;
        bool integrate = g_settings.motion && !menu_input_captured() && !mot.gate.blocked &&
                         (!mot.gate.resume_ns || plat_now_ns() - mot.gate.resume_ns >= 250000000ull);
        if (integrate && mot.gyro_ns && t > mot.gyro_ns && t - mot.gyro_ns < 100000000ull) {
            float dt = (float)(t - mot.gyro_ns) / 1e9f;
            float w[3] = {mot.gyro[0] * TURN, mot.gyro[1] * TURN, mot.gyro[2] * TURN};  // rad/s
            for (int i = 0; i < 3; i++) mot.angle[i] += mot.gyro[i] * dt;
            gravity_correct(w, mot.dir, mot.accel, mot.gyro, &mot.align);
            for (int i = 0; i < 3; i++) w[i] *= dt;
            rotate_dir(mot.dir, w);
        }
        mot.gyro_ns = t;
        gyro_log(t, raw);
        // the 200 Hz history at the sensor's clock: the states due up to this sample, with what it reads
        if (!mot.tick_sensor_ns || t < mot.tick_sensor_ns - MOTION_TICK_NS || t - mot.tick_sensor_ns > 100000000ull)
            mot.tick_sensor_ns = t;
        // (while the Shake button / key shakes, the states come from the game's clock alone - hid_sixaxis_states, as
        // without a gyro: see shake_held)
        if (shake_held(host_now)) mot.tick_sensor_ns = t;
        else for (int n = 0; mot.tick_sensor_ns <= t && n < 32; n++, mot.tick_sensor_ns += MOTION_TICK_NS) motion_push(host_now);
    }
    static int log = -1;  // CTOAD_LOG_MOTION=1: the readings once a second
    static uint64_t logged;
    if (log < 0) log = getenv("CTOAD_LOG_MOTION") != NULL;
    if (log && plat_now_ns() - logged > 1000000000ull) {
        logged = plat_now_ns();
        LOG("[input] motion: accel %.2f %.2f %.2f G, gyro %.3f %.3f %.3f turns/s; sticks raw L %d %d R %d %d -> game L %d %d R %d %d (%s)\n",
            mot.accel[0], mot.accel[1], mot.accel[2], mot.gyro[0], mot.gyro[1], mot.gyro[2],
            pad ? SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX) : 0, pad ? SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY) : 0,
            pad ? SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX) : 0, pad ? SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY) : 0,
            (int)pad_lx, (int)pad_ly, (int)pad_rx, (int)pad_ry, pad ? SDL_GetGamepadName(pad) : "no controller");
    }
    pthread_mutex_unlock(&motion_lock);
}

// Player 2's motion (Captain Toad: the second player's gyro cursor): the assigned player 2 controller's gyro and
// accelerometer (input_players.c hands its sensor events here), in the Switch's axes and units as player 1's
// (motion_event): the offset at rest learned as it goes (motion_bias_sample), Controls' inversion and sensitivity, the
// orientation integrated with the same gravity correction. Simpler than player 1's: no 200 Hz history (one fresh
// state a read), no menu gate, no shake button, no DSU. Without a gyro (or Motion controls off) it reads as a controller
// lying still, as before.
static struct {
    pthread_mutex_t lock;
    bool on, has_gyro;
    int align;  // (gravity_correct)
    float accel[3], gyro[3], angle[3], dir[9];
    uint64_t gyro_ns;
    int64_t sampling;
    MotionBias bias;
} mot2 = {.lock = PTHREAD_MUTEX_INITIALIZER, .dir = {1, 0, 0, 0, 1, 0, 0, 0, 1}};
void input_p2_motion_reset(bool accel, bool gyro) {
    pthread_mutex_lock(&mot2.lock);
    mot2.on = accel || gyro, mot2.has_gyro = gyro;
    memset(mot2.accel, 0, sizeof mot2.accel), mot2.accel[2] = -1;
    memset(mot2.gyro, 0, sizeof mot2.gyro), memset(mot2.angle, 0, sizeof mot2.angle);
    static const float id[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    memcpy(mot2.dir, id, sizeof id);
    mot2.align = GRAVITY_ALIGN;
    mot2.gyro_ns = 0;
    memset(&mot2.bias, 0, sizeof mot2.bias);
    pthread_mutex_unlock(&mot2.lock);
    if (accel || gyro) LOG("[p2] motion: %s%s%s\n", accel ? "accelerometer" : "", accel && gyro ? " and " : "", gyro ? "gyro" : "");
}
// Player 2's gyro: its controller's, when Player 2 > "Move the cursor with" is the gyro (owner 2026-12-12: its own
// option - player 1's Motion controls off left player 2's gyro off too)
static bool p2_gyro_on(void) { return g_settings.p2_cursor_aim == 0; }
bool input_p2_gyro(void) {
    pthread_mutex_lock(&mot2.lock);
    bool g = mot2.on && mot2.has_gyro;
    pthread_mutex_unlock(&mot2.lock);
    return g && p2_gyro_on();
}
// What moves player 2's cursor (as input_ct_aim): 0 its gyro, 1 its right stick with ZL held, 2 its touchpad - the
// right stick when the controller lacks the one chosen. The keyboard and mouse: the mouse (-1).
int input_p2_aim(void) {
    extern bool input_p2_kbm(void), input_p2_has_touchpad(void);
    if (input_p2_kbm()) return -1;
    int a = g_settings.p2_cursor_aim;
    if (a == 0 && !input_p2_gyro()) a = 1;
    if (a == 2 && !input_p2_has_touchpad()) a = 1;
    return a;
}
void input_p2_motion_event(const SDL_GamepadSensorEvent *e) {
    const float G = SDL_STANDARD_GRAVITY, TURN = 6.28318531f;
    pthread_mutex_lock(&mot2.lock);
    if (e->sensor == SDL_SENSOR_ACCEL) {
        mot2.accel[0] = -e->data[0] / G, mot2.accel[1] = e->data[2] / G, mot2.accel[2] = -e->data[1] / G;
        for (int i = 0; i < 3; i++) mot2.accel[i] = fmaxf(-7.0f, fminf(7.0f, mot2.accel[i]));
    } else if (e->sensor == SDL_SENSOR_GYRO) {
        float g[3] = {e->data[0], -e->data[2], e->data[1]};
        for (int i = 0; i < 3; i++) mot2.gyro[i] = fmaxf(-5.0f, fminf(5.0f, g[i] / TURN));
        uint64_t now = plat_now_ns();
        motion_bias_sample(&mot2.bias, mot2.accel, mot2.gyro, true, now);
        bool steady = gyro_steady(1, mot2.gyro, e->sensor_timestamp, now);
        if (g_settings.p2_motion_invert_x) mot2.gyro[0] = -mot2.gyro[0];  // (player 2's own: Accessibility > Player 2)
        if (g_settings.p2_motion_invert_y) mot2.gyro[2] = -mot2.gyro[2];
        if (!steady && mot2.gyro[0] * mot2.gyro[0] + mot2.gyro[1] * mot2.gyro[1] + mot2.gyro[2] * mot2.gyro[2] < 0.007f * 0.007f)
            memset(mot2.gyro, 0, sizeof mot2.gyro);
        if (g_settings.p2_motion_gyro_sens != 100)
            for (int i = 0; i < 3; i++) mot2.gyro[i] = fmaxf(-5.0f, fminf(5.0f, mot2.gyro[i] * g_settings.p2_motion_gyro_sens / 100.0f));
        uint64_t t = e->sensor_timestamp;
        if (p2_gyro_on() && mot2.gyro_ns && t > mot2.gyro_ns && t - mot2.gyro_ns < 100000000ull) {
            float dt = (float)(t - mot2.gyro_ns) / 1e9f;
            float w[3] = {mot2.gyro[0] * TURN, mot2.gyro[1] * TURN, mot2.gyro[2] * TURN};
            for (int i = 0; i < 3; i++) mot2.angle[i] += mot2.gyro[i] * dt;
            gravity_correct(w, mot2.dir, mot2.accel, mot2.gyro, &mot2.align);
            for (int i = 0; i < 3; i++) w[i] *= dt;
            rotate_dir(mot2.dir, w);
        }
        mot2.gyro_ns = t;
    }
    pthread_mutex_unlock(&mot2.lock);
}
// One state of player 2's motion (0x60 bytes, as hid_sixaxis_states fills player 1's)
static void p2_motion_state(uint8_t *s) {
    float *f = (float *)(s + 0x10);
    pthread_mutex_lock(&mot2.lock);
    *(int64_t *)s = (int64_t)MOTION_TICK_NS;
    *(int64_t *)(s + 8) = ++mot2.sampling;
    if (mot2.on && p2_gyro_on()) {
        memcpy(f, mot2.accel, 12), memcpy(f + 3, mot2.gyro, 12), memcpy(f + 6, mot2.angle, 12);
        for (int i = 0; i < 3; i++)
            for (int k = 0; k < 3; k++) f[9 + i * 3 + k] = mot2.dir[k * 3 + i];  // (rows: as motion_push)
        if (f[9] == 1 && f[13] == 1 && f[17] == 1 && !f[10] && !f[11] && !f[12] && !f[14] && !f[15] && !f[16])
            f[10] = 1e-6f, f[12] = -1e-6f;
    } else {
        f[2] = -1;
        f[9] = f[13] = f[17] = 1;
    }
    pthread_mutex_unlock(&mot2.lock);
}

// GetSixAxisSensorHandles(SixAxisSensorHandle *out, int count, const NpadIdType &id, NpadStyleSet) -> how many:
// one (a Pro Controller's), two for a pair of Joy-Cons. The handle: style index, player, device index.
HLE_FUNC("_ZN2nn3hid23GetSixAxisSensorHandlesEPNS0_19SixAxisSensorHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE",
         hid_sixaxis_handles) {
    uint32_t *out = (uint32_t *)(uintptr_t)c->x[0];
    int count = (int)c->x[1];
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[2], style = (uint32_t)c->x[3];
    int n = style & 4 ? 2 : 1;  // (JoyDual: left and right)
    if (n > count) n = count < 0 ? 0 : count;
    for (int i = 0; i < n; i++) out[i] = (style & 4 ? 5u : style & 2 ? 4u : 3u) | (id & 0xFF) << 8 | (uint32_t)i << 16;
    static int nlog;
    if (nlog++ < 4) LOG("[input] six-axis handles for player %u, style %#x: %d\n", id, style, n);
    c->x[0] = (uint64_t)n;
}
HLE_FUNC("_ZN2nn3hid18StartSixAxisSensorERKNS0_19SixAxisSensorHandleE", hid_sixaxis_start) {
    if (((*(uint32_t *)(uintptr_t)c->x[0] >> 8) & 0xff) == 0) input_motion_settle();
    static int nlog;
    if (nlog++ < 4) LOG("[input] six-axis sensor %#x started\n", *(uint32_t *)(uintptr_t)c->x[0]);
}

// GetSixAxisSensorStates(SixAxisSensorState *out, int count, const SixAxisSensorHandle &) -> how many, newest first.
// SixAxisSensorState (0x60): s64 delta time (ns), s64 sampling number, float acceleration[3], angular velocity[3],
// angle[3], direction[3][3], u32 attributes (1: connected), u32 reserved.
HLE_FUNC("_ZN2nn3hid22GetSixAxisSensorStatesEPNS0_18SixAxisSensorStateEiRKNS0_19SixAxisSensorHandleE", hid_sixaxis_states) {
    uint8_t *s = (uint8_t *)(uintptr_t)c->x[0];
    if ((int)c->x[1] < 1) { c->x[0] = 0; return; }
    memset(s, 0, 0x60);
    uint32_t player = (*(uint32_t *)(uintptr_t)c->x[2] >> 8) & 0xff;
    if (player != 0) {
        // Player 2: its own controller's motion (p2_motion_state); never player 1's sensor
        p2_motion_state(s);
        *(uint32_t *)(s + 0x58) = player == 1 && input_p2_id();
        c->x[0] = 1;
        return;
    }
    uint64_t now = plat_now_ns();
    pthread_mutex_lock(&motion_lock);
    bool live = mot.on && g_settings.motion && !menu_input_captured();
    if (!mot.last_read_ns || (now > mot.last_read_ns && now - mot.last_read_ns > 500000000ull)) {
        motion_gate_settle(&mot.gate, now);
        mot.gyro_ns = 0;
    }
    mot.last_read_ns = now;
    // No sensor sending (no gyro, the motion setting off, a still controller's quiet sensor): the 5 ms states at the
    // game's own clock since the last one (at most the 16 it reads)
    // (A Switch 2 controller over Bluetooth sends a report every 8-30 ms, by the link Windows gives it, often a few
    // in one burst: within 20 ms these states were filled at the game's clock between its reports, a repeat of the
    // last reading, and aiming with it stuttered. Its reports carry their own times, so it gets 60 ms.)
    uint64_t live_ns = motion_src_id && switch2_owns(motion_src_id) ? 60000000ull : 20000000ull;
    bool sensor_live = live && mot.has_gyro && mot.last_push_ns && now - mot.last_push_ns < live_ns && !shake_held(now);
    if (!sensor_live) {
        uint64_t prev = mot.last_push_ns;
        uint64_t due = prev && now > prev ? (now - prev) / MOTION_TICK_NS : 1;
        bool gap = due > 16;
        if (due > 16) due = 16;
        if (!due && !mot.hist_n) due = 1;
        for (uint64_t i = 0; i < due; i++) motion_push(now);
        // (the rest of a 5 ms step carried to the next read: #185 - set to now, it was dropped at every read, and the
        // states came at 180 a second at 60 FPS, 144 at 144 FPS and fewer still above: the shake key's 15 ms flips
        // (motion_push) slowed with the frame rate until the game no longer took them for a spin throw - reliable only
        // capped at 30 FPS. Now 200 a second at any frame rate, as the Switch's.)
        if (prev && due && !gap && now > prev) mot.last_push_ns = prev + due * MOTION_TICK_NS;
        static int lr = -1;  // CTOAD_LOG_MOTION_RATE=1: the states made a second (200: the Switch's rate)
        static uint64_t lr_t0, lr_n;
        if (lr < 0) lr = getenv("CTOAD_LOG_MOTION_RATE") != NULL;
        if (lr) {
            lr_n += due;
            if (!lr_t0) lr_t0 = now;
            else if (now - lr_t0 >= 2000000000ull) {
                LOG("[input] motion states without a sensor: %.0f a second\n", lr_n * 1e9 / (double)(now - lr_t0));
                lr_t0 = now, lr_n = 0;
            }
        }
    }
    // newest first, as many as asked for and kept
    int want = (int)c->x[1], n = want < mot.hist_n ? want : mot.hist_n;
    for (int i = 0; i < n; i++) {
        uint8_t *o = s + 0x60 * i;
        int k = (mot.hist_head - i + 32) % 32;
        memset(o, 0, 0x60);
        *(int64_t *)o = (int64_t)MOTION_TICK_NS;
        *(int64_t *)(o + 8) = mot.hist[k].sampling;
        memcpy(o + 0x10, mot.hist[k].f, sizeof mot.hist[k].f);
        *(uint32_t *)(o + 0x58) = 1;
    }
    float *f = (float *)(s + 0x10);
    {   // CTOAD_LOG_MOTION=1: what the game reads, once a second (how many samples it asks for, the values)
        static int log = -1;
        static uint64_t logged;
        if (log < 0) log = getenv("CTOAD_LOG_MOTION") ? atoi(getenv("CTOAD_LOG_MOTION")) : 0;  // (2: every read that moves)
        static int64_t seen;
        float peak = 0;
        int fresh = 0;
        for (int i = 0; i < n; i++) {
            int k = (mot.hist_head - i + 32) % 32;
            if (mot.hist[k].sampling <= seen) break;
            fresh++;
            const float *h = mot.hist[k].f;
            float m = sqrtf(h[0] * h[0] + h[1] * h[1] + h[2] * h[2]);
            if (m > peak) peak = m;
        }
        seen = mot.hist[mot.hist_head].sampling;
        if (log && (now - logged > 1000000000ull || (log >= 2 && (peak > 1.5f || fabsf(f[5]) > 0.05f)))) {
            logged = now;
            LOG("[input] game reads motion (asks %d, %d new, peak %.2f G, handle %#x, %s): accel %.2f %.2f %.2f gyro %.3f %.3f %.3f "
                "angle %.3f %.3f %.3f\n", (int)c->x[1], fresh, peak, *(uint32_t *)(uintptr_t)c->x[2], live ? "live" : "at rest",
                f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8]);
        }
    }
    pthread_mutex_unlock(&motion_lock);
    c->x[0] = (uint64_t)(n > 0 ? n : 1);
}

// The rest of the six-axis calls Captain Toad makes (al::NpadController and its gyro camera / cursor). Without these
// they went to the hid service stub, which answered nothing: "at rest" read as false always.
HLE_FUNC("_ZN2nn3hid17StopSixAxisSensorERKNS0_19SixAxisSensorHandleE", hid_sixaxis_stop) {
    static int nlog;
    if (nlog++ < 4) LOG("[input] six-axis sensor %#x stopped\n", *(uint32_t *)(uintptr_t)c->x[0]);
}
// IsSixAxisSensorAtRest(const SixAxisSensorHandle &) -> bool: the controller is still (no turn past the noise floor,
// the accelerometer at about 1 G). No sensor, motion off or the menu open: at rest, as a controller lying on a table.
HLE_FUNC("_ZN2nn3hid21IsSixAxisSensorAtRestERKNS0_19SixAxisSensorHandleE", hid_sixaxis_at_rest) {
    uint32_t player = (*(uint32_t *)(uintptr_t)c->x[0] >> 8) & 0xff;
    bool rest = true;
    if (player == 0) {
        pthread_mutex_lock(&motion_lock);
        if (mot.on && mot.has_gyro && g_settings.motion && !menu_input_captured()) {
            float g = mot.gyro[0] * mot.gyro[0] + mot.gyro[1] * mot.gyro[1] + mot.gyro[2] * mot.gyro[2];
            float a = sqrtf(mot.accel[0] * mot.accel[0] + mot.accel[1] * mot.accel[1] + mot.accel[2] * mot.accel[2]);
            rest = g < 0.01f * 0.01f && fabsf(a - 1.0f) < 0.1f;
        }
        pthread_mutex_unlock(&motion_lock);
    } else if (player == 1) {  // (player 2's own controller)
        pthread_mutex_lock(&mot2.lock);
        if (mot2.on && mot2.has_gyro && g_settings.motion) {
            float g = mot2.gyro[0] * mot2.gyro[0] + mot2.gyro[1] * mot2.gyro[1] + mot2.gyro[2] * mot2.gyro[2];
            float a = sqrtf(mot2.accel[0] * mot2.accel[0] + mot2.accel[1] * mot2.accel[1] + mot2.accel[2] * mot2.accel[2]);
            rest = g < 0.01f * 0.01f && fabsf(a - 1.0f) < 0.1f;
        }
        pthread_mutex_unlock(&mot2.lock);
    }
    c->x[0] = rest;
}
// GyroscopeZeroDriftMode (Loose 0, Standard 1, Tight 2): how hard the Switch pulls a slow drift back to zero. The
// runtime's own filter (the noise floor and the learned offset) does that job whatever the game asks; the mode is
// kept so the game reads back what it set.
static _Atomic int zero_drift_mode = 1;
HLE_FUNC("_ZN2nn3hid25GetGyroscopeZeroDriftModeERKNS0_19SixAxisSensorHandleE", hid_zero_drift_get) {
    c->x[0] = (uint64_t)atomic_load(&zero_drift_mode);
}
HLE_FUNC("_ZN2nn3hid25SetGyroscopeZeroDriftModeERKNS0_19SixAxisSensorHandleERKNS0_22GyroscopeZeroDriftModeE",
         hid_zero_drift_set) {
    int m = *(int32_t *)(uintptr_t)c->x[1];
    if (atomic_exchange(&zero_drift_mode, m) != m) LOG("[input] gyroscope zero drift mode %d\n", m);
}

// The active controller: the first one found, then whichever one a button was last pressed on (a second controller
// takes over at its first press; its icons and motion follow)
static void use_pad(SDL_Gamepad *p) {
    if (!p || p == pad || SDL_GetGamepadID(p) == input_p2_id()) return;
    pad = p;
    atomic_store(&primary_id, SDL_GetGamepadID(p));
    LOG("[input] gamepad: %s (%04x:%04x%s)\n", SDL_GetGamepadName(pad), SDL_GetGamepadVendor(pad), SDL_GetGamepadProduct(pad),
        SDL_GetGamepadSteamHandle(pad) ? ", Steam Input" : "");
    note_family();
    motion_open();
}

// Two players (input_players.c): player 1's controller goes to player 2 - another one takes over, or the keyboard and
// mouse alone; and back: the first controller there is
void input_primary_leave(uint32_t id) {
    if (!pad || SDL_GetGamepadID(pad) != id) return;
    pad = NULL;
    atomic_store(&primary_id, 0);
    atomic_store(&shake_pad_down, false);
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; i < n && !pad; i++) if (ids[i] != id) use_pad(SDL_GetGamepadFromID(ids[i]));
    SDL_free(ids);
    if (!pad) {
        note_family(), motion_open();
        kbprompts_note_device(true), atomic_store(&kbm_last, true);
        LOG("[input] player 1: the keyboard and mouse\n");
    }
    recompute_pad();
}
void input_primary_fill(void) {
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; i < n && !pad; i++) use_pad(SDL_GetGamepadFromID(ids[i]));
    SDL_free(ids);
    recompute_pad();
}

void input_p2_test_primary(uint32_t id) { use_pad(SDL_GetGamepadFromID(id)); }

// The device used last, for the icons (player 1's) and the mouse's pointer. With the keyboard and mouse player 2's both
// are in use at once: the icons stay the controller's, and the controller doesn't put the pointer away.
static void note_keyboard(void) { atomic_store(&touch_last, false); if (!input_p2_kbm()) kbprompts_note_device(true); }
// A handheld's touch screen (SDL's mouse made from a touch): the controller's icons stay, the touch's a finger
// (owner 2026-12-16, a Legion Go 2: its tutorials became the mouse's)
// CTOAD_FAKE_TOUCH=1: the mouse's clicks and drags count as touches, to see this without a touch screen
// Under gamescope (SteamOS's / Bazzite's game mode) a touch is no touch: gamescope makes it the mouse's move and click,
// a mouse like any other (the Legion Go 2's log, 2026-12-16). There, with a touch screen, the mouse's clicks and drags
// are the touch screen's (owner 2026-12-16: on the desktop a mouse is expected, in game mode the touch)
static bool gamescope_touch(void) {
    static int on = -1;
    if (on == 1) return true;
    if (on == 0 || !getenv("GAMESCOPE_WAYLAND_DISPLAY")) return on = 0, false;
    int n = 0;
    SDL_TouchID *ids = SDL_GetTouchDevices(&n);
    for (int i = 0; i < n && on != 1; i++) if (SDL_GetTouchDeviceType(ids[i]) == SDL_TOUCH_DEVICE_DIRECT) on = 1;
    SDL_free(ids);
    if (on == 1) LOG("[input] gamescope with a touch screen: the mouse's clicks are its touches\n");
    return on == 1;  // (none yet: asked again at the next click)
}
static void note_pointer(SDL_MouseID which) {
    static bool logged;
    static int fake = -1;
    if (fake < 0) fake = getenv("CTOAD_FAKE_TOUCH") && atoi(getenv("CTOAD_FAKE_TOUCH")) > 0;
    // (Accessibility > Touch screen: Touch always the finger, Mouse never - only what is shown)
    const int choice = g_settings.touch_screen;
    if (choice == 2 || (choice == 0 && which != SDL_TOUCH_MOUSEID && !fake && !gamescope_touch())) { note_keyboard(); return; }
    if (!logged) logged = true, LOG("[input] the touch screen: the controller's icons, a finger for the touch\n");
    atomic_store(&touch_last, true);
    if (!input_p2_kbm()) kbprompts_note_touch();
}
// (player 2's controller's own buttons and sticks are not player 1's: player 1's icons became player 2's controller's as
// soon as player 2 played - owner 2026-12-13, with two balloons)
static void note_controller(SDL_JoystickID which) {
    extern uint32_t input_p2_id(void);
    if (which && (uint32_t)which == input_p2_id()) return;
    kbprompts_note_device(false);
    if (!input_p2_kbm()) pointer_note_device(true), atomic_store(&kbm_last, false);
}

void input_handle_event(const SDL_Event *e) {
    if (touchpad_owns_mouse(e)) return;  // (the DualSense's touchpad as the desktop's mouse: touchpad_event)
    dsu_start();  // (the DSU client's thread, once: it waits while the setting is off)
    if (input_p2_event(e)) return;
    static bool scanned;  // pads present at startup: their ADDED event may have gone to the start screen's loop
    if (!scanned) {
        scanned = true;
        switch2_start();  // Switch 2 controllers over Bluetooth (settings.ini `switch2`): virtual gamepads, from their own thread
        xinput_fallback_start();  // (Windows: an XInput controller SDL doesn't list - a streaming host's virtual one)
        int n = 0;
        SDL_JoystickID *ids = SDL_GetGamepads(&n);
        for (int i = 0; i < n; i++) {
            SDL_Gamepad *p = SDL_OpenGamepad(ids[i]);
            if (!pad) use_pad(p);
        }
        SDL_free(ids);
    }
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP:
        // (a key that plays: not Alt / Ctrl / Shift / Windows or an F key - Alt+Tab, F11 and the like leave a
        // controller player's icons alone)
        if (e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat &&
            !(e->key.scancode >= SDL_SCANCODE_LCTRL && e->key.scancode <= SDL_SCANCODE_RGUI) &&
            !(e->key.scancode >= SDL_SCANCODE_F1 && e->key.scancode <= SDL_SCANCODE_F12))
            note_keyboard(), pointer_note_device(true), atomic_store(&kbm_last, true);
        if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode == SDL_SCANCODE_F9 && !e->key.repeat) g_debug_frame_request = 1;
        if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode == SDL_SCANCODE_F8 && !e->key.repeat && getenv("CTOAD_DEBUG_EXP")) {
            extern _Atomic int g_dbg_exp;  // (runtime/nvn/vulkan/exec.c: which switch is off, diagnostics)
            static const char *const names[] = {"normal", "no feedback copies", "no glow composite", "no snapshot reuse",
                                                "a snapshot per draw", "depth feedback always copied", "same-level feedback copied"};
            int m = (atomic_load(&g_dbg_exp) + 1) % 7;
            atomic_store(&g_dbg_exp, m);
            extern uint64_t renderer_present_count(void);
            LOG("[debug-exp] F8: mode %d, %s (frame %llu)\n", m, names[m], (unsigned long long)renderer_present_count());
        }
        if (e->key.scancode < SDL_SCANCODE_COUNT) keys_down[e->key.scancode] = e->type == SDL_EVENT_KEY_DOWN;
        recompute_keyboard();
        break;
    case SDL_EVENT_GAMEPAD_ADDED:
        {
            SDL_Gamepad *p = SDL_GetGamepadFromID(e->gdevice.which);
            if (!p) p = SDL_OpenGamepad(e->gdevice.which);
            if (!pad) use_pad(p);
        }
        break;
    case SDL_EVENT_GAMEPAD_REMOVED:
        if (pad && SDL_GetGamepadID(pad) == e->gdevice.which) {
            SDL_CloseGamepad(pad);
            pad = NULL;
            atomic_store(&shake_pad_down, false);  // (its Shake button held as it went: no release comes - shook on)
            atomic_store(&primary_id, 0);
            int n = 0;  // (another one still connected takes over)
            SDL_JoystickID *ids = SDL_GetGamepads(&n);
            for (int i = 0; i < n && !pad; i++) if (ids[i] != e->gdevice.which) use_pad(SDL_GetGamepadFromID(ids[i]));
            SDL_free(ids);
            if (!pad) { note_family(); motion_open(); }
        } else {
            SDL_Gamepad *p = SDL_GetGamepadFromID(e->gdevice.which);
            if (p) SDL_CloseGamepad(p);
            if (e->gdevice.which == motion_src_id) motion_open();
        }
        recompute_pad();
        break;
    case SDL_EVENT_GAMEPAD_SENSOR_UPDATE:
        if (e->gsensor.which == DSU_JOYSTICK_ID) {  // (hle/dsu.c)
            if (e->gsensor.sensor == SDL_SENSOR_INVALID) { if (motion_src_id == DSU_JOYSTICK_ID) motion_open(); break; }
            if (motion_src_id != DSU_JOYSTICK_ID) motion_use_dsu();
        }
        motion_event(&e->gsensor);
        break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        if ((!pad || SDL_GetGamepadID(pad) != e->gbutton.which) && !input_p2_assigned())
            use_pad(SDL_GetGamepadFromID(e->gbutton.which));
        note_controller(e->gbutton.which);
        // SDL's live state may already contain the release when its queued press is handled.
        if (pad && SDL_GetGamepadID(pad) == e->gbutton.which) {
            uint64_t buttons = 0;
            for (int i = 0; i < BIND_PAD_COUNT; i++)
                if (g_bind_pad[i] == e->gbutton.button && !bind_action_owns_pad(e->gbutton.button)) buttons |= 1ull << i;
            (void)buttons;
            // (an extra action's button: its press, caught even if released before the game's next read)
            if (e->gbutton.button == g_settings.shot_pad) atomic_store(&shot_pad_pressed, true);
        }
        // Fall through to refresh the live state and sticks.
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: case SDL_EVENT_GAMEPAD_BUTTON_UP:
        if (e->type == SDL_EVENT_GAMEPAD_AXIS_MOTION && abs(e->gaxis.value) > 16000)
            note_controller(e->gaxis.which);
        recompute_pad();
        {   // the shake button (Controls: "Shake button"): held -> the game sees a shaken controller (hid_sixaxis_states)
            int b = g_settings.motion_shake_pad;
            bool down = false;
            if (pad && b >= 0) {
                if (b == PADB_LTRIGGER) down = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000;
                else if (b == PADB_RTRIGGER) down = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000;
                else if (b < SDL_GAMEPAD_BUTTON_COUNT) down = SDL_GetGamepadButton(pad, (SDL_GamepadButton)b);
            }
            atomic_store(&shake_pad_down, down);
        }
        break;
    case SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN: case SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION: case SDL_EVENT_GAMEPAD_TOUCHPAD_UP:
        touchpad_event(e);
        break;
    case SDL_EVENT_MOUSE_MOTION:
        if (!mouse_held) {
            pointer_motion(SDL_GetWindowFromID(e->motion.windowID), e->motion.x, e->motion.y);
            // a real move (not a jitter, nor SDL putting the pointer back when it was freed): the mouse is in use
            // (not after a touch on a handheld's screen in game mode: a touch screen has no move without a touch - the
            // pointer gamescope left there pulled the cursor back to the last touch after every re-centre, owner
            // 2026-12-17, the Legion Go 2)
            if (fabsf(e->motion.xrel) + fabsf(e->motion.yrel) > 2 &&
                plat_now_ns() - atomic_load(&pointer_mode_ns) > 150000000ull) {
                if (!atomic_load(&touch_last)) pointer_note_device(false), atomic_store(&kbm_last, true);
                else {
                    static int nlog;
                    if (nlog++ < 5) LOG("[input] a pointer move with no touch: not the mouse's (the touch screen used last)\n");
                }
            }
        }
        if (mouse_held) {
            mouse_add(e->motion.xrel, e->motion.yrel);
            if (fabsf(e->motion.xrel) + fabsf(e->motion.yrel) > 2) {  // (not a jitter)
                note_pointer(e->motion.which);
                if (ct_first_person()) atomic_store(&kbm_last, true);  // (the mouse aims: the cursor in the middle)
            }
        }
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:  // (bound like keys: input_bind.h)
        if (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN)
            note_pointer(e->button.which), pointer_note_device(false), atomic_store(&kbm_last, true);
        if (e->button.button >= SDL_BUTTON_LEFT && e->button.button <= SDL_BUTTON_X2) {
            keys_down[BIND_MOUSE_LEFT + e->button.button - SDL_BUTTON_LEFT] = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            recompute_keyboard();
        }
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        if (e->wheel.y != 0) {
            int up = (e->wheel.y > 0) != (e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED);
            keys_down[up ? BIND_WHEEL_UP : BIND_WHEEL_DOWN] = 1;
            atomic_store(&wheel_release_ns[!up], plat_now_ns() + WHEEL_PRESS_NS);
            menu_wheel_notch(!up);
            ct_wheel_turn((e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1 : 1) * e->wheel.y);
            recompute_keyboard();
            note_keyboard();
            pointer_note_device(false);
            atomic_store(&kbm_last, true);
        }
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        input_reset();
        break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:  // (the click that brings the window to the front isn't a menu press)
        atomic_store(&window_focus_ns, plat_now_ns());
        break;
    }
}

// Scripted input for testing: CTOAD_INPUT="frame:BUTTON:frames,..." (BUTTON = A,B,X,Y,L,R,ZL,ZR,PLUS,
// MINUS,LEFT,UP,RIGHT,DOWN, or STICK_UP/DOWN/LEFT/RIGHT, RSTICK_UP/DOWN/LEFT/RIGHT, STICK_<degrees>: full tilt at
// that angle, 0 = right, 90 = up).
static _Atomic uint64_t script_buttons;
static _Atomic int32_t script_lx, script_ly, script_rx, script_ry;

// Tests of the bindings, through them like a real player:
// CTOAD_HOST_INPUT="frame:key:<SDL key name>:frames,frame:pad:<button>:frames,..." holds a host key / controller
//   button (names as in settings.ini's bind_* lines: "Z", "Keypad 0", "south", "ltrigger"...);
//   "frame:lstick:<x>/<y>:frames" holds the controller's left stick there (raw SDL units, y up: a drifting stick);
//   "frame:mouse:<dx>/<dy>:frames" moves the mouse by that many counts each frame (screen y down: the mouse camera).
// "frame:type:<text>" types <text> as real key events (down, text, up per character), through the overlay menu / name
//   entry first like a player's typing; "{Escape}" (any SDL key name) presses that key. No ',' or ':' in <text>.
// "frame:sdlpad:<button>:frames" / "frame:sdlkey:<key>:frames" hold a controller button / key as real events (down
//   at frame, up `frames` later): they reach menus and the on-screen keyboard first, as a player's would.
// "frame:shot:<name>" saves the window (game + menus) to build/<name>.png.
// "frame:sdlmove:<x>/<y>" moves the pointer to window point x, y (no click).
// "frame:sdlclick:<x>/<y>:frames" moves the pointer to window point x, y and holds the left mouse button there (down at
//   frame, up `frames` later) as real events - a player's click on the overlay menu (#108).
// CTOAD_BIND_TEST="frame:pad|key:<input>:<host>,..." starts a rebind capture of <input> (bind_* name: a, zl,
//   ls_up...) at that frame (the Controls tab shows it waiting) and presses <host> 90 frames later ("esc" cancels,
//   "wait" lets it time out); "frame:reset:pad|key" resets to the defaults.
static void push_key(SDL_Scancode sc, SDL_Keymod mod, bool down) {
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    e.key.which = TEST_DEVICE, e.key.scancode = sc, e.key.mod = mod, e.key.down = down;
    e.key.key = SDL_GetKeyFromScancode(sc, mod, false);
    SDL_PushEvent(&e);
}
char g_window_shot_request[256];  // test script "shot": a path for the next presented frame
static void test_push(uint64_t frame, unsigned long start, unsigned long len, const char *dev, const char *arg) {
    SDL_Event e;
    memset(&e, 0, sizeof e);
    if (!strcmp(dev, "shot")) {
        extern char g_window_shot_request[256];  // (the macOS renderer saves the next frame there)
        if (frame == start) snprintf(g_window_shot_request, sizeof g_window_shot_request, "build/%s.png", arg);
        return;
    }
    if (!strcmp(dev, "quit")) {  // (tests: the window's close button - the exit path players take, e.g. issue #70)
        if (frame == start) { e.type = SDL_EVENT_QUIT; SDL_PushEvent(&e); }
        return;
    }
    if (!strcmp(dev, "sdlkey")) {
        if (frame == start || frame == start + len) push_key(SDL_GetScancodeFromName(arg), SDL_KMOD_NONE, frame == start);
        return;
    }
    if (!strcmp(dev, "sdlmove")) {  // ("frame:sdlmove:<x>/<y>": the pointer moved to window point x, y - no click)
        float x = 0, y = 0;
        if (sscanf(arg, "%f/%f", &x, &y) != 2 || frame != start) return;
        extern SDL_Window *ui_window(void);
        e.type = SDL_EVENT_MOUSE_MOTION;
        e.motion.which = TEST_DEVICE, e.motion.windowID = ui_window() ? SDL_GetWindowID(ui_window()) : 0;
        e.motion.x = x, e.motion.y = y, e.motion.xrel = 8;
        SDL_PushEvent(&e);
        return;
    }
    if (!strcmp(dev, "sdlclick")) {
        float x = 0, y = 0;
        if (sscanf(arg, "%f/%f", &x, &y) != 2 || (frame != start && frame != start + len)) return;
        extern SDL_Window *ui_window(void);
        SDL_WindowID wid = ui_window() ? SDL_GetWindowID(ui_window()) : 0;
        if (frame == start) {
            e.type = SDL_EVENT_MOUSE_MOTION;
            e.motion.which = TEST_DEVICE, e.motion.windowID = wid, e.motion.x = x, e.motion.y = y;
            SDL_PushEvent(&e);
            memset(&e, 0, sizeof e);
        }
        e.type = frame == start ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
        e.button.which = TEST_DEVICE, e.button.windowID = wid, e.button.button = SDL_BUTTON_LEFT, e.button.down = frame == start;
        e.button.clicks = 1, e.button.x = x, e.button.y = y;
        SDL_PushEvent(&e);
        return;
    }
    if (!strcmp(dev, "sdlpad")) {
        int b = bind_pad_from_name(arg);
        if (b < 0 || b >= SDL_GAMEPAD_BUTTON_COUNT || (frame != start && frame != start + len)) return;
        e.type = frame == start ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP;
        e.gbutton.which = TEST_DEVICE, e.gbutton.button = (Uint8)b, e.gbutton.down = frame == start;
        SDL_PushEvent(&e);
        return;
    }
    if (frame != start) return;
    LOG("[input] test: typing \"%s\"\n", arg);
    static char ascii[128][2];  // (a text event keeps a pointer to its text: these live on)
    for (const char *p = arg; *p; p++) {
        if (*p == '{' && strchr(p, '}')) {  // a named key
            char nm[32];
            size_t n = (size_t)(strchr(p, '}') - p - 1);
            snprintf(nm, sizeof nm, "%.*s", (int)(n < sizeof nm ? n : sizeof nm - 1), p + 1);
            SDL_Scancode sc = SDL_GetScancodeFromName(nm);
            push_key(sc, SDL_KMOD_NONE, true), push_key(sc, SDL_KMOD_NONE, false);
            p += n + 1;
            continue;
        }
        SDL_Keymod mod = SDL_KMOD_NONE;
        SDL_Scancode sc = SDL_GetScancodeFromKey((SDL_Keycode)tolower((unsigned char)*p), &mod);
        if (isupper((unsigned char)*p)) mod |= SDL_KMOD_LSHIFT;
        push_key(sc, mod, true);
        int c = *p & 0x7f;
        ascii[c][0] = (char)c;
        memset(&e, 0, sizeof e);
        e.type = SDL_EVENT_TEXT_INPUT, e.text.windowID = TEST_DEVICE, e.text.text = ascii[c];
        SDL_PushEvent(&e);
        push_key(sc, mod, false);
    }
}

static void host_test_frame(uint64_t frame) {
    static const char *hspec, *bspec;
    static int init;
    if (!init) { init = 1; hspec = getenv("CTOAD_HOST_INPUT"); bspec = getenv("CTOAD_BIND_TEST"); host_test = hspec; }
    static char *buf;  // (the whole list: a 2 KB copy dropped every entry after about the hundredth)
    static size_t cap;
    if (hspec) {
        uint8_t keys[BIND_KEY_CODE_COUNT] = {0};
        uint32_t padm = 0;
        int32_t sx = 0, sy = 0;
        size_t need = strlen(hspec) + 1;
        if (need > cap) { free(buf); buf = malloc(need); cap = buf ? need : 0; }
        if (!buf) return;
        memcpy(buf, hspec, need);
        char *save = NULL;
        for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            unsigned long start = 0, len = 10;
            char dev[12] = "", name[400] = "";
            if (sscanf(tok, "%lu:%11[a-z]:%399[^:]:%lu", &start, dev, name, &len) < 3) continue;
            if (!strcmp(dev, "type") || !strcmp(dev, "sdlpad") || !strcmp(dev, "sdlkey") || !strcmp(dev, "shot") ||
                !strcmp(dev, "quit") || !strcmp(dev, "sdlclick") || !strcmp(dev, "sdlmove")) {
                test_push(frame, start, len, dev, name);
                continue;
            }
            if (frame < start || frame >= start + len) continue;
            if (!strcmp(dev, "key")) {  // a key, or a mouse button by its binding name ("Mouse Left", "Wheel Up")
                int sc = SDL_GetScancodeFromName(name);
                for (int m = BIND_MOUSE_LEFT; !sc && m < BIND_KEY_CODE_COUNT; m++)
                    if (!strcmp(name, bind_key_label(m))) sc = m;
                if (sc) keys[sc] = 1;
            }
            else if (!strcmp(dev, "lstick")) sscanf(name, "%d/%d", &sx, &sy);
            else if (!strcmp(dev, "pointer")) {  // the pointer at <x>/<y> in layout coordinates (the menus' pointer)
                float px, py;
                if (sscanf(name, "%f/%f", &px, &py) == 2) {
                    atomic_store(&pointer_lx, px), atomic_store(&pointer_ly, py);
                    atomic_store(&pointer_moved_ns, plat_now_ns());
                }
            }
            else if (!strcmp(dev, "mouse")) {  // the mouse moved by <dx>/<dy> counts each frame (the mouse camera)
                float mx, my;
                if (sscanf(name, "%f/%f", &mx, &my) == 2) mouse_add(mx, my);
            }
            else { int h = bind_pad_from_name(name); if (h >= 0) padm |= 1u << h; }
        }
        bool kch = memcmp(keys, test_keys, sizeof keys) != 0, pch = padm != test_pad || sx != test_lx || sy != test_ly;
        memcpy(test_keys, keys, sizeof keys);
        test_pad = padm;
        test_lx = sx, test_ly = sy;
        if (kch) recompute_keyboard();
        if (pch) recompute_pad();
    }
    if (bspec) {
        char bbuf[2048];
        snprintf(bbuf, sizeof bbuf, "%s", bspec);
        char *save = NULL;
        for (char *tok = strtok_r(bbuf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            unsigned long start = 0;
            char dev[8] = "", in[16] = "", host[40] = "";
            if (sscanf(tok, "%lu:%7[a-z]:%15[a-z_]:%39[^:]", &start, dev, in, host) < 3) continue;
            if (!strcmp(dev, "reset")) { if (frame == start) bind_reset(!strcmp(in, "key") ? BIND_DEV_KEY : BIND_DEV_PAD); continue; }
            int d = !strcmp(dev, "key") ? BIND_DEV_KEY : BIND_DEV_PAD;
            if (frame == start) {
                LOG("[input] test: capture %s %s\n", dev, in);
                bind_capture_begin(d, bind_slot_from_name(in));
            }
            if (frame == start + 90 && strcmp(host, "wait")) {
                SDL_Event e;
                memset(&e, 0, sizeof e);
                if (!strcmp(host, "esc") || d == BIND_DEV_KEY) {
                    e.type = SDL_EVENT_KEY_DOWN;
                    e.key.scancode = !strcmp(host, "esc") ? SDL_SCANCODE_ESCAPE : SDL_GetScancodeFromName(host);
                } else {
                    int h = bind_pad_from_name(host);
                    if (h >= PADB_LTRIGGER) {
                        e.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
                        e.gaxis.axis = h == PADB_LTRIGGER ? SDL_GAMEPAD_AXIS_LEFT_TRIGGER : SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
                        e.gaxis.value = 32767;
                    } else {
                        e.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
                        e.gbutton.button = (Uint8)h;
                    }
                }
                bind_capture_event(&e);
            }
        }
    }
}

static uint64_t g_pad_obj;
volatile int g_inject_plus;  // frames to hold Plus for the game (movie.c: A/B skip the opening on rando seeds)
RT_ON_RESET(input_reboot_reset) {
    g_pad_obj = 0; g_inject_plus = 0;
    pthread_mutex_lock(&g_klock);
    memset(style_events, 0, sizeof style_events);
    pthread_mutex_unlock(&g_klock);
} // (reboot: the controller object and style-event handles were guest-owned)
// CTOAD_MOTION_TEST=<frame> (tests): a virtual controller with an accelerometer and a gyro appears at that frame,
// lies still 2 s, then is shaken (up / down +-3 G at 8 Hz, 0.5 s), lies still 2 s, then turns (yaw, half a turn a
// second, 1 s) - its samples at 200 Hz on its own clock, as a real one's
static void motion_test_frame(uint64_t frame) {
    static long at = -2;
    if (at == -2) at = getenv("CTOAD_MOTION_TEST") ? atol(getenv("CTOAD_MOTION_TEST")) : -1;
    if (at < 0 || (long)frame < at) return;
    static SDL_Joystick *vj;
    static uint64_t t0, sent;
    if (!vj) {
        static const SDL_VirtualJoystickSensorDesc sensors[2] = {{SDL_SENSOR_ACCEL, 200.0f}, {SDL_SENSOR_GYRO, 200.0f}};
        SDL_VirtualJoystickDesc d;
        SDL_INIT_INTERFACE(&d);
        d.type = SDL_JOYSTICK_TYPE_GAMEPAD, d.naxes = 6, d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT, d.name = "motion test pad";
        d.nsensors = 2, d.sensors = sensors;
        SDL_JoystickID id = SDL_AttachVirtualJoystick(&d);
        vj = id ? SDL_OpenJoystick(id) : NULL;
        SDL_Gamepad *gp = id ? SDL_OpenGamepad(id) : NULL;
        LOG("[input] motion test controller %s\n", vj && gp ? "attached" : SDL_GetError());
        if (gp) use_pad(gp);
        t0 = SDL_GetTicksNS();
        return;
    }
    uint64_t now = SDL_GetTicksNS();
    for (; t0 + sent * 5000000ull <= now; sent++) {
        double t = sent * 0.005;
        float a[3] = {0, 9.80665f, 0}, g[3] = {0, 0, 0};  // (SDL axes: lying flat, gravity felt along +y)
        if (t >= 2.0 && t < 2.5) a[1] += 3.0f * 9.80665f * (float)sin(2 * 3.14159265 * 8 * (t - 2.0)), g[0] = 6.0f * (float)sin(2 * 3.14159265 * 8 * (t - 2.0));
        if (t >= 4.5 && t < 5.5) g[1] = 3.14159265f;  // (yaw: half a turn a second)
        SDL_SendJoystickVirtualSensorData(vj, SDL_SENSOR_ACCEL, t0 + sent * 5000000ull, a, 3);
        SDL_SendJoystickVirtualSensorData(vj, SDL_SENSOR_GYRO, t0 + sent * 5000000ull, g, 3);
    }
}

void input_frame(uint64_t frame) {
    if (game_is_captain_toad()) {  // (the assist mode on or off: the styles the game is told change - hid_style_set)
        extern bool ct_shared_play(void);
        static int was = -1;
        int sp = ct_shared_play();
        if (sp != was) {
            if (was >= 0) {
                LOG("[input] assist mode %s: player 1 %s, player 2 %s\n", sp ? "on" : "off", sp ? "Joy-Con (L)" : "as before",
                    sp ? "Joy-Con (R)" : "as before");
                input_p2_style_changed();
            }
            was = sp;
        }
    }
    motion_test_frame(frame);
    menu_mouse_frame();
    { extern void renhdrum_frame(void); renhdrum_frame(); }  // (player 1's DualSense: RenHDrum's HD rumble)
    for (int i = 0; i < 2; i++) {  // a wheel turn's press ends
        uint64_t at = atomic_load(&wheel_release_ns[i]);
        if (at && plat_now_ns() >= at && atomic_compare_exchange_strong(&wheel_release_ns[i], &at, 0)) {
            keys_down[i ? BIND_WHEEL_DOWN : BIND_WHEEL_UP] = 0;
            recompute_keyboard();
        }
    }
    if (g_pad_obj && getenv("CTOAD_DUMP_PAD") && frame % 600 == 0) {
        const uint8_t *m = (const uint8_t *)(uintptr_t)(g_pad_obj - 0x98);
        LOG("[pad] mgr %llx 4e0=%u 4e4=%u 4e8=%u 548=%#x 54c..=%02x %02x %02x 56c=%02x\n", g_pad_obj - 0x98,
            *(uint32_t *)(m + 0x4e0), *(uint32_t *)(m + 0x4e4), *(uint32_t *)(m + 0x4e8), *(uint32_t *)(m + 0x548),
            m[0x54c], m[0x54d], m[0x54e], m[0x56c]);
        for (int i = 0; i < 9; i++) {
            const uint8_t *o = m + 0x98 + 0x48 * i;
            uint64_t player = *(uint64_t *)(m + 0x10 * i);
            LOG("[pad]  ctl%d id %#x style %#x btn %#x conn %d %d | player %llx [8]=%u\n", i, *(uint32_t *)(o + 8),
                *(uint32_t *)(o + 0xc), *(uint32_t *)(o + 0x14), o[0x44], o[0x45], player,
                player ? *(uint32_t *)(uintptr_t)(player + 8) : 0);
        }
    }
    extern void watch_arm(void);
    watch_arm();
    host_test_frame(frame);
    const char *spec = getenv("CTOAD_INPUT");
    if (!spec) return;
    static const char *const names[] = {"A", "B", "X", "Y", "LSTICK", "RSTICK", "L", "R", "ZL", "ZR", "PLUS",
                                        "MINUS", "LEFT", "UP", "RIGHT", "DOWN"};
    uint64_t b = 0;
    int32_t lx = 0, ly = 0, rx = 0, ry = 0;
    static char buf[16384];  // (long scripted sessions: the perf walk is ~4 KB)
    snprintf(buf, sizeof buf, "%s", spec);
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        unsigned long start = 0, len = 10;
        char name[32] = "";
        if (sscanf(tok, "%lu:%31[A-Z_0-9]:%lu", &start, name, &len) < 2) continue;
        if (frame < start || frame >= start + len) continue;
        if (!strcmp(name, "STICK_UP")) ly = 32767;
        else if (!strcmp(name, "STICK_DOWN")) ly = -32767;
        else if (!strcmp(name, "STICK_LEFT")) lx = -32767;
        else if (!strcmp(name, "STICK_RIGHT")) lx = 32767;
        else if (!strcmp(name, "RSTICK_UP")) ry = 32767;
        else if (!strcmp(name, "RSTICK_DOWN")) ry = -32767;
        else if (!strcmp(name, "RSTICK_LEFT")) rx = -32767;
        else if (!strcmp(name, "RSTICK_RIGHT")) rx = 32767;
        else if (!strncmp(name, "STICK_", 6) && name[6] >= '0' && name[6] <= '9') {
            double r = atoi(name + 6) * 3.14159265358979 / 180;
            lx = (int32_t)lround(cos(r) * 32767), ly = (int32_t)lround(sin(r) * 32767);
        }
        for (int i = 0; i < 16; i++) if (!strcmp(name, names[i])) b |= 1ull << i;
    }
    script_buttons = b;
    script_lx = lx;
    script_ly = ly;
    script_rx = rx;
    script_ry = ry;
}

extern bool menu_input_captured(void);  // runtime/ui/menu.mm: overlay menu or name entry up (it has the keys / pad)

// Buttons held right now (keyboard, gamepad, test script), independent of whether the game polls (movies).
// Captain Toad: the cursor aimed with the mouse isn't re-centred (owner 2026-12-06: it went to the middle, then back
// under the mouse) - the game re-centres it with the right stick's click (DrcAssistDirector::update:
// kp::isPadTriggerRightStick, the cursor always shown), so that click doesn't reach the game while the mouse aims it
// (the keyboard and mouse in use, or the cursor still where the mouse left it). Not in first person (the minecart).
// Plus re-centres it as well, but Plus also pauses: captain_toad.c ct_plus_trig answers no to that one check instead.
bool input_ct_no_recentre(int player) {
    extern bool ct_cursor_mouse_placed(int player);
    // (a touch on a handheld's screen is no mouse: the controller's re-centre works after it - owner 2026-12-17)
    if (!player && atomic_load(&touch_last)) return false;
    return ct_touch_mode() && !ct_first_person() &&
           ((player ? input_p2_kbm() : input_kbm_last()) || ct_cursor_mouse_placed(player));
}
static uint64_t ct_no_recentre(uint64_t b) {
    if (input_ct_no_recentre(0)) b &= ~(1ull << BIND_RSTICK);
    return b;
}
// The keyboard and mouse as player 2 (input_players.c)
uint64_t input_kbm_buttons(void) {
    if (menu_input_captured()) return 0;
    return (key_buttons | ct_mouse_buttons()) & ~(input_ct_no_recentre(1) ? 1ull << BIND_RSTICK : 0);
}
static int32_t clamp_axis(int32_t v);
void input_kbm_sticks(int32_t v[4], bool menu) {
    int32_t mrx = 0, mry = 0;
    mouse_stick(&mrx, &mry);  // (sampled even under a menu: its movement there is dropped, not saved up)
    mouse_wheel_stick(1, &mrx, &mry);  // (a wheel turned with the mouse, two players: its stick instead)
    v[0] = menu ? 0 : clamp_axis(key_lx), v[1] = menu ? 0 : clamp_axis(key_ly);
    v[2] = menu ? 0 : clamp_axis(key_rx + mrx), v[3] = menu ? 0 : clamp_axis(key_ry + mry);
}
uint64_t input_buttons_now(void) { return ct_no_recentre((menu_input_captured() ? 0 : player1_buttons()) | script_buttons); }

static int32_t clamp_axis(int32_t v) { return v > 32767 ? 32767 : v < -32767 ? -32767 : v; }

// Screenshot (Controls: "Screenshot"): the window's next picture (game, HUD and anything over it) saved as
// screenshots/Captain Toad <date> <time>.png in the game's folder. The present saves it (nvn/vulkan/device.c).
void input_screenshot(void) {
    extern char g_window_shot_request[256];
    if (g_window_shot_request[0]) return;  // (one waiting already)
    SDL_CreateDirectory("screenshots");
    time_t t = time(NULL);
    struct tm tm;
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char path[256];
    snprintf(path, sizeof path, "screenshots/Captain Toad %04d-%02d-%02d %02d-%02d-%02d.png", tm.tm_year + 1900,
             tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    for (int n = 2; n < 100 && SDL_GetPathInfo(path, NULL); n++)  // (two in one second)
        snprintf(path, sizeof path, "screenshots/Captain Toad %04d-%02d-%02d %02d-%02d-%02d (%d).png", tm.tm_year + 1900,
                 tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, n);
    snprintf(g_window_shot_request, sizeof g_window_shot_request, "%s", path);
    LOG("[input] screenshot: %s\n", path);
}

// NpadFullKeyState / NpadHandheldState / NpadJoy*State share this layout (0x28 bytes):
// {int64 sampling, u64 buttons, AnalogStick L {x,y}, AnalogStick R {x,y}, u32 attributes}
// nn::hid::SetNpadJoyHoldType: how single Joy-Cons are held (0 upright, 1 sideways) - the game sets it when its
// assist mode starts (SharedPlayDirector::setEnableSharedPlay) and reads single Joy-Cons by it
static atomic_int hold_type;
HLE_FUNC("_ZN2nn3hid18SetNpadJoyHoldTypeENS0_15NpadJoyHoldTypeE", hid_set_hold_type) {
    int t = (int)c->x[0];
    if (atomic_exchange(&hold_type, t) != t) LOG("[input] Joy-Con hold type: %s\n", t == 1 ? "sideways" : "upright");
}
static void fill_state_raw(Cpu *c);
// Captain Toad's assist mode: each player has "a Joy-Con" (hid_style_set) and the game reads it as one - for a sideways
// Joy-Con it turns the buttons and the stick around (al::NpadController::applyInput). The state is given as such a
// Joy-Con's own: player 1's left one sideways (its stick turned), player 2's right one upright (its buttons as they are).
static void joycon_sideways(uint8_t *s, bool right) {
    uint64_t b = *(uint64_t *)(s + 8), o = 0;
    #define M(from, to) if (b & (1ull << (from))) o |= 1ull << (to)
    int32_t x = *(int32_t *)(s + 16), y = *(int32_t *)(s + 20);
    if (!right) {
        // Player 1 (a left Joy-Con sideways: its stick moves Toad, its ▶ pulls up / throws a turnip, ◀ + stick looks
        // around): the left stick moves Toad, the right stick or the d-pad looks around (◀ held, the stick from them),
        // any of A / B / X / Y / L / R / ZL / ZR is ▶, + or - its -.
        int32_t rx = *(int32_t *)(s + 24), ry = *(int32_t *)(s + 28);
        if (b & (1ull << BTN_RIGHT)) rx = 32767;
        if (b & (1ull << BTN_LEFT)) rx = -32767;
        if (b & (1ull << BTN_UP)) ry = 32767;
        if (b & (1ull << BTN_DOWN)) ry = -32767;
        if ((int64_t)rx * rx + (int64_t)ry * ry > 6500ll * 6500) x = rx, y = ry, o |= 1ull << 13;  // (◀: Up)
        // (the minecart and the cannon aimed with player 2's cursor: B gets off - the game checks the B of Toad's
        // controller, PlayerKeyConfig::isPadTriggerCancel, the sideways Joy-Con's ▼ - player 1's or player 2's; owner
        // 2026-12-14)
        extern bool ct_shared_ride(void);
        extern uint64_t input_p2_buttons_now(void);
        const bool ride = ct_shared_ride();
        if (ride && ((b & (1ull << BTN_B)) || (input_p2_buttons_now() & (1ull << BTN_B)))) o |= 1ull << 12;  // (▼: Left)
        const int act[] = {BTN_A, BTN_B, BTN_X, BTN_Y, BTN_L, BTN_R, BTN_ZL, BTN_ZR};
        for (unsigned i = 0; i < sizeof act / sizeof *act; i++)
            if (!(ride && act[i] == BTN_B)) M(act[i], 15);  // (▶: Down)
        M(BTN_PLUS, 11); M(BTN_MINUS, 11); M(BTN_LSTICK, 4); M(BTN_RSTICK, 6);
        *(int32_t *)(s + 16) = y, *(int32_t *)(s + 20) = -x;       // (the game: x = -raw y, y = raw x)
    } else {  // (player 2's right Joy-Con is held upright - the game's assist mode screen: A throws, ZR touches)
        // Its one stick turns the camera: from a whole controller, both sticks and the d-pad (owner 2026-12-14) - the
        // one pushed furthest. The right stick is 0 while it moves the cursor (ZL held, input_players.c read_pad) and
        // already turned round by player 2's camera directions there; the left stick and the d-pad are turned here.
        int32_t rx = *(int32_t *)(s + 24), ry = *(int32_t *)(s + 28), dx = 0, dy = 0;
        if (b & (1ull << BTN_RIGHT)) dx = 32767;
        if (b & (1ull << BTN_LEFT)) dx = -32767;
        if (b & (1ull << BTN_UP)) dy = 32767;
        if (b & (1ull << BTN_DOWN)) dy = -32767;
        if (dx || dy) x = dx, y = dy;
        if (g_settings.p2_camera_invert_x != g_settings.camera_invert_x) x = -x;
        if (g_settings.p2_camera_invert_y != g_settings.camera_invert_y) y = -y;
        if ((int64_t)rx * rx + (int64_t)ry * ry > (int64_t)x * x + (int64_t)y * y) x = rx, y = ry;
        *(int32_t *)(s + 16) = x, *(int32_t *)(s + 20) = y;
        M(BTN_A, 0); M(BTN_B, 1); M(BTN_X, 2); M(BTN_Y, 3);
        // (the minecart and the cannon aimed with its cursor: the game throws on A or Y there - DrcAssistDirector::update,
        // its cursor launcher - not on ZR; ZR throws too, as the trigger the player has for it: owner 2026-12-14)
        extern bool ct_truck_cursor_riding(void);
        if (ct_truck_cursor_riding()) M(BTN_ZR, 0);
        M(BTN_L, 26); M(BTN_R, 27); M(BTN_ZL, 9); M(BTN_ZR, 9);    // SL, SR, ZR
        // (either stick's click its stick's: the game re-centres the cursor on it, or on +; R3 was R - owner 2026-12-14)
        M(BTN_PLUS, 10); M(BTN_MINUS, 10); M(BTN_LSTICK, 5); M(BTN_RSTICK, 5);
    }
    #undef M
    *(int32_t *)(s + 24) = *(int32_t *)(s + 16), *(int32_t *)(s + 28) = *(int32_t *)(s + 20);  // (either stick slot)
    *(uint64_t *)(s + 8) = o;
}
static void fill_state(Cpu *c) {
    uint8_t *s = (uint8_t *)(uintptr_t)c->x[0];
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[1];
    fill_state_raw(c);
    extern bool ct_shared_play(void);
    if (id <= 1 && atomic_load(&hold_type) == 1 && game_is_captain_toad() && ct_shared_play()) joycon_sideways(s, id == 1);
}
static void fill_state_raw(Cpu *c) {
    uint8_t *s = (uint8_t *)(uintptr_t)c->x[0];
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[1];
    memset(s, 0, 0x28);
    *(int64_t *)s = ++sampling;
    static int nlog;
    if (nlog < 6 && (sampling % 600) == 1) { nlog++; LOG("[input] GetNpadState id %#x lr %llx\n", id, c->x[30]); }
    if (id == 1) { input_p2_state(s, menu_input_captured()); return; }
    if (id != 0) return;  // Handheld and other players stay disconnected
    extern uint64_t g_watch_lo, g_watch_hi;
    if (id == 0 && !g_pad_obj) g_pad_obj = c->x[1] - 8;
    if (id == 0 && !g_watch_lo && getenv("CTOAD_WATCH_PAD")) {
        unsigned lo = 0x98 + 0x10, hi = 0x98 + 0x48;  // offsets from the controller manager
        sscanf(getenv("CTOAD_WATCH_PAD"), "%x,%x", &lo, &hi);
        g_watch_lo = c->x[1] - 8 - 0x98 + lo;
        g_watch_hi = c->x[1] - 8 - 0x98 + hi;
        LOG("[input] watching controller object %llx\n", c->x[1] - 8);
    }
    bool menu = menu_input_captured();  // the overlay menu / name entry has the controls (typing there isn't for the game)
    uint64_t b = ct_no_recentre((menu ? 0 : player1_buttons()) | script_buttons);
    {   // injected Plus: held for ~10 presented frames (the game polls several times per frame)
        extern uint64_t renderer_present_count(void);
        static uint64_t until;
        if (g_inject_plus > 0) { until = renderer_present_count() + 10; g_inject_plus = 0; }
        if (renderer_present_count() < until) b |= 1ull << BTN_PLUS;
    }
    // The screenshot (Controls: "Screenshot", #123): the window's next picture as a PNG.
    if (atomic_exchange(&shot_pad_pressed, false) | atomic_exchange(&shot_key_pressed, false)) input_screenshot();
    const int kb = !input_p2_kbm();  // (the keyboard and mouse player 2's: not here)
    int32_t lx = clamp_axis((menu ? 0 : kb * key_lx + pad_lx) + script_lx), ly = clamp_axis((menu ? 0 : kb * key_ly + pad_ly) + script_ly);
    int32_t dir_lx = lx, dir_ly = ly;  // (the stick-direction buttons below: the game's menus read them)
    int32_t mrx = 0, mry = 0;
    if (kb) mouse_stick(&mrx, &mry);  // (sampled even under a menu: its movement there is dropped, not saved up)
    if (kb) mouse_wheel_stick(0, &mrx, &mry);  // (a wheel turned with the mouse, two players: its stick instead)
    {   // CTOAD_LOG_MOUSE=1: the mouse's right stick as the game reads it
        static int lm = -1, n;
        if (lm < 0) lm = getenv("CTOAD_LOG_MOUSE") != NULL;
        if (lm && (mrx || mry) && n++ % 20 == 0) LOG("[input] mouse camera: right stick %d %d%s\n", mrx, mry, menu ? " (menu up: dropped)" : "");
    }
    int32_t prx = pad_rx, pry = pad_ry;
    if (!atomic_load(&stick_cursor_on)) rstick_bridge(&prx, &pry);  // (lone drops to the centre: rstick_note)
    int32_t rx = clamp_axis((menu ? 0 : kb * key_rx + prx + mrx) + script_rx);
    int32_t ry = clamp_axis((menu ? 0 : kb * key_ry + pry + mry) + script_ry);
    // stick directions also appear as buttons (bits 16-23)
    if (dir_lx < -16000) b |= 1ull << 16;
    if (dir_ly > 16000) b |= 1ull << 17;
    if (dir_lx > 16000) b |= 1ull << 18;
    if (dir_ly < -16000) b |= 1ull << 19;
    if (rx < -16000) b |= 1ull << 20;
    if (ry > 16000) b |= 1ull << 21;
    if (rx > 16000) b |= 1ull << 22;
    if (ry < -16000) b |= 1ull << 23;
    *(uint64_t *)(s + 8) = b;
    static uint64_t last_b;
    if (b != last_b && (getenv("CTOAD_INPUT") || getenv("CTOAD_HOST_INPUT")))
        LOG("[input] id %#x buttons %#llx (sampling %lld, lr %llx)\n", id, (unsigned long long)b, (long long)sampling, c->x[30]);
    last_b = b;
    *(int32_t *)(s + 16) = lx;
    *(int32_t *)(s + 20) = ly;
    *(int32_t *)(s + 24) = rx;
    *(int32_t *)(s + 28) = ry;
    // IsConnected; a pair of Joy-Cons also both halves (IsLeftConnected, IsRightConnected)
    *(uint32_t *)(s + 32) = atomic_load(&pad_style) == 4 ? 1u | 4u | 16u : 1u;
}

HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_16NpadFullKeyStateERKj", hid_state_fullkey) { fill_state(c); }

// The touch screen (Captain Toad: tapping enemies to stop them, moving platforms). With the mouse camera on, the left
// button held is one finger at the pointer, in the touch screen's 1280 x 720 pixels (origin top left) - the picture's
// place in the window as the game's menus see it (pointer_motion). In play and in the game's menus alike (they take
// touches: the button touched, not the one the cursor is on - the left button isn't A there). A touch starts inside
// the picture, not the click that focused the window,
// with no overlay menu up and the button bound to nothing; it lasts until the button is released.
// nn::hid::TouchScreenState<1>: {int64 sampling, int32 count, pad, TouchState {int64 delta time, u32 attributes
// (1 start, 2 end), int32 finger id, x, y, diameter x, diameter y, rotation angle, pad}}. CTOAD_LOG_TOUCH=1 logs it.
static bool touch_on;
static int32_t touch_finger;
static int64_t touch_sampling;
HLE_FUNC("_ZN2nn3hid21InitializeTouchScreenEv", hid_touch_init) { (void)c; LOG("[input] touch screen: the mouse's left button\n"); }
HLE_FUNC("_ZN2nn3hid19GetTouchScreenStateILm1EEEvPNS0_16TouchScreenStateIXT_EEE", hid_touch_state) {
    uint8_t *s = (uint8_t *)(uintptr_t)c->x[0];
    memset(s, 0, 0x38);
    *(int64_t *)s = ++touch_sampling;
    bool held = held_key(BIND_MOUSE_LEFT);
    static bool was_held;
    bool press = held && !was_held;
    was_held = held;
    if (press && getenv("CTOAD_LOG_TOUCH"))
        LOG("[input] left press: mode %d menu %d overlay %d bound %d outside %d seen %d\n", ct_touch_mode(), in_game_menu(),
            menu_input_captured(), mouse_code_bound(BIND_MOUSE_LEFT), atomic_load(&pointer_outside), atomic_load(&pointer_in_picture_ns) != 0);
    if (!held) touch_on = false;
    else if (press && ct_touch_mode() && !menu_input_captured() && !mouse_code_bound(BIND_MOUSE_LEFT) &&
             (host_test || plat_now_ns() - atomic_load(&window_focus_ns) > 300000000ull) && !atomic_load(&pointer_outside) &&
             atomic_load(&pointer_in_picture_ns) && !ct_click_throws()) {  // (ZR instead)
        touch_on = true;
        touch_finger++;
    }
    if (!touch_on) return;
    float x = atomic_load(&pointer_lx) + 640, y = 360 - atomic_load(&pointer_ly);
    *(int32_t *)(s + 8) = 1;
    uint8_t *t = s + 0x10;
    *(uint32_t *)(t + 8) = press ? 1 : 0;
    *(int32_t *)(t + 12) = touch_finger;
    *(int32_t *)(t + 16) = (int32_t)lroundf(fminf(fmaxf(x, 0), 1279));
    *(int32_t *)(t + 20) = (int32_t)lroundf(fminf(fmaxf(y, 0), 719));
    *(int32_t *)(t + 24) = *(int32_t *)(t + 28) = 15;  // (a fingertip's size)
    static int lg = -1;
    if (lg < 0) lg = getenv("CTOAD_LOG_TOUCH") != NULL;
    static unsigned n;
    if (lg && (press || n++ % 30 == 0)) LOG("[input] touch %s at %d, %d\n", press ? "starts" : "held", *(int32_t *)(t + 16), *(int32_t *)(t + 20));
}
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyDualStateERKj", hid_state_dual) { fill_state(c); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyLeftStateERKj", hid_state_left) { fill_state(c); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_17NpadHandheldStateERKj", hid_state_handheld) { fill_state(c); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_17NpadJoyRightStateERKj", hid_state_right) { fill_state(c); }

// GetNpadStates(State *out, int count, const NpadIdType &id) -> how many it wrote, newest first (Odyssey): the newest
// state only - each call has a new sampling number, so the game sees a fresh sample every poll.
static void fill_states(Cpu *c) {
    if ((int32_t)c->x[1] < 1) { c->x[0] = 0; return; }
    c->x[1] = c->x[2];
    fill_state(c);
    c->x[0] = 1;
}
HLE_FUNC("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadFullKeyStateEiRKj", hid_states_fullkey) { fill_states(c); }
HLE_FUNC("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyDualStateEiRKj", hid_states_dual) { fill_states(c); }
HLE_FUNC("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyLeftStateEiRKj", hid_states_left) { fill_states(c); }
HLE_FUNC("_ZN2nn3hid13GetNpadStatesEPNS0_17NpadHandheldStateEiRKj", hid_states_handheld) { fill_states(c); }
HLE_FUNC("_ZN2nn3hid13GetNpadStatesEPNS0_17NpadJoyRightStateEiRKj", hid_states_right) { fill_states(c); }

// ShowControllerSupport(ControllerSupportResultInfo *out, const ControllerSupportArg &) -> Result (Odyssey, at boot):
// the system's "connect a controller" applet, which our am service doesn't have (the game waited for it forever).
// Respect the requested player limit; assigning player 2 must not turn boot/single-player prompts into co-op.
HLE_FUNC("_ZN2nn3hid21ShowControllerSupportEPNS0_27ControllerSupportResultInfoERKNS0_20ControllerSupportArgE",
         hid_show_controller_support) {
    uint8_t *out = (uint8_t *)(uintptr_t)c->x[0];
    const uint8_t *arg = (const uint8_t *)(uintptr_t)c->x[1];
    // (two players asked for and none assigned: a window asks what player 2 plays with - owner 2026-12-12, ui/menu.mm
    // menu_p2_pick_run; cancelled, one player, as backing out of the Switch's applet)
    extern bool menu_p2_pick_run(void);
    if (!input_p2_id() && arg && (int8_t)arg[1] >= 2 && !arg[5] && menu_p2_pick_run()) {
        extern void input_p2_take(uint32_t id);
        uint32_t id = input_p2_choice(g_settings.p2_device, NULL);
        LOG("[input] ShowControllerSupport: two players - device %u (%s) chosen for player 2\n", id, g_settings.p2_device);
        input_p2_take(id);
        // (the event thread connects it at its next pass: waited for here - up to a second - as the Switch's applet
        // blocks the game too; answered at once, the game checked the controllers before player 2 was there, took the
        // assist mode for failed and went back to one player)
        uint64_t until = plat_now_ns() + 1000000000ull;
        while (!input_p2_id() && plat_now_ns() < until) plat_sleep_until_ns(plat_now_ns() + 5000000ull);
        LOG("[input] ShowControllerSupport: player 2 %s\n", input_p2_id() ? "connected" : "not connected after 1 s");
    }
    bool two = input_p2_id() && arg && (int8_t)arg[1] >= 2 && !arg[5];
    if (out) {
        memset(out, 0, 8);
        out[0] = two ? 2 : 1;
    }
    static int nlog;
    if (nlog++ < 8) LOG("[input] ShowControllerSupport: %d player(s), requested %d..%d, single %d\n",
        two ? 2 : 1, arg ? (int8_t)arg[0] : 0, arg ? (int8_t)arg[1] : 0, arg ? arg[5] : 0);
    c->x[0] = RES_OK;
}

// Player 1: a Pro Controller or a pair of Joy-Cons (note_style); the assigned player 2 controller: FullKey; no Handheld style.
HLE_FUNC("_ZN2nn3hid15GetNpadStyleSetERKj", hid_style_set) {
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[0];
    static int nlog;
    if (nlog++ < 4) LOG("[input] GetNpadStyleSet id %#x\n", id);
    if (nlog == 1) note_style();  // (a forced style with no controller yet)
    // (Captain Toad's assist mode: a Joy-Con each - (L) 8 for player 1, (R) 16 for player 2 - captain_toad.c ct_shared_play)
    extern bool ct_shared_play(void);
    if (game_is_captain_toad() && ct_shared_play()) { c->x[0] = id == 0 ? 8 : (id == 1 && input_p2_id()) ? 16 : 0; return; }
    c->x[0] = id == 0 ? atomic_load(&pad_style) : (id == 1 && input_p2_id()) ? 1 : 0; // no handheld controller
}

// BindNpadStyleSetUpdateEvent(id, SystemEventType*, clear mode): signaled once so the game sees a
// controller connected.
HLE_FUNC("_ZN2nn3hid27BindNpadStyleSetUpdateEventERKjPNS_2os15SystemEventTypeENS3_14EventClearModeE", hid_bind_style_event) {
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[0];
    uint32_t w, r;
    KEvent *ev = kernel_create_event_pair(&w, &r);
    pthread_mutex_lock(&g_klock);
    kernel_signal(ev);
    if (id == 1) for (unsigned i = 0; i < sizeof style_events / sizeof *style_events; i++)
        if (!style_events[i] || !handle_get(style_events[i])) { style_events[i] = w; break; }
    pthread_mutex_unlock(&g_klock);
    uint64_t clear_mode = c->x[2];
    c->x[0] = c->x[1];
    c->x[1] = r;
    c->x[2] = 0;
    c->x[3] = clear_mode;
    guest_call(c, guest_sym("_ZN2nn2os33AttachReadableHandleToSystemEventEPNS0_15SystemEventTypeEjbNS0_14EventClearModeE"));
    LOG("[input] style set update event bound\n");
}

// Vibration: the SDK's vibration node graph and sead's vibration thread stay recompiled and send the game's HD rumble -
// a low and a high band's amplitude for each device (left / right Joy-Con, or the two sides of a Pro Controller) -
// through the hid service (services/hid_set.c: SendVibrationValue(s)) to here: onto the gamepad's two motors, the
// stronger side per band (low band: the low-frequency motor). Sent again while it lasts, so a value runs 250 ms at most:
// a game that stops sending stops the rumble. Controls tab "Vibration" (`vibration` in settings.ini).
// A Switch 2 controller over Bluetooth (runtime/switch2.c, settings.ini `switch2`) takes the value itself instead: both
// bands' amplitude and frequency for each side, every value as the game sets it, played on its actuators at their 5 ms
// sample rate - the HD rumble as on the console. value: the VibrationValue (low amplitude, low frequency, high
// amplitude, high frequency).
void input_vibration(uint32_t handle, const float value[4]) {
    static float lo[2][2], hi[2][2];
    static float hd[2][2][4] = {{{0, 160, 0, 320}, {0, 160, 0, 320}}, {{0, 160, 0, 320}, {0, 160, 0, 320}}};
    static uint16_t last_l[2], last_h[2];
    static uint64_t last_ns[2];
    static int log = -1;  // CTOAD_LOG_RUMBLE=1: each change sent to the gamepad
    if (log < 0) log = getenv("CTOAD_LOG_RUMBLE") != NULL;
    int side = handle & 1;
    unsigned player = (handle >> 8) & 0xff;
    if (player > 1) return;
    // (each player's own: Accessibility > Player 1 / Player 2)
    const bool rumble_on = player ? g_settings.p2_rumble : g_settings.rumble;
    const int rumble_pct = player ? g_settings.p2_rumble_strength : g_settings.rumble_strength;
    float amp_low = value[0], amp_high = value[2];
    lo[player][side] = isfinite(amp_low) ? amp_low : 0, hi[player][side] = isfinite(amp_high) ? amp_high : 0;
    {   // (the DualSense RenHDrum drives - player 1's, or player 2's when player 1 has none: the game's own values on its
        // actuators - runtime/hle/renhdrum.c; SDL's rumble would fight it on the same controller)
        extern bool renhdrum_vibration(uint32_t id, int side, const float v[4]);
        if (renhdrum_vibration(player ? input_p2_id() : input_primary_id(), side, value)) return;
    }
    {   // (a Switch 2 controller over Bluetooth: the game's own values, both sides, as they come)
        uint32_t id = player == 1 ? input_p2_id() : input_primary_id();
        if (id && switch2_owns(id)) {
            float *o = hd[player][side];
            float strength = rumble_pct > 0 && rumble_pct <= 100 ? rumble_pct / 100.0f : 1.0f;
            if (!rumble_on) strength = 0;
            for (int b = 0; b < 2; b++) {
                float a = value[2 * b], f = value[2 * b + 1];
                o[2 * b] = isfinite(a) ? fminf(fmaxf(a, 0), 1) * strength : 0;
                o[2 * b + 1] = isfinite(f) && f > 0 ? f : b ? 320 : 160;  // (the bands' neutral frequencies)
            }
            if (log) LOG("[input] rumble player %u side %d: %.2f @ %.0f Hz, %.2f @ %.0f Hz (Switch 2 controller)\n", player + 1,
                         side, o[0], o[1], o[2], o[3]);
            switch2_rumble_hd(id, (const float (*)[4])hd[player]);
            return;
        }
    }
    float l = fmaxf(lo[player][0], lo[player][1]), h = fmaxf(hi[player][0], hi[player][1]);
    if (!rumble_on) l = h = 0;
    // (the Joy-Cons' actuators are strong: the game's amplitudes are mostly 0.02-0.2, which an Xbox-style gamepad's
    // motors barely turn at - small ones get a boost there, (a + a^0.4) / 2: 0.04 -> 0.2, 0.17 -> 0.37, 1 -> 1; below
    // 0.015, nothing. Not on controllers with HD rumble or voice coils - Switch Pro, Joy-Con, DualSense: they take the
    // game's amplitudes as on the Switch. Boosted there, the game's steady footstep rumble (~0.1 while walking) became
    // a constant strong buzz on a Pro Controller - owner, 2026-11-15)
    SDL_Gamepad *gp = pad;
    SDL_GamepadType gt = gp ? SDL_GetGamepadType(gp) : SDL_GAMEPAD_TYPE_UNKNOWN;
    bool fine = gt == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO || gt == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT ||
                gt == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT || gt == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR ||
                gt == SDL_GAMEPAD_TYPE_PS5;
    if (fine) {
        l = l < 0.015f ? 0 : fminf(l, 1);
        h = h < 0.015f ? 0 : fminf(h, 1);
    } else {
        l = l < 0.015f ? 0 : (fminf(l, 1) + powf(fminf(l, 1), 0.4f)) * 0.5f;
        h = h < 0.015f ? 0 : (fminf(h, 1) + powf(fminf(h, 1), 0.4f)) * 0.5f;
    }
    float strength = rumble_pct > 0 && rumble_pct <= 100 ? rumble_pct / 100.0f : 1.0f;
    l *= strength, h *= strength;
    uint16_t L = (uint16_t)(l * 65535.0f), H = (uint16_t)(h * 65535.0f);
    uint64_t now = plat_now_ns();
    if (L == last_l[player] && H == last_h[player] && (!(L | H) || now - last_ns[player] < 100000000ull)) return;
    last_l[player] = L, last_h[player] = H, last_ns[player] = now;
    if (log) LOG("[input] rumble player %u %.2f %.2f\n", player + 1, L / 65535.0, H / 65535.0);
    if (player == 1) { input_p2_rumble(L / 65535.0f, H / 65535.0f); return; }
    // (by its id, looked up now: the game's thread here, while the event thread may close `pad` when the controller is
    // unplugged - a closed gamepad's pointer was used)
    SDL_JoystickID id = (SDL_JoystickID)input_primary_id();
    SDL_Gamepad *p = id ? SDL_GetGamepadFromID(id) : NULL;
    if (p) SDL_RumbleGamepad(p, L, H, (L | H) ? 250 : 0);
}

HLE_FUNC("_ZN2nn3hid25InitializeVibrationDeviceERKNS0_21VibrationDeviceHandleE", hid_init_vibration) { (void)c; }
HLE_FUNC("_ZN2nn3hid25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", hid_vibration_handles) {
    uint32_t *out = (uint32_t *)(uintptr_t)c->x[0];
    int n = (int)c->x[1] < 2 ? (int)c->x[1] : 2;
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[2];
    for (int i = 0; i < n; i++) out[i] = (id & 0xFF) << 8 | (uint32_t)i | 0x03000000u;  // type, player, position
    c->x[0] = (uint64_t)n;
}
HLE_FUNC("_ZN2nn3hid22GetVibrationDeviceInfoEPNS0_19VibrationDeviceInfoERKNS0_21VibrationDeviceHandleE", hid_vibration_info) {
    uint32_t *info = (uint32_t *)(uintptr_t)c->x[0];
    uint32_t h = *(uint32_t *)(uintptr_t)c->x[1];
    info[0] = 1;        // VibrationDeviceType_LinearResonantActuator
    info[1] = h & 1;    // position: left / right
}
