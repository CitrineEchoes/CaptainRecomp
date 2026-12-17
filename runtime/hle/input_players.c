// A separately assigned second controller. SDL access stays on the event thread;
// guest HID reads consume atomic samples and cannot steal player one's pad.
#include <SDL3/SDL.h>
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "../input_players.h"
#include "../input_family.h"
#include "../input_bind.h"
#include "../settings.h"
#include "../rt.h"

static SDL_Gamepad *p2;
static atomic_uint connected, requested;
static atomic_bool request_pending;
static atomic_bool assigned;
static atomic_int family;
static atomic_uint_fast64_t buttons;
static atomic_int axes[4];
static atomic_int cam_x, cam_y;  // (its camera's way from a whole controller: input_p2_camera_stick)
static char reconnect_path[1024], reconnect_serial[256];
static SDL_GUID reconnect_guid;
static bool reconnect;
static atomic_uint rumble_low, rumble_high;
static atomic_bool rumble_pending;
// Captain Toad: player 2's touchpad moves its cursor (captain_toad.c ct_drc_diff_angle) as player 1's: the first
// finger's movement summed until taken; pressing it in is ZR (unless the touchpad button is bound), and so is a tap -
// a touch under 200 ms that moved under 3% of it, without pressing it in - for 80 ms (input.c's thresholds).
static atomic_bool tp_down, tp_clicked, has_touchpad;
static atomic_int tp_acc_x, tp_acc_y;  // (1/65536 of the touchpad)
static atomic_uint_fast64_t tp_tap_until;
static float tp_last_x, tp_last_y, tp_start_x, tp_start_y, tp_moved;
static uint64_t tp_start_ns;
// The controller player 2 would get if the game asks for two players and none is assigned (input.c
// ShowControllerSupport): the first connected one that isn't player 1's (nor a sensor-only device)
static atomic_uint candidate;
static atomic_int candidate_family;
// Which device is player 2's (owner 2026-12-10): settings.ini `p2_device`, chosen in the window the game's request for
// two players opens (ui/menu.mm menu_p2_pick_run, owner 2026-12-12; it was an Accessibility option).
// "auto": a controller that isn't player 1's; with only one controller, player 1 keeps what was used last - the
// keyboard and mouse or the controller - and player 2 gets the other. "keyboard": the keyboard and mouse, player 1 the
// controller. A controller: that one, also if it is the only one (player 1 the keyboard and mouse). One that isn't
// there: auto. Assigned when the game asks for a second player, and given back to player 1 once the game is back to one
// (ct_two_players), so alone every device plays, as ever.
static atomic_bool auto_assigned;   // (by the game's request: not a test's nor the start page's own)
static char chosen[sizeof g_settings.p2_device];  // (the setting it was assigned by)
extern void input_p2_motion_reset(bool accel, bool gyro);
extern void input_p2_motion_event(const SDL_GamepadSensorEvent *e);
extern void input_p2_style_changed(void);
extern void input_p2_test_primary(uint32_t id);
extern uint64_t renderer_present_count(void);
static atomic_uint test_ids[2];
bool input_p2_test_device(uint32_t id) { return id && (id == test_ids[0] || id == test_ids[1]); }

// Opt-in gameplay fixture: process-local virtual pads, never a physical device.
// P2 moves at frames 4000-4300; disconnect/reconnect at 5500/5700.
static bool virtual_sensors(void *u, bool on) { (void)u, (void)on; return true; }
static void test_frame(void) {
    static bool initialized, removed, restored;
    static SDL_Joystick *joystick;
    static SDL_VirtualJoystickDesc desc;
    static int enabled = -1;
    if (enabled < 0) enabled = getenv("CTOAD_P2_TEST") != NULL;
    // CTOAD_P2_VIRTUAL=1 (tests by hand, owner 2026-12-08): a virtual player 2, held still, for the game's two-player
    // modes - player 1 stays the player's own keyboard, mouse or controller
    static bool virtual_done;
    // (2: only there, unassigned - a controller for the p2_device setting to choose)
    if (!enabled && !virtual_done && getenv("CTOAD_P2_VIRTUAL") && atoi(getenv("CTOAD_P2_VIRTUAL"))) {
        virtual_done = true;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.vendor_id = 0x1209; desc.product_id = 3;
        desc.naxes = 6; desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.axis_mask = 0x3f; desc.button_mask = (1u << SDL_GAMEPAD_BUTTON_COUNT) - 1;
        desc.name = "Virtual player 2";
        static const SDL_VirtualJoystickSensorDesc sensors[2] = {{SDL_SENSOR_ACCEL, 200}, {SDL_SENSOR_GYRO, 200}};
        desc.nsensors = 2, desc.sensors = sensors;  // (CTOAD_P2_VIRTUAL_PUSH turns it too)
        desc.SetSensorsEnabled = virtual_sensors;
        test_ids[1] = SDL_AttachVirtualJoystick(&desc);
        joystick = test_ids[1] ? SDL_OpenJoystick(test_ids[1]) : NULL;
        if (test_ids[1] && atoi(getenv("CTOAD_P2_VIRTUAL")) == 1) input_p2_assign(test_ids[1]);
        LOG("[p2-test] virtual player 2: %u\n", (unsigned)test_ids[1]);
    }
    if (!enabled && virtual_done && joystick && getenv("CTOAD_P2_VIRTUAL_PUSH")) {
        // (CTOAD_P2_VIRTUAL_PUSH=<from>: for 30 frames the virtual player 2 holds L2 / ZL, pushes its right stick right
        // and turns - the cursor's ways)
        uint64_t f = renderer_present_count(), at = strtoull(getenv("CTOAD_P2_VIRTUAL_PUSH"), NULL, 10);
        bool on = f >= at && f < at + 30;
        SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, on ? 32767 : 0);
        SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_RIGHTX, on ? 30000 : 0);
        // (and turns: its gyro, 1 rad/s about the vertical axis while pushed - still otherwise, lying flat)
        static const float accel[3] = {0, SDL_STANDARD_GRAVITY, 0};
        float gyro[3] = {0, on ? 1.0f : 0, 0};
        Uint64 ts = SDL_GetTicksNS();
        SDL_SendJoystickVirtualSensorData(joystick, SDL_SENSOR_ACCEL, ts, accel, 3);
        SDL_SendJoystickVirtualSensorData(joystick, SDL_SENSOR_GYRO, ts, gyro, 3);
    }
    if (!enabled) return;
    if (!initialized) {
        initialized = true;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.vendor_id = 0x1209; desc.product_id = 1;
        desc.naxes = 6; desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.axis_mask = 0x3f; desc.button_mask = (1u << SDL_GAMEPAD_BUTTON_COUNT) - 1;
        desc.name = "Private test player 1";
        test_ids[0] = SDL_AttachVirtualJoystick(&desc);
        if (test_ids[0]) SDL_OpenGamepad(test_ids[0]);
        input_p2_test_primary(test_ids[0]);
        desc.product_id = 2; desc.name = "Private test player 2";
        test_ids[1] = SDL_AttachVirtualJoystick(&desc);
        joystick = SDL_OpenJoystick(test_ids[1]);
        input_p2_assign(test_ids[1]);
        LOG("[p2-test] virtual controllers %u/%u\n", (unsigned)test_ids[0], (unsigned)test_ids[1]);
    }
    uint64_t frame = renderer_present_count();
    if (!removed && frame >= 5500) {
        removed = true;
        if (joystick) SDL_CloseJoystick(joystick);
        joystick = NULL;
        SDL_DetachVirtualJoystick(test_ids[1]);
        LOG("[p2-test] secondary disconnected, primary %u\n", input_primary_id());
    }
    if (!restored && frame >= 5700) {
        restored = true;
        test_ids[1] = SDL_AttachVirtualJoystick(&desc);
        joystick = SDL_OpenJoystick(test_ids[1]);
        LOG("[p2-test] secondary reattached as %u, primary %u\n", (unsigned)test_ids[1], input_primary_id());
    }
    if (joystick) {
        bool camera_test = getenv("CTOAD_P2_CAMERA_TEST") != NULL;
        if (camera_test) {
            SDL_Gamepad *p1 = SDL_GetGamepadFromID(test_ids[0]);
            SDL_Joystick *main_stick = p1 ? SDL_GetGamepadJoystick(p1) : NULL;
            if (main_stick) SDL_SetJoystickVirtualAxis(main_stick, SDL_GAMEPAD_AXIS_RIGHTX,
                frame >= 4500 && frame < 4700 ? 20000 : frame >= 3800 && frame < 5000 ? 500 : 0);
            SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_RIGHTX,
                frame >= 4000 && frame < 4200 ? 24000 : frame >= 4500 && frame < 4700 ? -24000 : 0);
            SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_RIGHTY,
                frame >= 4300 && frame < 4400 ? -24000 : 0);
        }
        SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFTX,
            !camera_test && ((frame >= 4000 && frame < 4300) || (frame >= 5800 && frame < 6000)) ? 24000 : 0);
        SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_EAST,
            (frame >= 4050 && frame < 4110) || (frame >= 5850 && frame < 5890));
    }
}

uint32_t input_p2_id(void) { return atomic_load(&connected); }
bool input_p2_kbm(void) { return atomic_load(&connected) == INPUT_P2_KBM; }
bool input_p2_assigned(void) { return atomic_load(&assigned); }
int input_p2_family(void) {
    static int forced = -2;
    if (forced == -2) {
        const char *test = getenv("CTOAD_P2_PAD_TYPE");
        forced = !test ? -1 : !strcmp(test, "playstation") ? 2 : !strcmp(test, "xbox") ? 1 : 0;
    }
    return forced < 0 ? atomic_load(&family) : forced;
}
void input_p2_assign(uint32_t id) { atomic_store(&requested, id); atomic_store(&request_pending, true); }

static void clear_sample(void) {
    atomic_store(&buttons, 0);
    atomic_store(&tp_down, false), atomic_store(&tp_acc_x, 0), atomic_store(&tp_acc_y, 0), atomic_store(&tp_tap_until, 0);
    atomic_store(&rumble_pending, false);
    for (int i = 0; i < 4; i++) atomic_store(&axes[i], 0);
}

static void disconnect(void) {
    atomic_store(&connected, 0);
    clear_sample();
    if (p2) { SDL_RumbleGamepad(p2, 0, 0, 0); SDL_CloseGamepad(p2); p2 = NULL; }
    atomic_store(&has_touchpad, false);
    input_p2_motion_reset(false, false);
    input_p2_style_changed();
}
static void connect_kbm(void) {
    clear_sample();
    atomic_store(&family, 3);
    atomic_store(&assigned, true);
    atomic_store(&connected, INPUT_P2_KBM);
    LOG("[p2] the keyboard and mouse are player 2's\n");
    input_p2_style_changed();
}
static int same_before(const SDL_JoystickID *ids, int i, SDL_GUID g) {  // (how many of the same model come before it)
    int k = 0;
    for (int j = 0; j < i; j++) {
        SDL_GUID o = SDL_GetGamepadGUIDForID(ids[j]);
        k += !memcmp(&o, &g, sizeof g);
    }
    return k;
}
void input_p2_pad_choice(uint32_t id, char *out, size_t n) {
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    snprintf(out, n, "auto");
    for (int i = 0; i < count; i++)
        if (ids[i] == id) {
            SDL_GUID g = SDL_GetGamepadGUIDForID(id);
            char s[40];
            SDL_GUIDToString(g, s, sizeof s);
            snprintf(out, n, "%s:%d", s, same_before(ids, i, g));
        }
    SDL_free(ids);
}
uint32_t input_p2_choice(const char *choice, bool *found) {
    extern bool input_kbm_last(void), input_touch_last(void);
    int n = 0;
    uint32_t primary = input_primary_id(), id = 0, other = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    if (!strcmp(choice, "keyboard")) id = n ? INPUT_P2_KBM : 0;
    else if (strcmp(choice, "auto"))
        for (int i = 0; i < n && !id; i++) {
            SDL_GUID g = SDL_GetGamepadGUIDForID(ids[i]);
            char s[40], full[60];
            SDL_GUIDToString(g, s, sizeof s);
            snprintf(full, sizeof full, "%s:%d", s, same_before(ids, i, g));
            if (!strcmp(full, choice)) id = ids[i];
        }
    if (found) *found = id != 0;
    for (int i = 0; i < n && !other; i++) if (ids[i] != primary) other = ids[i];
    if (!id) id = other ? other : n ? (input_kbm_last() && !input_touch_last() ? primary : INPUT_P2_KBM) : 0;
    SDL_free(ids);
    return id;
}
bool input_p2_takes_primary(void) {
    uint32_t id = atomic_load(&connected), p = input_primary_id();
    return id ? id != INPUT_P2_KBM && !p : p && atomic_load(&candidate) == p;
}

static void connect_pad(SDL_JoystickID id) {
    SDL_Gamepad *p = SDL_OpenGamepad(id);
    if (!p) return;
    p2 = p;
    atomic_store(&family, input_controller_family(p));
    clear_sample();
    reconnect_guid = SDL_GetGamepadGUIDForID(id);
    const char *path = SDL_GetGamepadPath(p), *serial = SDL_GetGamepadSerial(p);
    snprintf(reconnect_path, sizeof reconnect_path, "%s", path ? path : "");
    snprintf(reconnect_serial, sizeof reconnect_serial, "%s", serial ? serial : "");
    reconnect = true;
    atomic_store(&assigned, true);
    atomic_store(&connected, id);
    SDL_SetGamepadPlayerIndex(p, 1);
    LOG("[p2] controller assigned: %s (SDL %u)\n", SDL_GetGamepadName(p), id);
    bool a = SDL_GamepadHasSensor(p, SDL_SENSOR_ACCEL) && SDL_SetGamepadSensorEnabled(p, SDL_SENSOR_ACCEL, true);
    bool g = SDL_GamepadHasSensor(p, SDL_SENSOR_GYRO) && SDL_SetGamepadSensorEnabled(p, SDL_SENSOR_GYRO, true);
    input_p2_motion_reset(a, g);
    atomic_store(&has_touchpad, SDL_GetNumGamepadTouchpads(p) > 0);
    input_p2_style_changed();
}

static _Atomic bool stick_on;  // (its stick cursor: input_p2_stick_cursor)
static _Atomic int stick_x, stick_y;
static void read_pad(void) {
    if (!p2) return;
    uint32_t host = 0;
    for (int i = 0; i < SDL_GAMEPAD_BUTTON_COUNT; i++)
        if (SDL_GetGamepadButton(p2, (SDL_GamepadButton)i)) host |= 1u << i;
    if (SDL_GetGamepadAxis(p2, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000) host |= 1u << PADB_LTRIGGER;
    if (SDL_GetGamepadAxis(p2, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000) host |= 1u << PADB_RTRIGGER;
    uint64_t b = 0;
    bool tp_bound = false;
    for (int i = 0; i < BIND_PAD_COUNT; i++) {
        if (g_bind_pad[i] >= 0 && g_bind_pad[i] < PADB_HOST_COUNT && (host >> g_bind_pad[i] & 1)) b |= 1ull << i;
        tp_bound |= g_bind_pad[i] == SDL_GAMEPAD_BUTTON_TOUCHPAD;
    }
    extern int input_p2_aim(void);
    const int aim = game_is_captain_toad() ? input_p2_aim() : -1;
    if (host >> SDL_GAMEPAD_BUTTON_TOUCHPAD & 1) {  // (pressed in: ZR, the touch at its cursor - not with the stick's)
        atomic_store(&tp_clicked, true);
        if (game_is_captain_toad() && g_settings.touchpad_cursor && !tp_bound && aim != 1) b |= 1ull << BIND_ZR;
    }
    // (the stick cursor - Player 2 > "Move the cursor with": ZL held, the right stick moves the cursor; the left
    // stick's click is the game's ZL then, as player 1's: input.c recompute_pad)
    bool sc = false;
    if (aim == 1) {
        bool l3 = b >> BIND_LSTICK & 1;
        sc = b >> BIND_ZL & 1;
        b &= ~(1ull << BIND_ZL | 1ull << BIND_LSTICK);
        if (l3) b |= 1ull << BIND_ZL;
    }
    atomic_store(&stick_on, sc);
    {   // (Back and Start held back for the menu's shortcut: runtime/ui/menu.mm)
        extern uint64_t menu_middle_buttons(int player, uint64_t b, uint64_t back, uint64_t start);
        uint64_t back = 0, start = 0;
        for (int i = 0; i < BIND_PAD_COUNT; i++)
            back |= (uint64_t)(g_bind_pad[i] == SDL_GAMEPAD_BUTTON_BACK) << i,
            start |= (uint64_t)(g_bind_pad[i] == SDL_GAMEPAD_BUTTON_START) << i;
        b = menu_middle_buttons(1, b, back, start);
    }
    atomic_store(&buttons, b);
    float cam[2] = {0, 0};  // (both sticks and the d-pad, the one pushed furthest: input_p2_camera_stick)
    for (int pair = 0; pair < 2; pair++) {
        float x = SDL_GetGamepadAxis(p2, (SDL_GamepadAxis)(pair * 2)) / 32767.0f;
        float y = -SDL_GetGamepadAxis(p2, (SDL_GamepadAxis)(pair * 2 + 1)) / 32767.0f;
        stick_shape(&x, &y, pair == 1);
        if (!(pair == 1 && sc) && x * x + y * y > cam[0] * cam[0] + cam[1] * cam[1]) cam[0] = x, cam[1] = y;
        if (pair == 1) {
            atomic_store(&stick_x, (int)lroundf(fmaxf(-1, fminf(x, 1)) * 32767));
            atomic_store(&stick_y, (int)lroundf(fmaxf(-1, fminf(y, 1)) * 32767));
            if (sc) x = y = 0;  // (the stick moves the cursor, not the camera)
            // (player 2's camera directions, Accessibility > Player 2: the game has one setting for both players -
            // player 1's, hle/captain_toad.c stage_control - so this stick turns round where they differ)
            if (g_settings.p2_camera_invert_x != g_settings.camera_invert_x) x = -x;
            if (g_settings.p2_camera_invert_y != g_settings.camera_invert_y) y = -y;
        }
        atomic_store(&axes[pair * 2], (int)lroundf(fmaxf(-1, fminf(x, 1)) * 32767));
        atomic_store(&axes[pair * 2 + 1], (int)lroundf(fmaxf(-1, fminf(y, 1)) * 32767));
    }
    {
        float dx = (float)SDL_GetGamepadButton(p2, SDL_GAMEPAD_BUTTON_DPAD_RIGHT) - SDL_GetGamepadButton(p2, SDL_GAMEPAD_BUTTON_DPAD_LEFT);
        float dy = (float)SDL_GetGamepadButton(p2, SDL_GAMEPAD_BUTTON_DPAD_UP) - SDL_GetGamepadButton(p2, SDL_GAMEPAD_BUTTON_DPAD_DOWN);
        if (dx || dy) cam[0] = dx, cam[1] = dy;
        if (g_settings.p2_camera_invert_x) cam[0] = -cam[0];  // (player 2's own camera directions, Accessibility)
        if (g_settings.p2_camera_invert_y) cam[1] = -cam[1];
        atomic_store(&cam_x, (int)lroundf(fmaxf(-1, fminf(cam[0], 1)) * 32767));
        atomic_store(&cam_y, (int)lroundf(fmaxf(-1, fminf(cam[1], 1)) * 32767));
    }
}
// Player 2's camera from a whole controller - both sticks (the right one not while it moves the cursor) and the d-pad,
// the one pushed furthest, turned by its own camera directions; -1..1, up +. For the assist mode's minecart and cannon,
// whose first-person camera the game turns with player 1's stick only (captain_toad.c subjective_update)
bool input_p2_camera_stick(float *x, float *y) {
    *x = atomic_load(&cam_x) / 32767.0f, *y = atomic_load(&cam_y) / 32767.0f;
    return input_p2_id() && input_p2_id() != INPUT_P2_KBM && (*x || *y);
}

void input_p2_service(uint32_t primary) {
    test_frame();
    {   // (the candidate, at most 4 times a second)
        static uint64_t last;
        uint64_t now = plat_now_ns();
        if (now - last > 250000000ull) {
            last = now;
            uint32_t cand = atomic_load(&assigned) ? 0 : input_p2_choice(g_settings.p2_device, NULL);
            if (cand != atomic_load(&candidate))
                atomic_store(&candidate_family, cand == INPUT_P2_KBM ? 3 : cand ? input_family_of_id(cand) : 0);
            atomic_store(&candidate, cand);
            // (another device chosen meanwhile; or the game back to one player for a second - five, if it never got to
            // two: player 1 has every device again)
            extern bool ct_two_players(void);
            static uint64_t two_ns;
            static bool two_seen;
            if (!atomic_load(&auto_assigned)) two_ns = now, two_seen = false;
            else if (ct_two_players()) two_ns = now, two_seen = true;
            if (atomic_load(&auto_assigned) && !atomic_load(&request_pending)) {
                if (now - two_ns > (two_seen ? 1000000000ull : 5000000000ull)) {
                    LOG("[p2] the game is back to one player\n");
                    atomic_store(&auto_assigned, false);
                    input_p2_assign(0);
                } else if (strcmp(chosen, g_settings.p2_device)) {
                    uint32_t id = input_p2_choice(g_settings.p2_device, NULL);
                    snprintf(chosen, sizeof chosen, "%s", g_settings.p2_device);
                    if (id && id != atomic_load(&connected)) input_p2_assign(id);
                }
            }
        }
    }
    if (atomic_exchange(&request_pending, false)) {
        uint32_t id = atomic_load(&requested);
        atomic_store(&assigned, false);
        reconnect = false;
        disconnect();
        if (id == INPUT_P2_KBM) { input_primary_fill(); connect_kbm(); }
        else if (id) { input_primary_leave(id); connect_pad(id); }
        else input_primary_fill();
        primary = input_primary_id();
    }
    if (p2 && !SDL_GamepadConnected(p2)) disconnect();
    if (!p2 && reconnect) {
        int n = 0;
        SDL_JoystickID *ids = SDL_GetGamepads(&n);
        SDL_JoystickID match = 0;
        for (int i = 0; i < n; i++) {
            if (ids[i] == primary) continue;
            SDL_GUID guid = SDL_GetGamepadGUIDForID(ids[i]);
            if (memcmp(&guid, &reconnect_guid, sizeof guid)) continue;
            SDL_Gamepad *p = SDL_GetGamepadFromID(ids[i]);
            const char *serial = p ? SDL_GetGamepadSerial(p) : NULL;
            const char *path = SDL_GetGamepadPathForID(ids[i]);
            if (reconnect_serial[0] ? (!serial || strcmp(serial, reconnect_serial)) :
                (reconnect_path[0] && (!path || strcmp(path, reconnect_path)))) continue;
            if (match) { match = 0; break; } // ambiguous: let the player choose again
            match = ids[i];
        }
        SDL_free(ids);
        if (match) connect_pad(match);
    }
    read_pad();
    if (p2 && atomic_exchange(&rumble_pending, false))
        SDL_RumbleGamepad(p2, (Uint16)atomic_load(&rumble_low), (Uint16)atomic_load(&rumble_high), 250);
}

static void touchpad_event(const SDL_Event *e) {
    if (!g_settings.touchpad_cursor) { atomic_store(&tp_down, false); return; }
    if (e->gtouchpad.touchpad != 0 || e->gtouchpad.finger != 0) return;
    float x = e->gtouchpad.x, y = e->gtouchpad.y;
    if (atomic_load(&tp_down)) tp_moved = fmaxf(tp_moved, fmaxf(fabsf(x - tp_start_x), fabsf(y - tp_start_y)));
    if (e->type == SDL_EVENT_GAMEPAD_TOUCHPAD_UP) {
        uint64_t now = plat_now_ns();
        if (atomic_exchange(&tp_down, false) && !atomic_load(&tp_clicked) && tp_moved < 0.03f && now - tp_start_ns < 200000000ull &&
            game_is_captain_toad())
            atomic_store(&tp_tap_until, now + 80000000ull);
        return;
    }
    if (e->type == SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION && atomic_load(&tp_down)) {
        atomic_fetch_add(&tp_acc_x, (int)lroundf((x - tp_last_x) * 65536));
        atomic_fetch_add(&tp_acc_y, (int)lroundf((y - tp_last_y) * 65536));
    }
    if (e->type == SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN) {
        atomic_store(&tp_down, true);
        tp_start_x = x, tp_start_y = y, tp_moved = 0, tp_start_ns = plat_now_ns();
        atomic_store(&tp_clicked, p2 && SDL_GetGamepadButton(p2, SDL_GAMEPAD_BUTTON_TOUCHPAD));
    }
    tp_last_x = x, tp_last_y = y;
}
// Player 2's stick cursor's movement since the last call (as input.c input_ct_stick_cursor), false when ZL isn't held
bool input_p2_stick_cursor(float *dx, float *dy) {
    static uint64_t last;
    uint64_t now = plat_now_ns();
    float dt = last ? fminf(0.05f, (now - last) / 1e9f) : 0;
    last = now;
    *dx = *dy = 0;
    if (!atomic_load(&stick_on) || !input_p2_id()) return false;
    float x = atomic_load(&stick_x) / 32767.0f, y = atomic_load(&stick_y) / 32767.0f, m = hypotf(x, y);
    const float speed = 0.9f;  // (screen widths a second)
    *dx = x * m * speed * dt, *dy = y * m * speed * dt * (16.0f / 9.0f);
    return true;
}
bool input_p2_has_touchpad(void) { return atomic_load(&has_touchpad); }
// Player 2's touchpad: the movement since the last call (its width / height) and whether a finger is on it
bool input_p2_touchpad(float *dx, float *dy) {
    *dx = atomic_exchange(&tp_acc_x, 0) / 65536.0f, *dy = atomic_exchange(&tp_acc_y, 0) / 65536.0f;
    return atomic_load(&tp_down);
}
// Player 2 has something to aim its cursor with: any controller (its stick, at least) or the mouse
bool input_p2_cursor_aimable(void) {
    extern bool input_p2_gyro(void);
    return input_p2_kbm() || input_p2_id();  // (its gyro, its touchpad or its stick: input_p2_aim)
}
uint32_t input_p2_candidate(void) { return atomic_load(&candidate); }
// The game asks for a second player (input.c ShowControllerSupport): the device chosen in its window becomes it
void input_p2_take(uint32_t id) {
    if (!id) return;
    snprintf(chosen, sizeof chosen, "%s", g_settings.p2_device);
    input_p2_assign(id);
    atomic_store(&auto_assigned, true);
}
// A finger is on player 2's touchpad, or was a moment ago (input.c touchpad_owns_mouse)
static atomic_uint_fast64_t tp_touch_ns;
bool input_p2_touching(void) { return plat_now_ns() - atomic_load(&tp_touch_ns) < 250000000ull; }
int input_p2_candidate_family(void) { return atomic_load(&candidate_family); }

bool input_p2_event(const SDL_Event *e) {
    uint32_t id = atomic_load(&connected);
    if (!id) return false;
    if (e->type == SDL_EVENT_GAMEPAD_SENSOR_UPDATE && e->gsensor.which == id) { input_p2_motion_event(&e->gsensor); return true; }
    if ((e->type == SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN || e->type == SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION ||
         e->type == SDL_EVENT_GAMEPAD_TOUCHPAD_UP) && e->gtouchpad.which == id) {
        atomic_store(&tp_touch_ns, plat_now_ns());
        touchpad_event(e);
        return true;
    }
    bool ours = (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e->type == SDL_EVENT_GAMEPAD_BUTTON_UP) ? e->gbutton.which == id :
                e->type == SDL_EVENT_GAMEPAD_AXIS_MOTION ? e->gaxis.which == id : false;
    if (ours) read_pad();
    return ours;
}


uint64_t input_p2_buttons_now(void) {  // (its game buttons held: captain_toad.c held_feel)
    extern uint64_t input_kbm_buttons(void);
    if (input_p2_kbm()) return input_kbm_buttons();
    uint64_t tap = atomic_load(&tp_tap_until);
    return !input_p2_id() ? 0 : atomic_load(&buttons) | (tap && plat_now_ns() < tap ? 1ull << BIND_ZR : 0);
}
bool input_p2_state(void *state, bool menu) {
    if (!input_p2_id()) return false;
    uint8_t *s = state;
    uint64_t b = menu ? 0 : atomic_load(&buttons);
    uint64_t tap = atomic_load(&tp_tap_until);
    if (!menu && tap && plat_now_ns() < tap) b |= 1ull << BIND_ZR;  // (a tap on its touchpad)
    int ax[4];
    for (int i = 0; i < 4; i++) ax[i] = menu ? 0 : atomic_load(&axes[i]);
    if (input_p2_kbm()) {
        extern uint64_t input_kbm_buttons(void);
        extern void input_kbm_sticks(int32_t v[4], bool menu);
        b = menu ? 0 : input_kbm_buttons();
        input_kbm_sticks(ax, menu);
    }
    memcpy(s + 16, ax, sizeof ax);
    // nn::hid direction bits are L: left/up/right/down, R: left/up/right/down.
    for (int pair = 0; pair < 2; pair++) {
        int x = ax[pair * 2], y = ax[pair * 2 + 1];
        if (x < -16000) b |= 1ull << (16 + pair * 4);
        if (y > 16000) b |= 1ull << (17 + pair * 4);
        if (x > 16000) b |= 1ull << (18 + pair * 4);
        if (y < -16000) b |= 1ull << (19 + pair * 4);
    }
    memcpy(s + 8, &b, 8);
    uint32_t attr = 1;
    memcpy(s + 32, &attr, 4);
    if (getenv("CTOAD_P2_TRACE")) {
        static uint64_t last;
        if (b != last) LOG("[p2] HID buttons %#llx, left %d %d, menu %d\n", (unsigned long long)b,
            ax[0], ax[1], menu);
        last = b;
    }
    return true;
}

void input_p2_rumble(float low, float high) {
    atomic_store(&rumble_low, (unsigned)lroundf(fminf(fmaxf(low, 0), 1) * 65535));
    atomic_store(&rumble_high, (unsigned)lroundf(fminf(fmaxf(high, 0), 1) * 65535));
    atomic_store(&rumble_pending, true);
}
