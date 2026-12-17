// Captain Toad: Treasure Tracker 1.4 (main build 8f75c9b8b7ff69d9) and 1.4.2 (ct_at): the runtime's hooks for it (main.c ct_boot).
// Found through the main module's own symbols, so nothing here is an address: a missing symbol leaves its hook off.
#include <SDL3/SDL.h>
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../rt.h"
#include "../settings.h"
#include "../input_bind.h"
#include "renhdrum_ct.h"

// The fixed places in main below are written as 1.4's (offsets from its base). 1.4.2 (build 41eae379c103e9a5, 2026-03)
// is the same program but for 9 functions (8 of the amiibo's), so most are where they were; those that moved are here,
// each checked against both programs (the code or the string there). A new fixed place from 0x250550 on in the text, or
// in the read-only data, may need its line; the data and bss did not move.
static uint32_t ct_at(uint32_t off) {
    static const uint32_t v142[][2] = {
        {0x27dd90, 0x27ddb0},
        {0x2a4db0, 0x2a4dd0},
        {0x2e2310, 0x2e2330},
        {0x2e2370, 0x2e2390},
        {0x40e130, 0x40e090},
        {0x4109e0, 0x410940},
        {0xce64d9, 0xce64b9},
        {0xce7950, 0xce7930},
        {0xce7c21, 0xce7c01},
        {0xce7c26, 0xce7c06},
        {0xcec41c, 0xcec3fc},
        {0xcef387, 0xcef3bb},
        {0xcef41c, 0xcef450},
        {0xd07731, 0xd076f3},
        {0xd13ac6, 0xd13a88},
        {0xd1539d, 0xd1535f},
        {0xd16b58, 0xd16b18},
        {0xd16d60, 0xd16d20},
        {0xd16d80, 0xd16d40},
        {0xd16eb0, 0xd16e70},
    };
    if (!g_game_version || strcmp(g_game_version, "1.4.2")) return off;
    for (unsigned i = 0; i < sizeof v142 / sizeof *v142; i++)
        if (v142[i][0] == off) return v142[i][1];
    return off;
}

// The mouse camera. The game's camera is CameraPoserKinopioBrigade: calcBaseAngle (called from its update, which is
// virtual) reads the right stick (kp::tryGetKinopioCameraInputStickDir) and turns ONE axis a frame - the larger one -
// by tilt x 1 (or 1.5) degrees: yaw +0xf4, pitch +0xf0 (kept so +0x100 + it stays within +0xe8 .. +0xec). The picture
// follows those targets by at most 1 (or 3) degrees a frame (convergeBaseAngle: yaw shown +0xfc, pitch shown +0xf8).
// The mouse through that stick was jerky: one axis at a time, a capped speed, a threshold. Here each camera update
// takes the mouse's movement since the last (input.c input_mouse_direct: speed, inversion, smoothing from Controls)
// as degrees and adds it to the targets and to what is shown alike, so the camera turns exactly as far as the mouse
// went, both axes together, at once. It does so only where the stick would turn the camera: the update before left
// +0x23c set (calcBaseAngle clears it while a player holds A, B, Y or ZR, as the game's stick rule), with a target.
// The game's own reversed axes (al::CameraFlagCtrl: H at +0, V at +1; the poser's +0x88 -> +0x18) and the poser's
// mirrored flag (+0x17d) apply as they do to the stick. CTOAD_MOUSE_DIRECT=0: the mouse is the right stick instead.
// CTOAD_LOG_CAMERA=1 logs the angles.
static GuestFn original_brigade_update;
static bool guest_ptr(uint64_t p, uint64_t size) { return p >= GUEST_LO && p < GUEST_HI - size; }
// The wheel's and the touchpad's two-finger zoom (input.c ct_wheel_turn, ct_scroll_turn; owner 2026-12-05: smooth and at
// once, like a document's), on the camera's field of view (al::CameraPoser +0x48, vertical, degrees: what the game's
// own zoom on X eases towards, CameraPoserKinopioBrigade::getFovyByZoomMode). Its range is the game's own, not one
// laid on top of X's: the tangent of the field of view from 0.3 to 1.3 times the game's widest one (zoomed out, mode
// +0x19c 0: noted while the game is there), 12% a notch, eased over ~60 ms. X (the game's zoom, a changed mode) hands
// the view back to the game: its steps are the game's, as they were. The wheel's view is laid over the game's value
// after each update and the game's put back before the next, so the game's easing goes on as it would. A new level's
// camera begins with the game's view. CTOAD_CT_WHEEL_ZOOM=0 turns it off.
static float zoom_target, zoom_shown = -1, zoom_game_fovy, zoom_out_tan;  // (target / shown: tangents over zoom_out_tan)
static bool zoom_laid, zoom_game = true;  // (zoom_game: the game's view, no wheel's)
static int zoom_mode = -1;
static uint64_t zoom_poser, zoom_ns;
static float zoom_wheel;  // (the turn taken before the update)
static void wheel_zoom_before(uint64_t self) {
    extern float input_ct_wheel_take(void);
    static int on = -1;
    if (on < 0) on = !getenv("CTOAD_CT_WHEEL_ZOOM") || atoi(getenv("CTOAD_CT_WHEEL_ZOOM")) != 0;
    float *fovy = (float *)(uintptr_t)(self + 0x48);
    if (zoom_laid && self == zoom_poser) *fovy = zoom_game_fovy;  // (the game's own value back)
    zoom_laid = false;
    if (self != zoom_poser) zoom_poser = self, zoom_game = true, zoom_out_tan = 0, zoom_mode = -1, zoom_ns = 0, zoom_shown = -1;
    zoom_wheel = on ? input_ct_wheel_take() : 0;
}
static void wheel_zoom_after(uint64_t self) {
    uint64_t now = plat_now_ns();
    float dt = zoom_ns ? (now - zoom_ns) / 1e9f : 0;
    zoom_ns = now;
    if (dt > 0.1f) dt = 0.1f;
    float *fovy = (float *)(uintptr_t)(self + 0x48), g = *fovy;
    int mode = *(int32_t *)(uintptr_t)(self + 0x19c);
    if (!(g > 1 && g < 170)) return;
    float tg = tanf(g * (float)M_PI / 360);
    if (mode == 0 && tg > zoom_out_tan) zoom_out_tan = tg;  // (zoomed out: the game's widest view)
    if (!zoom_out_tan) zoom_out_tan = tg;
    float game = tg / zoom_out_tan;  // (the game's view, in the same units)
    if (zoom_shown < 0) zoom_shown = zoom_target = game;  // (a new level's camera: the game's view)
    if (zoom_mode >= 0 && mode != zoom_mode) zoom_game = true, zoom_target = game;  // (X: the game's steps again)
    zoom_mode = mode;
    if (zoom_wheel) {
        if (zoom_game) zoom_game = false, zoom_target = zoom_shown = game;
        zoom_target *= powf(1.12f, -zoom_wheel);
        zoom_target = zoom_target < 0.3f ? 0.3f : zoom_target > 1.3f ? 1.3f : zoom_target;
    }
    if (zoom_game) zoom_target = game;
    if (zoom_game && !zoom_laid && fabsf(zoom_shown - game) < 0.0005f) { zoom_shown = game; return; }
    zoom_shown += (zoom_target - zoom_shown) * (1 - expf(-dt / 0.06f));
    if (fabsf(zoom_shown - zoom_target) < 0.0005f) zoom_shown = zoom_target;
    if (zoom_game && zoom_shown == game) return;  // (back on the game's view: left alone)
    zoom_game_fovy = g, zoom_laid = true;
    *fovy = 2 * atanf(zoom_shown * zoom_out_tan) * 180 / (float)M_PI;
    static int lg = -1;
    if (lg < 0) lg = getenv("CTOAD_LOG_CAMERA") != NULL;
    static unsigned n;
    if (lg && n++ % 30 == 0)
        LOG("[ct-camera] wheel zoom %.3f (to %.3f%s): fov %.2f -> %.2f\n", zoom_shown, zoom_target, zoom_game ? ", the game's" : "", g, *fovy);
}
// Two players: who turns the camera, for the game's coloured frame (StageSceneLayout::exeWait shows EdgeGlowParts in
// Color_P1 / Color_P2 from al::CameraDirector +0x64, the OR of each CameraPoseUpdater's +0x188, which exeActive takes
// from the poser's +0xa8 - set by CameraPoserKinopioBrigade::calcBaseAngle and CameraPoserSubjective::update, after
// their own clear, to 2 when player 1's stick turned it, 4 player 2's). The mouse and the camera keys turn it here,
// not through the stick: the same bit, after the game's update (owner 2026-12-14: no frame with the mouse). With two
// players only: with one, +0xa8 also starts the camera's turning sound, left as it was.
static void mark_camera_turner(uint64_t poser) {
    extern bool ct_two_players(void), input_p2_kbm(void);
    if (!ct_two_players() || !guest_ptr(poser, 0xb0)) return;
    *(uint32_t *)(uintptr_t)(poser + 0xa8) |= input_p2_kbm() ? 4u : 2u;  // (the mouse and keys: player 2's or player 1's)
}
static void brigade_update(Cpu *c) {
    uint64_t self = c->x[0];
    extern bool input_mouse_direct(float *dh, float *dv);
    float dh, dv;
    bool turned = false;
    if (guest_ptr(self, 0x240) && input_mouse_direct(&dh, &dv) && (dh || dv)) {
        uint8_t *b = (uint8_t *)(uintptr_t)self;
        float *f = (float *)(uintptr_t)self;  // (index = offset / 4)
        bool can = b[0x23c] && *(uint64_t *)(b + 0x160);
        uint64_t holder = *(uint64_t *)(b + 0x88), flags = guest_ptr(holder, 0x20) ? *(uint64_t *)(uintptr_t)(holder + 0x18) : 0;
        if (can) {
            if (guest_ptr(flags, 2)) {
                const uint8_t *fl = (const uint8_t *)(uintptr_t)flags;
                if (fl[0]) dh = -dh;
                if (fl[1]) dv = -dv;
            }
            if (b[0x17d]) dh = -dh, dv = -dv;
            float yaw = f[0xf4 / 4] + dh, shown = f[0xfc / 4] + dh;
            yaw = fmodf(yaw, 360.0f);
            if (yaw < 0) yaw += 360.0f;
            while (shown - yaw > 180.0f) shown -= 360.0f;  // (the shown angle stays on the same turn as the target)
            while (shown - yaw < -180.0f) shown += 360.0f;
            f[0xf4 / 4] = yaw, f[0xfc / 4] = shown;
            float base = f[0x100 / 4], lo = f[0xe8 / 4] - base, hi = f[0xec / 4] - base, pitch = f[0xf0 / 4];
            float t = pitch + dv;
            if (dv < 0 && t < lo) t = pitch < lo ? pitch : lo;  // (never further out than it already is)
            if (dv > 0 && t > hi) t = pitch > hi ? pitch : hi;
            f[0xf8 / 4] += t - pitch;
            f[0xf0 / 4] = t;
            turned = true;
        }
        static int lg = -1;
        if (lg < 0) lg = getenv("CTOAD_LOG_CAMERA") != NULL;
        static unsigned n;
        if (lg && n++ % 10 == 0)
            LOG("[ct-camera] mouse %.2f %.2f %s: yaw %.2f (shown %.2f), pitch %.2f (shown %.2f, range %.1f..%.1f)\n", dh,
                dv, can ? "turns" : "held back", f[0xf4 / 4], f[0xfc / 4], f[0xf0 / 4], f[0xf8 / 4],
                f[0xe8 / 4] - f[0x100 / 4], f[0xec / 4] - f[0x100 / 4]);
    }
    bool zoom = guest_ptr(self, 0x240);
    if (zoom) wheel_zoom_before(self);
    original_brigade_update(c);
    if (zoom) wheel_zoom_after(self);
    if (turned) mark_camera_turner(self);
}

// The mouse in first person (the minecart): the mouse, held without a button while this camera runs (input.c
// ct_first_person: marked here each update), turns CameraPoserSubjective, whose
// update (virtual) reads the right stick (kp::tryGetKinopioCameraInputStickDir) as a yaw speed that grows while held
// (+0x170, -1 .. -3 degrees a frame) added to the yaw +0x158 (growing to the left, as the follow camera's), and a
// pitch +0x15c (the game's: from the base +0x14c, the sum kept within +0xd0 .. +0xd4, growing downwards) that the
// view's pitch +0x174 follows by at most 1.5 degrees a frame. Here each update takes the mouse's movement as degrees
// (input.c input_mouse_direct, as the follow camera: speed, inversion and smoothing from Controls) and adds it to yaw
// and pitch - to the view's pitch too, so it turns at once - with the game's minecart "reverse vertical" option
// (al::CameraFlagCtrl +4, the poser's +0x88 -> +0x18) as for the stick. The gyro (gyro_cameras) turns the view on top.
static GuestFn original_subjective_update;
static uint64_t fn_shared_port;  // (kp::getSharedPlayControllerPort: below)
// The touchpad turns it too (a finger's movement, as the mouse's: the view goes on from where it is, the gyro on top):
// a swipe across the whole touchpad turns it TOUCHPAD_FP_DEG degrees (times CTOAD_CT_TOUCHPAD_SPEED), up and down as
// far for the same distance on the touchpad (about half as tall as wide). ct_drc_diff_angle leaves the touchpad to it
// in first person.
#define TOUCHPAD_FP_DEG 120.0f
static float touchpad_speed(void) {
    static float k = 0;
    if (!k) { const char *e = getenv("CTOAD_CT_TOUCHPAD_SPEED"); k = e && atoi(e) > 0 ? atoi(e) / 100.0f : 1; }
    return k;
}
_Atomic uint64_t g_ct_first_person_ns;  // (input.c ct_first_person too) the last update of the first-person camera
static bool first_person_now(void) { return plat_now_ns() - atomic_load(&g_ct_first_person_ns) < 200000000ull; }
// The minecart aimed with the cursor (ct_is_multi; the owner's choice: always, no menu option - CTOAD_CT_TRUCK_CURSOR=0
// gives back the game's one-player first-person aiming, for tests): its camera's and its last updates; while both run
// the first-person camera is the minecart's, not a view to turn
static _Atomic uint64_t subjective_ns, truck_ns, launcher_ns;  // (launcher_ns: the turnip cannon's, ct_is_multi)
static bool truck_cursor_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CTOAD_CT_TRUCK_CURSOR"); on = !e || atoi(e) != 0; }
    return on;
}
static bool truck_cursor_riding(void) {  // (the minecart's, or the turnip cannon's: aimed the same way, ct_is_multi)
    uint64_t now = plat_now_ns();
    return truck_cursor_on() && ((now - atomic_load(&truck_ns) < 200000000ull && now - atomic_load(&subjective_ns) < 200000000ull) ||
                                 now - atomic_load(&launcher_ns) < 200000000ull);
}
bool ct_truck_cursor_riding(void) { return truck_cursor_riding(); }
// (riding at the level's last play frame, and when that was: the game paused, ct_shared_ride keeps the minecart's
// prompts player 2's - owner 2026-12-14: they went back to player 1's in the pause)
static _Atomic bool ride_at_play;
static _Atomic uint64_t play_ns;  // (input.c: the left click throws there)
static void subjective_update(Cpu *c) {
    extern bool input_ct_touchpad(float *dx, float *dy);
    atomic_store(&subjective_ns, plat_now_ns());
    // (a minecart aimed with the cursor: the pointer and the touchpad aim the cursor, the mouse dragged with its right
    // button turns the camera - as in the levels)
    bool cursor = truck_cursor_riding();
    if (!cursor) atomic_store(&g_ct_first_person_ns, plat_now_ns());
    uint64_t self = c->x[0];
    extern bool input_mouse_direct(float *dh, float *dv);
    float dh = 0, dv = 0, tx = 0, ty = 0;
    if (!input_mouse_direct(&dh, &dv)) dh = dv = 0;
    if (!cursor) input_ct_touchpad(&tx, &ty);
    dh -= tx * TOUCHPAD_FP_DEG * touchpad_speed();  // (the yaw grows to the left)
    dv += ty * TOUCHPAD_FP_DEG * 0.5f * touchpad_speed();
    {   // The assist mode's minecart and cannon aimed with player 2's cursor (owner 2026-12-14): player 2 turns the
        // camera too - both sticks and the d-pad, as outside them - which the game reads from player 1 only here. As
        // the game's own stick: up to 2.5 degrees a frame across, 1.5 up and down.
        extern bool ct_shared_play(void), input_p2_camera_stick(float *x, float *y);
        float sx, sy;
        if (cursor && ct_shared_play() && input_p2_camera_stick(&sx, &sy)) dh -= sx * 2.5f, dv -= sy * 1.5f;
    }
    const bool turned = guest_ptr(self, 0x180) && (dh || dv);
    if (turned) {
        float *f = (float *)(uintptr_t)self;  // (index = offset / 4)
        uint64_t holder = *(uint64_t *)(uintptr_t)(self + 0x88), flags = guest_ptr(holder, 0x20) ? *(uint64_t *)(uintptr_t)(holder + 0x18) : 0;
        if (guest_ptr(flags, 5) && ((const uint8_t *)(uintptr_t)flags)[4]) dv = -dv;
        float yaw = fmodf(f[0x158 / 4] + dh, 360.0f);
        f[0x158 / 4] = yaw < 0 ? yaw + 360.0f : yaw;
        float base = f[0x14c / 4], lo = f[0xd0 / 4] - base, hi = f[0xd4 / 4] - base, pitch = f[0x15c / 4];
        float t = pitch + dv;
        if (dv < 0 && t < lo) t = pitch < lo ? pitch : lo;  // (never further out than it already is)
        if (dv > 0 && t > hi) t = pitch > hi ? pitch : hi;
        f[0x15c / 4] = t, f[0x174 / 4] += t - pitch;
        static int lg = -1;
        if (lg < 0) lg = getenv("CTOAD_LOG_CAMERA") != NULL;
        static unsigned n;
        if (lg && n++ % 10 == 0)
            LOG("[ct-camera] first person: mouse / touchpad %.2f %.2f: yaw %.2f, pitch %.2f (view %.2f, range %.1f..%.1f)\n", dh, dv,
                f[0x158 / 4], f[0x15c / 4], f[0x174 / 4], lo, hi);
    }
    // The view switched by player 2 in the assist mode's minecart and cannon (owner 2026-12-14: player 2 aims, throws
    // and switches it): CameraPoserSubjective::update switches it on X of its controller port (+0xdc, -1: the main
    // controller's - player 1's; the game sets nothing else there). Player 2's port while aimed with its cursor, -1 else.
    if (guest_ptr(self, 0xe0)) {
        extern bool ct_shared_play(void);
        int32_t want = -1;
        if (cursor && fn_shared_port && ct_shared_play()) {
            uint64_t x0 = c->x[0], lr = c->x[30];
            guest_call(c, fn_shared_port);
            want = (int32_t)c->x[0];
            c->x[0] = x0, c->x[30] = lr;
        }
        *(int32_t *)(uintptr_t)(self + 0xdc) = want;
    }
    original_subjective_update(c);
    if (turned) mark_camera_turner(self);
    // (CTOAD_LOG_GYRO: the view the gyro turns, each 6 frames - the gyro's angles as the game has them (+0x14c pitch,
    // yaw, roll), its base pose inverted (+0x11c, 3 x 3: taken at start and at the re-centre), re-centring (+0x1b3),
    // the stick's yaw and pitch)
    static int gl = -1;
    static unsigned gn;
    if (gl < 0) gl = getenv("CTOAD_LOG_GYRO") != NULL;
    if (gl && guest_ptr(self, 0x1cc) && gn++ % 6 == 0) {
        const float *f = (const float *)(uintptr_t)self, *b = f + 0x11c / 4;
        LOG("[ct-view] t=%llu gyro %.2f %.2f %.2f base %.3f %.3f %.3f  %.3f %.3f %.3f  %.3f %.3f %.3f centring %d cursor %d stick %.2f %.2f\n",
            (unsigned long long)(plat_now_ns() / 1000000), f[0x14c / 4], f[0x150 / 4], f[0x154 / 4], b[0], b[1], b[2], b[4], b[5],
            b[6], b[8], b[9], b[10], ((const uint8_t *)(uintptr_t)self)[0x1b3], cursor, f[0x158 / 4], f[0x15c / 4]);
    }
}

// The minecart's sight in the third-person view: Truck::control (virtual) starts SightMark's layout action each frame,
// "Truck1" in first person, "Truck2" (SightMark::changeTruckTps) while the minecart's camera is in its third-person
// mode (kp::isCurrentDrcCameraSubjectiveTpsMode) - and Truck2 has no aiming circle: on a Switch in the hands the
// player touches where to throw. Here the turnips go where the view looks, as in first person (the mouse's cursor in
// the middle, the gyro turning the view), so after each control in that mode Truck1 is started again: the circle
// shows where Toad aims (owner's report: without it, hard to tell). The sight: Truck +0x180. CTOAD_CT_TPS_SIGHT=0: as the game.
// In third person the circle is smaller (owner: first person's size is too big there): its pane "Truck" (the one
// SightMark::tryHideAiming hides; the layout: SightMark +8) scaled with al::setPaneLocalScale, eased to
// CTOAD_CT_TPS_SIGHT_SCALE percent (70: the ring is a texture, its line thins with it - 50 was too thin) going in and back to 100% going out, over about 10 frames.
static GuestFn original_truck_control;
static uint64_t fn_tps_mode, fn_sight_subjective, fn_pane_scale, truck_pane_name;
static void sight_scale(Cpu *c, uint64_t sight, bool tps) {
    static float k = -1, cur = 1;
    if (k < 0) {
        const char *e = getenv("CTOAD_CT_TPS_SIGHT_SCALE");
        k = e && atoi(e) > 0 ? atoi(e) / 100.0f : 0.7f;
    }
    float want = tps ? k : 1.0f;
    if (cur == want && !tps) return;  // (first person at full size: the pane as the game has it)
    cur += (want - cur) * 0.25f;
    if (fabsf(want - cur) < 0.005f) cur = want;
    uint64_t sp = c->sp;
    c->sp -= 16;
    float *v = (float *)(uintptr_t)c->sp;
    v[0] = v[1] = cur;
    c->x[0] = sight + 8, c->x[1] = truck_pane_name, c->x[2] = c->sp;
    guest_call(c, fn_pane_scale);
    c->sp = sp;
}
static void truck_control(Cpu *c) {
    uint64_t self = c->x[0];
    atomic_store(&truck_ns, plat_now_ns());
    original_truck_control(c);
    if (truck_cursor_on()) return;  // (aimed with the cursor: the game's own two-player sight)
    uint64_t sight = guest_ptr(self, 0x188) ? *(uint64_t *)(uintptr_t)(self + 0x180) : 0;
    if (!guest_ptr(sight, 0x140)) return;
    c->x[0] = self + 0x30;
    guest_call(c, fn_tps_mode);
    bool tps = c->x[0] & 1;
    static int was = -1;
    if (tps != was) {
        was = tps;
        static int lg = -1;
        if (lg < 0) lg = getenv("CTOAD_LOG_CAMERA") != NULL;
        if (lg) LOG("[ct] minecart: %s\n", tps ? "third person (the first-person sight kept)" : "first person");
    }
    if (tps) {
        c->x[0] = sight;
        guest_call(c, fn_sight_subjective);
    }
    if (fn_pane_scale && truck_pane_name) sight_scale(c, sight, tps);
}

// The minecart aims with the gyro. The game turns its gyro cameras on in the handheld mode only (StageScene::control
// sets the camera flags each frame - al::CameraFlagCtrl +2 "gyro", the level's camera, and +3 "subjective gyro", the
// first-person views: the minecart's - both off unless al::isPadTypeHandheld). Here the game is always docked (the TV
// mode: services/am.c, owner 2026-12-05), so with a gyro (input.c input_ct_gyro: Motion controls on) the first-person
// one is turned on again, after control and before the play nerve updates the cameras: the minecart's view follows
// the controller's turns, as on a Switch held in the hands. The level's camera stays as the game has it, off (owner's
// choice: turning a level with the gyro is uncomfortable; the gyro aims the cursor there). The flags: StageScene +0x90
// (LiveActorKit) +0x28 +0x48. CTOAD_CT_GYRO_CAMERA=0: the minecart aims with the stick only.
static void gyro_cameras(uint64_t scene) {
    extern bool input_ct_gyro(void);
    static int on_env = -1;
    if (on_env < 0) { const char *e = getenv("CTOAD_CT_GYRO_CAMERA"); on_env = !e || atoi(e) != 0; }
    uint64_t k, d, f;
    if (!on_env || !guest_ptr(scene, 0x98) || !guest_ptr(k = *(uint64_t *)(uintptr_t)(scene + 0x90), 0x30) ||
        !guest_ptr(d = *(uint64_t *)(uintptr_t)(k + 0x28), 0x50) || !guest_ptr(f = *(uint64_t *)(uintptr_t)(d + 0x48), 4)) return;
    bool on = input_ct_gyro();
    static int was = -1;
    if (on != was) was = on, LOG("[ct] minecart's first-person view: %s\n", on ? "the gyro aims it" : "the stick only (no gyro)");
    if (on) ((uint8_t *)(uintptr_t)f)[3] = 1;
}

// Playing a level (StageScene::exePlay, its nerve's step, every frame while a level is played - not in the pause menu,
// the course select or the title): what tells the mouse it's in play rather than in a menu (input.c in_game_menu) -
// the pointer touches, the right button drags the camera. (The camera's update isn't that signal: the game runs it
// only while it is the active camera: at a level's start another holds the view until the right stick moves - the
// mouse is that stick until this camera runs, input.c mouse_stick.)
// No cursor without something to aim it. In the TV mode the game shows its gyro cursor always (kp::isGyroCursorAlwaysOn:
// a byte at main +0x1006e68, set when a level starts; the game never changes it) or while ZR is held. Each frame of play
// that flag follows input.c input_ct_cursor_aimable: on with the mouse or a controller whose gyro is on, off with a
// controller without a gyro (or with Motion controls off) - its cursor would stay in the middle of the screen.
// CTOAD_CT_CURSOR_ALWAYS=1 leaves the flag as the game has it.
static uint8_t *cursor_always_on;
// (each [2]: player 1's cursor, player 2's)
static _Atomic uint64_t tp_pressed_ns[2];  // (ZR pressed on something that hasn't answered yet: when. 0: none)
static _Atomic uint64_t tp_held_host[2];  // (what ZR was pressed on)
static _Atomic int tp_holding[2];  // (something without pointer states of its own held - its R2 state, 0 none: ct_touch_trig)
static _Atomic uint64_t tp_state_ns[2];  // (the pointer's last state of its own: tp_hook*)
static void quiet_touch_check(void);
static void held_log(void);
static void held_feel(int player);
static _Atomic uint64_t tp_pointer[2];  // (the touch pointer, DrcTouchPointer: pointed_host)
static _Atomic int tp_main_port;  // (player 1's controller port, as ct_drc_diff_angle last had it)
static int pointer_player(uint64_t tp);
static GuestFn original_stage_play;
// The levels at the game's full resolution (owner 2026-12-07: "que se quede a la resolución que elijo en el menú"):
// StageScene::init turns its stress director's quality control on (al::GraphicsStressDirector::setQualityControlEnable),
// and with it on getBufferSizeX/Y cap the scene at 132 of 160 units when the level's stress parameters say so - each
// level drew at 1584x896 instead of the menus' 1920x1080. Wrapped by the generator (tools/gen.py
// ORIGINAL_WRAPPERS_BY_BUILD: StageScene::init calls it directly); the control always off: the scene keeps the size the
// window's resolution setting scales. CTOAD_CT_GAME_QUALITY=1: as the game asks.
void ct_quality_control(Cpu *c, GuestFn original) {
    static int game = -1;
    if (game < 0) { const char *e = getenv("CTOAD_CT_GAME_QUALITY"); game = e && atoi(e) != 0; }
    static int n;
    if (n++ < 4) LOG("[ct] the game's quality control: %s asked, %s\n", (c->x[1] & 1) ? "on" : "off",
                     game ? "as asked (CTOAD_CT_GAME_QUALITY)" : "kept off (full resolution)");
    if (!game) c->x[1] = 0;
    original(c);
}

// al::GraphicsStressDirector::getBufferSizeX / Y, wrapped too: the scene's size is in units of 8 pixels (half as much
// again docked), 160 x 90 at most, and besides the cap above each level asks for its own (its stress parameters, +0x288
// / +0x2a8: 1536x864, 1584x896, 1344x752 - owner 2026-12-09: "unos niveles con menor resolucion que otros"). The most
// always: 1920x1080 in every level.
static bool full_size(Cpu *c) {
    static int game = -1;
    if (game < 0) { const char *e = getenv("CTOAD_CT_GAME_QUALITY"); game = e && atoi(e) != 0; }
    return !game && guest_ptr(c->x[0], 0x950);
}
void ct_buffer_size_x(Cpu *c, GuestFn original) {
    if (full_size(c)) {
        int32_t *units = (int32_t *)(uintptr_t)(c->x[0] + 0x288);
        static _Atomic int last = 160;
        if (*units != 160 && atomic_exchange(&last, *units) != *units)
            LOG("[ct] the level asks for a scene %d of 160 wide: drawn at the full size\n", *units);
        *units = 160;
    }
    original(c);
}
void ct_buffer_size_y(Cpu *c, GuestFn original) {
    if (full_size(c)) *(int32_t *)(uintptr_t)(c->x[0] + 0x2a8) = 90;
    original(c);
}

// The "Look around with ..." box at the bottom left (GuideMessageCam, LayoutMessage GuideMessage_Cam_cameraGuide and
// its P2; StageScene +0x2b8): StageScene::updatePlay shows it to a player holding a Joy-Con turned
// (getRotateFlagFromPort) - the assist mode's player 1 here, whose controls aren't a sideways Joy-Con's. Not shown
// (owner 2026-12-14: not needed): after each play update, while it is alive (LayoutActor +0x128), GuideMessageCam::hide.
// Its nerves' own states are reached by unnamed stubs or inline: no hook there. CTOAD_CT_CAM_GUIDE=1 keeps it.
// A tutorial shown then (owner 2026-12-14: player 1 turning the camera with the arrows, gone for good): startAppear takes
// the nerve AppearWhileHideGuideWindow, whose execute (main + 0xcd670, exeAppearWhileHideGuideWindow inlined) hides it -
// kp::disappearGuideGameWindow - for exeEnd to bring it back (restoreGuideGameWindow, +0x146), and hide() kills the box
// without exeEnd. That execute does nothing here: the tutorial stays, the box is killed as any other.
static uint64_t fn_cam_guide_hide;
static GuestFn original_cam_hide_guide;
static void cam_guide_keep_tutorial(Cpu *c) { (void)c; }
static void cam_guide_off(Cpu *c, uint64_t scene) {
    if (!fn_cam_guide_hide || !guest_ptr(scene, 0x2c0)) return;
    uint64_t box = *(uint64_t *)(uintptr_t)(scene + 0x2b8);
    if (!guest_ptr(box, 0x150) || !*(uint8_t *)(uintptr_t)(box + 0x128)) return;
    uint64_t lr = c->x[30], x0 = c->x[0], x1 = c->x[1];
    c->x[0] = box;
    guest_call(c, fn_cam_guide_hide);
    c->x[30] = lr, c->x[0] = x0, c->x[1] = x1;
}
static void stage_play(Cpu *c) {
    extern void input_game_playing(void);
    extern bool input_ct_cursor_aimable(void);
    input_game_playing();
    atomic_store(&ride_at_play, truck_cursor_riding()), atomic_store(&play_ns, plat_now_ns());
    held_feel(0), held_feel(1);
    quiet_touch_check();
    held_log();
    if (cursor_always_on) {
        uint8_t want = input_ct_cursor_aimable();
        if (*cursor_always_on != want) {
            *cursor_always_on = want;
            static int lg = -1;
            if (lg < 0) lg = getenv("CTOAD_LOG_CURSOR") != NULL;
            if (lg) LOG("[ct] gyro cursor %s\n", want ? "on (mouse or gyro)" : "off (no gyro to aim it)");
        }
    }
    static bool once;
    if (!once) once = true, LOG("[ct] a level is played (StageScene::exePlay)\n");
    {   // (the minecart aims with the gyro: gyro_cameras)
        uint64_t scene = guest_ptr(c->x[1], 8) ? *(uint64_t *)(uintptr_t)c->x[1] : 0;
        gyro_cameras(scene);
        original_stage_play(c);
        cam_guide_off(c, scene);
    }
}

// The title menu's VR button opens this port's own menu instead (owner 2026-12-09: no headset - nothing on a PC plays
// Labo VR's split picture - and hidden, it came back with two players and showed a few frames at each appear).
// Deciding it puts SeasonSelect in one of its VR nerves (welcome, calibration, undock, two players to VR...; their
// executes: `ldr x0, [x1]; b exeX`, checked); the first one reached opens the menu and goes back to waiting as the
// game does after its help (exeHelpEnd): the buttons' group (+0x148) reset with the same button selected, its cursor
// reset and shown, the group valid, the Wait nerve (main + 0xfa7758).
static bool vr_wait_ok;  // (the functions and the nerve below checked at boot)
static uint64_t vr_group_fn[6], vr_set_nerve, vr_wait;  // (getSelectedButtonName, reset, select, cursor reset, showCursor, validate)
// The game presents its new buttons on a save that hasn't seen them: from its Wait state, by itself, it goes to the VR
// one's nerve, then to the eShop one's (with the DLC, the DLC book's) - the two nerves taken over here, so a new save
// opened the options menu and would have closed the game. No presentations (owner 2026-12-09): the save's "shown" flags
// (VR; 2 players / eShop, DLC 1, DLC 2) are set as the title menu appears, as the game does after showing each.
static uint64_t fn_data_holder, fn_vr_shown, fn_set_vr_shown, fn_msg_shown, fn_set_msg_shown;
static bool welcomes_shown(Cpu *c, uint64_t self) {  // sets the flags; true: they were set already
    if (!fn_data_holder) return true;
    c->x[0] = self + 0x38;
    guest_call(c, fn_data_holder);
    uint64_t holder = c->x[0];
    if (!guest_ptr(holder, 0x18)) return true;
    c->x[0] = holder, guest_call(c, fn_vr_shown);
    bool shown = c->x[0] & 1;
    c->x[0] = holder, guest_call(c, fn_msg_shown);
    shown &= c->x[0] & 1;
    if (shown) return true;
    c->x[0] = holder, guest_call(c, fn_set_vr_shown);
    for (int k = 1; k <= 3; k++) c->x[0] = holder, c->x[1] = k, guest_call(c, fn_set_msg_shown);
    LOG("[ct] title menu: a save that hasn't seen the new buttons' presentations - marked as seen\n");
    return false;
}
static void season_back_to_wait(Cpu *c, uint64_t self) {
    uint64_t lr = c->x[30];
    uint64_t group = *(uint64_t *)(uintptr_t)(self + 0x148);
    if (guest_ptr(group, 0x18)) {
        c->x[0] = group;
        guest_call(c, vr_group_fn[0]);
        uint64_t name = c->x[0];
        c->x[0] = group, guest_call(c, vr_group_fn[1]);
        c->x[0] = group, c->x[1] = name, guest_call(c, vr_group_fn[2]);
        c->x[0] = *(uint64_t *)(uintptr_t)group, guest_call(c, vr_group_fn[3]);
        c->x[0] = group, guest_call(c, vr_group_fn[4]);
        c->x[0] = group, guest_call(c, vr_group_fn[5]);
    }
    c->x[0] = self, c->x[1] = vr_wait;
    guest_call(c, vr_set_nerve);
    c->x[30] = lr;
}
static void vr_to_menu(Cpu *c) {
    uint64_t self = guest_ptr(c->x[1], 8) ? *(uint64_t *)(uintptr_t)c->x[1] : 0, lr = c->x[30];
    if (!guest_ptr(self, 0x150)) return;
    if (welcomes_shown(c, self)) {  // (else the game came here by itself, the button not pressed)
        extern void menu_open(void);
        menu_open();
        LOG("[ct] title menu: the VR button - the options menu instead\n");
    }
    season_back_to_wait(c, self);
    c->x[30] = lr;
}

// The eShop button closes the game instead (owner 2026-12-09: at once, no question): its nerves - EShopWelcome the
// first time, EShop after (the executes: main + 0xdc530 / 0xdc0a0, `ldr x0, [x1]; b exeX`; EShop opened the console's
// shop applet and the game hung) - save the settings and ask the window to close.
static void eshop_welcome(Cpu *c) {
    static bool sent;
    if (sent) return;
    uint64_t self = guest_ptr(c->x[1], 8) ? *(uint64_t *)(uintptr_t)c->x[1] : 0, lr = c->x[30];
    if (vr_wait_ok && guest_ptr(self, 0x150) && !welcomes_shown(c, self)) {  // (by itself, the button not pressed)
        season_back_to_wait(c, self);
        c->x[30] = lr;
        return;
    }
    sent = true;
    LOG("[ct] title menu: the eShop button - closing the game\n");
    settings_save();
    SDL_Event q = {0};
    q.type = SDL_EVENT_QUIT;
    SDL_PushEvent(&q);
}
// No amiibo button on the level book (owner 2026-12-09: amiibo isn't used): AmiiboButtonParts::appear (virtual, from
// CourseSelectLayout::appear) hides it instead (AmiiboButtonParts::hide), as the book does itself where amiibo is off.
// A layout (an IUseLayout) has this pane: looked for as al::hidePane does, which doesn't check it and crashes without it
static bool pane_there(Cpu *c, uint64_t layout, const char *name) {
    c->x[0] = layout;
    guest_call(c, *(uint64_t *)(uintptr_t)(*(uint64_t *)(uintptr_t)layout + 8));  // (its LayoutKeeper)
    uint64_t lay = *(uint64_t *)(uintptr_t)(c->x[0] + 0x10), root = *(uint64_t *)(uintptr_t)(lay + 0x18);
    c->x[0] = root, c->x[1] = (uint64_t)(uintptr_t)name, c->x[2] = 1;
    guest_call(c, *(uint64_t *)(uintptr_t)(*(uint64_t *)(uintptr_t)root + 0x60));  // (Pane::FindPaneByName, recursive)
    return c->x[0] != 0;
}

// The title menu's eShop slot made a text button (hle/ct_layout.c: the EXTRA button's part, ButtonSeasonParts): the
// game gives that part's states to the season buttons only. After SeasonSelect::appear, the slot's: no "NEW" (the
// State group's Cleared) and no gold face (its picture img_dlc, the DLC button's, shown for the eShop button)
static GuestFn original_season_appear;
static uint64_t fn_get_button, season_base;  // (season_base: main's base)
static void season_text_hidden(Cpu *c, uint64_t self);
// With the DLC, its button in the list and Quit at the bottom (hle/ct_layout.c dlc_buttons: the lists; here the places,
// before the menu appears, so its cursor starts right). The game's buttons: ButtonX panes (x -336, scale 0.85), each
// with its place in a child, put by the state's animation around y 4, 104 apart; the DLC's and the eShop's at -291.
// One more in the list now: the same size and distance while they're five or less, smaller and closer with six (all
// the parts and EXTRA: 80 apart, 0.75 - the owner chose it on a picture).
static uint64_t fn_is_button, fn_pane_trans, fn_pane_scale, fn_pane_size, fn_show_pane;
static void season_place(Cpu *c, uint64_t layout, const char *pane, float y, float scale) {
    static float v[2];
    v[0] = -336.f, v[1] = y;
    c->x[0] = layout, c->x[1] = (uint64_t)(uintptr_t)pane, c->x[2] = (uint64_t)(uintptr_t)v;
    guest_call(c, fn_pane_trans);
    v[0] = v[1] = scale;
    c->x[0] = layout, c->x[1] = (uint64_t)(uintptr_t)pane, c->x[2] = (uint64_t)(uintptr_t)v;
    guest_call(c, fn_pane_scale);
}
static bool season_has(Cpu *c, uint64_t group, const char *button) {
    c->x[0] = group, c->x[1] = (uint64_t)(uintptr_t)button;
    guest_call(c, fn_is_button);
    return c->x[0] & 1;
}
static void season_dlc_places(Cpu *c, uint64_t self) {
    uint64_t group = guest_ptr(self + 0x148, 8) ? *(uint64_t *)(uintptr_t)(self + 0x148) : 0;
    if (!group || !fn_is_button || !fn_pane_trans || !fn_pane_scale || !fn_show_pane) return;
    if (!season_has(c, group, CT_SEASON "5") || !season_has(c, group, "eShop")) return;  // (no DLC, or the game's own list)
    const char *pane[6];
    int n = 0;
    bool second = season_has(c, group, CT_SEASON "2");
    pane[n++] = second ? "Button1" : "Button0";
    if (second) pane[n++] = "Button2";
    if (season_has(c, group, CT_SEASON "3")) pane[n++] = "Button3";
    if (season_has(c, group, CT_SEASON "4")) pane[n++] = "ButtonSp";
    pane[n++] = "ButtonVR";  // (n: the game's own in the list; the DLC's goes before this last one)
    bool six = n == 5;
    float s = six ? 0.75f : 0.85f, pitch = six ? 80.f : 104.f * 0.85f, top = six ? 226.7f : 3.4f + pitch * 0.5f * (float)n;
    for (int k = 0; k < n; k++) {
        float own = 4.f + 104.f * ((float)(n - 1) * 0.5f - (float)k);  // (its child's place)
        season_place(c, self + 8, pane[k], top - pitch * (float)(k + (k == n - 1)) - s * own, s);
    }
    season_place(c, self + 8, "ButtonDLC", top - pitch * (float)(n - 1), s);
    // its face as wide as the others' (owner 2026-12-10: it looked bigger): the same button, the height and the letters
    // the same at the same scale, its frames only shorter (466 to their 540)
    c->x[0] = group, c->x[1] = (uint64_t)(uintptr_t)CT_SEASON "5";
    guest_call(c, fn_get_button);
    uint64_t b = c->x[0];
    static const struct { const char *pane; float size[2]; } wide[] = {
        {"WinFrameShadow", {540, 153}}, {"WinFrameEdge", {540, 151}}, {"WinFrame", {540, 144}}, {"WinFrame_00", {540, 144}},
        {"Pic_Sheen", {540, 144}}, {"WinDisable", {540, 153}}, {"Hit", {324, 94}}, {"CursorPosition", {324, 94}}};
    for (size_t k = 0; b && fn_pane_size && k < sizeof wide / sizeof *wide; k++) {
        if (!pane_there(c, b + 8, wide[k].pane)) continue;
        c->x[0] = b + 8, c->x[1] = (uint64_t)(uintptr_t)wide[k].pane, c->x[2] = (uint64_t)(uintptr_t)wide[k].size;
        guest_call(c, fn_pane_size);
    }
    season_place(c, self + 8, "ButtonEshop", -291.f, s);  // (Quit: its own place, the list's size - owner 2026-12-10)
    c->x[0] = self + 8, c->x[1] = (uint64_t)(uintptr_t)"eShop";
    guest_call(c, fn_show_pane);
}
static void season_appear(Cpu *c) {
    uint64_t self = c->x[0], lr = c->x[30];
    welcomes_shown(c, self);
    season_dlc_places(c, self);
    c->x[0] = self, c->x[30] = lr;
    original_season_appear(c);
    season_text_hidden(c, self);
    uint64_t group = guest_ptr(self + 0x148, 8) ? *(uint64_t *)(uintptr_t)(self + 0x148) : 0;
    if (group) {
        c->x[0] = group, c->x[1] = season_base + ct_at(0xcec41c);  // ("eShop": the slot's button name)
        guest_call(c, fn_get_button);
        uint64_t b = c->x[0];
        if (b) {
            c->x[0] = b + 0x10, c->x[1] = season_base + ct_at(0xd1539d), c->x[2] = season_base + ct_at(0xd13ac6);  // ("Cleared", "State")
            guest_call(c, season_base + ct_at(0x40e130));  // (al::startAction)
            static const char img_dlc[] = "img_dlc";
            if (pane_there(c, b + 8, img_dlc)) {
                c->x[0] = b + 8, c->x[1] = (uint64_t)(uintptr_t)img_dlc;  // (al::hidePane: its IUseLayout at +8)
                guest_call(c, season_base + ct_at(0x4109e0));
            }
        }
    }
    c->x[30] = lr;
}

// The amiibo button (AmiiboButtonParts: the level book's, the amiibo guide's) never shown nor pressed (owner
// 2026-12-09: it came back - a part is drawn with its parent's layout whatever its state, and its animations show its
// panes again): its panes hidden (al::hidePane on its Button pane, the whole button: its IUseLayout at +8) as it
// appears and as it is checked for a touch (each frame), and never touched nor decided
static uint64_t amiibo_hide, amiibo_base;
static void amiibo_panes_hidden(Cpu *c, uint64_t self) {
    static const char button[] = "Button";
    c->x[0] = self + 8, c->x[1] = (uint64_t)(uintptr_t)button;
    guest_call(c, amiibo_base + ct_at(0x4109e0));  // (al::hidePane)
}
static void amiibo_appear(Cpu *c) {
    uint64_t self = c->x[0], lr = c->x[30];
    guest_call(c, amiibo_hide);
    amiibo_panes_hidden(c, self);
    c->x[30] = lr;
}
static void amiibo_not_touched(Cpu *c) {  // (checkTouch, tryDecide: false)
    uint64_t lr = c->x[30];
    amiibo_panes_hidden(c, c->x[0]);
    c->x[0] = 0;
    c->x[30] = lr;
}

// The gyro cursor with the mouse. In the TV mode the game aims a cursor with the controller's motion (shown while ZR is
// held): DrcAssistDirector::update calls calcJoyConDiffAngle, which turns the controller's pose into two angles (+0xa8
// across, +0xac up; +0xb0 the roll), and puts the cursor at x = W (s/2 + across) / s, y = H (t/2 - up) / t (W x H the
// layout display, s and t the angles the screen spans: main +0xd16b58 / +0xd16d60 for a pair of Joy-Cons or shared play,
// else +0xd16d80 / +0xd16eb0). With the keyboard and mouse in use (input.c input_ct_mouse_cursor) the angles are the
// ones that put the cursor under the mouse pointer instead; with a controller its motion aims, as on a Switch.
// calcJoyConDiffAngle is called directly, not through a vtable: the generator wraps it (tools/gen.py
// ORIGINAL_WRAPPERS_BY_BUILD), so this needs the game code generated since. CTOAD_CT_MOUSE_CURSOR=0: the gyro only.
static uint64_t ct_main_base, fn_is_joy_dual, fn_shared_play;
// The angles the screen spans (s across, t up) for this controller
static void cursor_span(Cpu *c, float *s, float *t) {
    c->x[0] = 0xffffffffu;
    guest_call(c, fn_is_joy_dual);
    bool alt = c->x[0] & 1;
    if (!alt) {
        guest_call(c, fn_shared_play);
        alt = c->x[0] & 1;
    }
    *s = *(const float *)(uintptr_t)(ct_main_base + (alt ? ct_at(0xd16b58) : ct_at(0xd16d80)));
    *t = *(const float *)(uintptr_t)(ct_main_base + (alt ? ct_at(0xd16d60) : ct_at(0xd16eb0)));
}
// With a controller the touchpad moves the cursor too, like a laptop's (input.c input_ct_touchpad): while a finger is
// on it the cursor follows the finger alone, and the motion goes on from where the finger left it - an offset added to
// the motion's angles, kept until the game re-centres the cursor (its base pose, +0x6c .. +0x9c, changes: calcJoyConBaseAngle).
// A swipe across the whole touchpad moves the cursor across the screen; up and down as far for the same distance on
// the touchpad (about half as tall as wide). CTOAD_CT_TOUCHPAD_SPEED=<percent> (100).
// Going from the mouse to the controller the cursor stays where the mouse left it, as the motion goes on from where the
// touchpad left it: the same offset, set at the first controller frame (and the game's edge push cleared then).
// Two players (the game's two-player modes): each has its cursor - a DrcAssistDirector whose controller port is +0xd4.
// Player 1's (the main controller port, al::getMainControllerPort) takes player 1's touchpad; the mouse's is its
// player's (1's, unless input_p2_kbm); player 2's takes player 2's touchpad (input_players.c input_p2_touchpad) and its own controller's motion (the game reads it
// itself: input.c player 2's six-axis states). The state below is kept per player.
static uint64_t fn_main_port, fn_shared_port;
static bool shared_ok;  // (SharedPlayDirector::get checked at boot)
// The assist mode (the game's "shared play": player 1 moves Toad, player 2 aims the cursor and throws turnips; on a
// Switch one Joy-Con each): SharedPlayDirector's state (its singleton: the pointer at main +0x10694b0, as
// SharedPlayDirector::get loads it; the state its first int, 1: on - kp::isEnableSharedPlay). input.c reports a
// Joy-Con (L) for player 1 and a Joy-Con (R) for player 2 while it is on: the game checks for single Joy-Cons
// (ControllerConnectChecker: al::isPadTypeJoySingle) and, with two Pro Controllers, kept asking - a blank screen.
bool ct_shared_play(void) {
    if (!shared_ok || !ct_main_base) return false;
    uint64_t var = *(uint64_t *)(uintptr_t)(ct_main_base + 0x10694b0);
    if (!guest_ptr(var, 8)) return false;
    uint64_t inst = *(uint64_t *)(uintptr_t)var;
    return guest_ptr(inst, 4) && *(int32_t *)(uintptr_t)inst == 1;
}
static struct { uint64_t self; uint8_t base[52]; float off[2], shown[2]; bool mouse, from_mouse; } tps[2];
// The base pose kept (+0x6c .. +0xa0) to see the game re-centre. Without a gyro feeding it (Motion controls off) the
// pose never changes and a re-centre wrote the same bytes: the touchpad's / stick's offset stayed and the cursor went
// back at once (owner 2026-12-06). So the base's first angle (+0x9c, from calcJoyConBaseAngle) gets its lowest bit
// flipped here - a millionth of a degree - and any re-centre, writing it again, differs from the copy.
// The cursor where the mouse left it, nothing having moved it since, no gyro aiming it (input.c drops the game's
// re-centre button then)
bool ct_cursor_mouse_placed(int player) {
    extern bool input_ct_gyro(void), input_p2_gyro(void);
    extern bool input_touch_last(void);  // (placed by a touch on a handheld's screen: re-centred as ever, owner 2026-12-17)
    return tps[player].from_mouse && !(player ? input_p2_gyro() : input_ct_gyro()) && !(!player && input_touch_last());
}
static void keep_base(__typeof__(tps[0]) *tp, uint64_t self) {
    uint32_t *a = (uint32_t *)(uintptr_t)(self + 0x9c);
    *a ^= 1;
    memcpy(tp->base, (const void *)(uintptr_t)(self + 0x6c), sizeof tp->base);
}

// The minecart aimed with the cursor in one-player games (always: truck_cursor_on). In two-player
// mode the game rides it differently: the camera stays free and each player throws turnips where their cursor points
// (Truck::launchBullet: kp::activateTurnipLauncher per player, the sight hidden). kp::isMultiPlayerMode is wrapped by
// the generator (tools/gen.py ORIGINAL_WRAPPERS_BY_BUILD) and answers yes to the calls that decide that - the
// minecart's own (Truck), and, while one is ridden, its camera's stick (CameraPoserSubjective::update) and player 1's
// cursor (DrcAssistDirector::update) - and nothing else: the rest of the game stays one-player. Not:
// - the camera's other call: two players are kept in first person there (+0x1b1 cleared), one switches with X;
// - Truck::control's 90 frames after getting on: one player gets X's view switch then (validateChangeTps), two don't;
// - another port's cursor: two players turn on every port's, and player 2's would show for a moment.
static const uint32_t truck_multi_calls[] = {  // (return addresses: main offsets after the bl)
    0x1aa830, 0x1aa884, 0x1aa8ac, 0x1ab068, 0x1ab198, 0x1aba2c, 0x1abe88};  // Truck::*
// The turnip cannon (SubjectiveCameraLauncher) aimed with the cursor too (owner 2026-12-08: as the game's two-player
// mode does, as the minecart): with two players its Look nerve gives each player a turnip launcher - the cursor
// throws where it points - by the mode SubjectiveCameraLauncher::sCur2PLauncherMode (2, set at start and never
// changed: each player's own), and throws nothing itself. Yes to: exeLook's choice of the launchers (each frame: it
// marks the cannon in use, launcher_ns), its own throw's two checks (none then), and endLauncherCamera's (the
// launchers turned off on leaving). Not: exeReady (two players wait for both to get in: TryAllBind), receiveMsg and
// endLauncherBind (the players bound to it). While it is in use the camera's and player 1's cursor's calls answer as
// on the minecart (truck_cursor_riding).
// The cannon's sight (its SightMark, +0x170; the layout +8) is hidden as two players have it: its pane "Canon" (main's
// own string, as SightMark::startAppearBazooka hides it in the two-player mode) - owner 2026-12-08.
static const uint32_t launcher_multi_calls[] = {0x198bd4, 0x198f8c, 0x199038, 0x198198};  // SubjectiveCameraLauncher::*
static uint64_t fn_hide_pane, canon_pane_name;
static const uint32_t ride_multi_calls[] = {0x239a0};  // CameraPoserSubjective::update
static const uint32_t cursor_multi_calls[] = {          // DrcAssistDirector::update (x19 the director)
    0x127a6c, 0x127a8c, 0x127c08, 0x127c84, 0x127d14, 0x127d58, 0x1286a8, 0x1286e0};
static _Atomic bool multi_mode;  // (the game's own answer, the last: it asks all the time)
// The game is in one of its two-player modes (input_players.c: player 2's device is given back after)
bool ct_two_players(void) { return atomic_load(&multi_mode) || ct_shared_play(); }
void ct_is_multi(Cpu *c, GuestFn original) {
    uint64_t ret = c->x[30];
    original(c);
    atomic_store(&multi_mode, c->x[0] & 1);
    // (the turnip cannon in use, whoever answers: in the game's own two-player mode too - unmarked there, player 1's mouse
    // turned the cannon's view instead of moving its cursor, the right button dragged turning the camera as in one
    // player: owner 2026-12-14. The minecart is marked by Truck::control itself.)
    if (ct_main_base && ret - ct_main_base == launcher_multi_calls[0]) atomic_store(&launcher_ns, plat_now_ns());
    if (ct_main_base && ret - ct_main_base == launcher_multi_calls[3]) atomic_store(&launcher_ns, 0);
    if ((c->x[0] & 1) || !truck_cursor_on() || !ct_main_base) return;
    uint64_t off = ret - ct_main_base;
    for (unsigned i = 0; i < sizeof truck_multi_calls / sizeof *truck_multi_calls; i++)
        if (off == truck_multi_calls[i]) { c->x[0] = 1; return; }
    for (unsigned i = 0; i < sizeof launcher_multi_calls / sizeof *launcher_multi_calls; i++)
        if (off == launcher_multi_calls[i]) {
            if (i == 0) {  // (exeLook: x19 the cannon)
                uint64_t self = c->x[19], sight = guest_ptr(self, 0x178) ? *(uint64_t *)(uintptr_t)(self + 0x170) : 0;
                if (fn_hide_pane && canon_pane_name && guest_ptr(sight, 0x140)) {
                    uint64_t lr = c->x[30];
                    c->x[0] = sight + 8, c->x[1] = canon_pane_name;
                    guest_call(c, fn_hide_pane);
                    c->x[30] = lr;
                }
            }
            c->x[0] = 1;
            return;
        }
    if (!truck_cursor_riding()) return;
    for (unsigned i = 0; i < sizeof ride_multi_calls / sizeof *ride_multi_calls; i++)
        if (off == ride_multi_calls[i]) { c->x[0] = 1; return; }
    for (unsigned i = 0; i < sizeof cursor_multi_calls / sizeof *cursor_multi_calls; i++)
        if (off == cursor_multi_calls[i]) {
            uint64_t dir = c->x[19];
            if (!fn_main_port || !guest_ptr(dir, 0xd8)) return;
            guest_call(c, fn_main_port);  // (only player 1's cursor)
            c->x[0] = *(int32_t *)(uintptr_t)(dir + 0xd4) == (int32_t)c->x[0];
            return;
        }
}
// The cursor's re-centre on Plus (DrcAssistDirector::update: kp::isPadTriggerPlus while the cursor is always shown) not
// done while the mouse aims player 1's cursor (owner 2026-12-09: Enter, the keyboard's Plus, tried to centre it). Plus
// still pauses: StageScene::exePlay's own check is left alone. Wrapped by the generator (direct calls).
void ct_plus_trig(Cpu *c, GuestFn original) {
    extern bool input_ct_no_recentre(int player), input_p2_kbm(void);
    const int player = input_p2_kbm();  // (whose the mouse is)
    uint64_t ret = c->x[30];
    int32_t port = (int32_t)c->x[0];
    original(c);
    if (!(c->x[0] & 1) || !ct_main_base || ret - ct_main_base != 0x127cc8 || !input_ct_no_recentre(player)) return;
    if (fn_main_port) {
        guest_call(c, fn_main_port);  // (only that player's cursor)
        c->x[30] = ret;
        if (((int32_t)c->x[0] != port) != player) { c->x[0] = 1; return; }
    }
    c->x[0] = 0;
}
// The cursor faded after ~5 s without the game seeing it touch (TouchEffect::tryShowEffect: its last argument, "touching",
// restarts a 300-frame count at +0x13c; at 0 the cursor fades, +0x140; in first person, +0x141, it doesn't) and only came back
// at a touch - the mouse moving it never did. While the mouse moves player 1's cursor (its TouchEffect: the director's
// +0xc8 array at its +0xd0), the count restarts and a faded cursor comes back as the game brings it back - FadeIn, and
// drawn in the "2D CursorPost" group again - without a touch (the argument itself shrank the circle, as a press:
// owner 2026-12-09). Still, it fades as before. Wrapped by the generator (a direct call from DrcAssistDirector::update).
static _Atomic uint64_t mouse_effect, mouse_moved_ns;
void ct_wide_cursor(Cpu *c, GuestFn original);  // (ct_wide.c: its place in a picture that isn't 16:9)
void ct_touch_effect_show(Cpu *c, GuestFn original) {
    uint64_t fx = c->x[0];
    if (ct_main_base && fx && fx == atomic_load(&mouse_effect) && plat_now_ns() - atomic_load(&mouse_moved_ns) < 100000000ull &&
        guest_ptr(fx, 0x150)) {
        *(int32_t *)(uintptr_t)(fx + 0x13c) = 300;
        uint8_t *faded = (uint8_t *)(uintptr_t)(fx + 0x140);
        if (*faded) {
            uint64_t save[4] = {c->x[0], c->x[1], c->x[2], c->x[3]}, lr = c->x[30];
            uint64_t exec = *(uint64_t *)(uintptr_t)(fx + 0x148);
            c->x[0] = fx + 0x10, c->x[1] = ct_main_base + ct_at(0xce64d9) /* "FadeIn" */, c->x[2] = ct_main_base + ct_at(0xce7c21) /* "Fade" */;
            guest_call(c, ct_main_base + ct_at(0x40e130));  // al::startAction
            *faded = 0;
            c->x[0] = exec, c->x[1] = fx, c->x[2] = ct_main_base + ct_at(0xce7c26) /* "2D CursorPre" */;
            guest_call(c, ct_main_base + ct_at(0x2e2370));  // al::ExecuteDirector::deregisterLayoutDraw
            c->x[0] = exec, c->x[1] = fx, c->x[2] = ct_main_base + ct_at(0xcef41c) /* "2D CursorPost" */;
            guest_call(c, ct_main_base + ct_at(0x2e2310));  // al::ExecuteDirector::reregisterLayoutDraw
            c->x[0] = save[0], c->x[1] = save[1], c->x[2] = save[2], c->x[3] = save[3], c->x[30] = lr;
        }
    }
    ct_wide_cursor(c, original);
}
void ct_drc_diff_angle(Cpu *c, GuestFn original) {
    extern bool input_ct_mouse_cursor(int player, float *u, float *v);
    extern bool input_ct_touchpad(float *dx, float *dy);
    extern bool input_p2_touchpad(float *dx, float *dy);
    static int on = -1;
    float speed = touchpad_speed();
    if (on < 0) {
        const char *e = getenv("CTOAD_CT_MOUSE_CURSOR");
        on = (!e || atoi(e) != 0) && ct_main_base && fn_is_joy_dual && fn_shared_play;
        LOG("[ct] gyro cursor: %s\n", on ? "the mouse aims it with the keyboard and mouse, the touchpad moves it" :
                                           "the controller's motion only");
    }
    uint64_t self = c->x[0];
    if (!on || !guest_ptr(self, 0xd8)) { original(c); return; }
    int port = *(int32_t *)(uintptr_t)(self + 0xd4), main_port = 0;
    if (fn_main_port) { guest_call(c, fn_main_port); main_port = (int32_t)c->x[0]; c->x[0] = self; }
    atomic_store(&tp_main_port, main_port);
    // (the assist mode: the cursor reads the shared play port's controller, as calcJoyConDiffAngle does)
    if (fn_shared_port && ct_shared_play()) { guest_call(c, fn_shared_port); port = (int32_t)c->x[0]; c->x[0] = self; }
    bool p2 = port >= 0 && port != main_port;  // (player 2's cursor)
    __typeof__(tps[0]) *tp = &tps[p2];
    static int lg = -1;
    if (lg < 0) lg = getenv("CTOAD_LOG_CURSOR") != NULL;
    static unsigned n;
    float *f = (float *)(uintptr_t)(self + 0xa8), s, t, u, v;
    if (input_ct_mouse_cursor(p2, &u, &v)) {
        cursor_span(c, &s, &t);
        f[0] = (u - 0.5f) * s, f[1] = (0.5f - v) * t, f[2] = 0;
        // (and none of the edge push: when the motion pushes the cursor past the screen's edge the game keeps the excess
        // (+0x60 / +0x64, updateZeroPushAmount) and takes it off the cursor's place until the next re-centring, so the
        // cursor leaves the edge as soon as the controller turns back. Left from a controller's turn, it put the mouse's
        // cursor that far off the pointer.)
        ((float *)(uintptr_t)(self + 0x60))[0] = ((float *)(uintptr_t)(self + 0x60))[1] = 0;
        // (armed once - not again each frame: keep_base flips the mark, and flipped every frame it ended as the game's own
        // value half the times the mouse or a touch let go - the game's next re-centres went unseen and the cursor stayed
        // where the touch left it, owner 2026-12-17, the Legion Go 2)
        if (tp->self != self || memcmp(tp->base, (const void *)(uintptr_t)(self + 0x6c), sizeof tp->base))
            tp->self = self, keep_base(tp, self);
        static float last_u = -1, last_v = -1;  // (the mouse moved it: its TouchEffect told it is in use, above)
        if (u != last_u || v != last_v) {
            last_u = u, last_v = v;
            if (guest_ptr(self, 0xd8)) {
                int32_t i = *(int32_t *)(uintptr_t)(self + 0xd0);
                if (i >= 0 && i < 2) atomic_store(&mouse_effect, *(uint64_t *)(uintptr_t)(self + 0xc8 + 8 * i));
            }
            atomic_store(&mouse_moved_ns, plat_now_ns());
        }
        tp->shown[0] = f[0], tp->shown[1] = f[1], tp->mouse = tp->from_mouse = true;
        if (lg && n++ % 30 == 0) LOG("[ct] mouse cursor at %.3f %.3f: angles %.2f %.2f (span %.2f x %.2f)\n", u, v, f[0], f[1], s, t);
        return;
    }
    original(c);  // (the motion's angles)
    const float game[2] = {f[0], f[1]};
    // (aiming with the stick or the touchpad - input.c input_ct_aim, owner 2026-12-07: one way at a time; player 2's
    // own, input_p2_aim, owner 2026-12-12 - the gyro left out: the cursor is only the offset below)
    extern int input_ct_aim(void), input_p2_aim(void);
    const int aim = p2 ? input_p2_aim() : input_ct_aim();
    if (aim == 1 || aim == 2) {
        f[0] = f[1] = f[2] = 0;
        ((float *)(uintptr_t)(self + 0x60))[0] = ((float *)(uintptr_t)(self + 0x60))[1] = 0;
    }
    const uint8_t *base = (const uint8_t *)(uintptr_t)(self + 0x6c);
    // (the cursor where the mouse left it, nothing else having moved it since, and no gyro: the game's re-centre - Plus,
    // the right stick's click - is ignored; with the mouse the cursor isn't re-centred: owner 2026-12-06)
    bool keep = tp->self == self && ct_cursor_mouse_placed(p2);
    if (tp->self != self || memcmp(tp->base, base, sizeof tp->base)) {
        if (lg && tp->self == self && (tp->off[0] || tp->off[1] || tp->mouse))
            LOG("[ct] cursor: re-centred by the game%s\n", keep ? " - ignored, the mouse placed it" : "");
        tp->self = self, keep_base(tp, self);
        if (!keep) tp->off[0] = tp->off[1] = 0, tp->mouse = tp->from_mouse = false;
    }
    if (tp->mouse) {  // (the mouse used last: the cursor goes on from its place)
        tp->mouse = false;
        tp->off[0] = tp->shown[0] - f[0], tp->off[1] = tp->shown[1] - f[1];
        ((float *)(uintptr_t)(self + 0x60))[0] = ((float *)(uintptr_t)(self + 0x60))[1] = 0;
        if (lg) LOG("[ct] cursor: from the mouse to the controller at %.2f %.2f\n", tp->shown[0], tp->shown[1]);
    }
    float dx = 0, dy = 0;
    // (the right stick, ZL held - input.c input_ct_stick_cursor; player 2's: input_players.c input_p2_stick_cursor)
    extern bool input_ct_stick_cursor(float *dx, float *dy), input_p2_stick_cursor(float *dx, float *dy);
    if (!first_person_now() && (p2 ? input_p2_stick_cursor(&dx, &dy) : input_ct_stick_cursor(&dx, &dy)) && (dx || dy)) {
        cursor_span(c, &s, &t);
        float ax = fmaxf(-s / 2, fminf(s / 2, tp->shown[0] + dx * s)), ay = fmaxf(-t / 2, fminf(t / 2, tp->shown[1] + dy * t));
        tp->off[0] = ax - f[0], tp->off[1] = ay - f[1];
        tp->shown[0] = ax, tp->shown[1] = ay;  // (the touchpad below goes on from there)
        tp->from_mouse = false;
        if (lg && n++ % 10 == 0) LOG("[ct] stick cursor %+.3f %+.3f: cursor angles %.2f %.2f\n", dx, dy, ax, ay);
    }
    dx = dy = 0;
    bool down = p2 ? input_p2_touchpad(&dx, &dy)
                   : !first_person_now() && input_ct_touchpad(&dx, &dy);  // (in first person the touchpad turns the view)
    if (aim != 2) down = false, dx = dy = 0;  // (the touchpad aims only when chosen)
    if (down || dx || dy) {
        cursor_span(c, &s, &t);
        float ax = tp->shown[0] + dx * speed * s, ay = tp->shown[1] - dy * speed * 0.5f * (16.0f / 9.0f) * t;
        ax = fmaxf(-s / 2, fminf(s / 2, ax)), ay = fmaxf(-t / 2, fminf(t / 2, ay));
        tp->off[0] = ax - f[0], tp->off[1] = ay - f[1];
        if (dx || dy) tp->from_mouse = false;
        if (lg && (dx || dy) && n++ % 10 == 0) LOG("[ct] player %d touchpad %+.3f %+.3f: cursor angles %.2f %.2f\n", p2 + 1, dx, dy, ax, ay);
    }
    f[0] += tp->off[0], f[1] += tp->off[1];
    tp->shown[0] = f[0], tp->shown[1] = f[1];
    static unsigned n2;  // (CTOAD_LOG_CURSOR: player 2's, twice a second)
    if (lg && p2 && n2++ % 30 == 0) LOG("[ct] player 2 cursor (aim %d): game %.2f %.2f, shown %.2f %.2f\n", aim, game[0], game[1], f[0], f[1]);
    // (CTOAD_LOG_GYRO: the cursor with it, each 6 frames - the game's angles, what is added to them, the edge's push,
    // the base pose's first angle, what R2 answers)
    static int gl = -1;
    static unsigned gn;
    if (gl < 0) gl = getenv("CTOAD_LOG_GYRO") != NULL;
    extern int renhdrum_ct_state(int player);
    if (gl && !p2 && gn++ % 6 == 0)
        LOG("[ct-cursor] t=%llu game %.3f %.3f %.3f off %.3f %.3f push %.3f %.3f base %.3f r2 %d\n",
            (unsigned long long)(plat_now_ns() / 1000000), game[0], game[1], f[2], tp->off[0], tp->off[1],
            ((float *)(uintptr_t)(self + 0x60))[0], ((float *)(uintptr_t)(self + 0x60))[1],
            *(float *)(uintptr_t)(self + 0x9c), renhdrum_ct_state(0));
}

// al::sendMsgTouchAssistTrig(receiver, sender): ZR pressed on something (the touch pointer's checkTouchFlag sends it),
// wrapped by the generator (tools/gen.py ORIGINAL_WRAPPERS_BY_BUILD). Some things the cursor holds have no pointer
// state of their own - KyoroHei, the wall-like Shy Guy (owner 2026-12-06: R2 felt nothing there): the pointer just
// waits while ZR stays held. So the press knocks R2, and from then until ZR is let go R2 feels as the thing's class
// says (stage_play reports it each frame) - owner 2026-12-07; the pointer's own states meanwhile come first but don't
// end it (NukkunHole: its ~0.6 s stroke as it came out left R2 quiet after):
// - KyoroHei (held_feel: while the cursor is on it, not from the press), and NukkunHole (the enemy hiding in a hole, as a plant: its stroke state lasts ~0.6 s when it comes out,
//   R2 went quiet while it was held hidden - owner 2026-12-07): a stroked Shy Guy (owner: "the same as the Shy Guy");
// - what the pointer does something to (a platform or a rock held, a box...): the knock, then its own state's effect. It
//   answers the press, or runs a pointer state right after it (tp_pressed_ns: pointer_state);
// - anything else (walls, floors, P switches, conveyors, gates...): nothing, the trigger loose (owner 2026-12-09: no
//   effect on what the cursor can't do anything to). Also TouchRotatePanel / Parts, the wheel and the panel it turns:
//   the cursor can't stop them (owner 2026-12-09).
// A Shy Guy itself has none of these: its knock / stroke states are its own. CTOAD_LOG_TRIGGER=1 logs what was
// pressed on (the receiving sensor's host, +0x40: its vtable as a main offset - tools/sym.py names it).
static void actor_class(uint64_t host, char *out, size_t n);
// Whose a touch pointer is: its controller port (+0x1c8, its DrcAssistDirector's +0xd4) against player 1's; the assist
// mode's one cursor is player 2's. Without a player 2, player 1's whatever it says.
static int pointer_player(uint64_t tp) {
    extern uint32_t input_p2_id(void);
    if (!input_p2_id() || !guest_ptr(tp, 0x1cc)) return 0;
    if (ct_shared_play()) return 1;
    int port = *(int32_t *)(uintptr_t)(tp + 0x1c8);
    return port >= 0 && port != atomic_load(&tp_main_port);
}
void ct_touch_trig(Cpu *c, GuestFn original) {
    uint64_t host = guest_ptr(c->x[0], 0x48) ? *(uint64_t *)(uintptr_t)(c->x[0] + 0x40) : 0;
    uint64_t tp = guest_ptr(c->x[1], 0x48) ? *(uint64_t *)(uintptr_t)(c->x[1] + 0x40) : 0;  // (the sender's)
    const int player = pointer_player(tp);
    if (tp) atomic_store(&tp_pointer[player], tp);
    original(c);
    if (!host) return;
    char cls[64];
    actor_class(host, cls, sizeof cls);
    bool enemy = !strcmp(cls, "NukkunHole");  // (KyoroHei: held_feel, while the cursor is on it)
    bool felt = (c->x[0] & 1) || enemy || !strcmp(cls, "KyoroHei");
    atomic_store(&tp_held_host[player], host), atomic_store(&tp_holding[player], enemy ? RH_TP_STROKE : 0);
    if (felt) renhdrum_ct_pointer(player, RH_TP_TOUCH);
    atomic_store(&tp_pressed_ns[player], felt || !strcmp(cls, "al::FixedMapParts") ? 0 : plat_now_ns());
    extern void ct_quiet_touch(uint64_t host);
    ct_quiet_touch(host);
    static int lg = -1;
    if (lg < 0) lg = getenv("CTOAD_LOG_TRIGGER") != NULL;
    uint64_t vt = guest_ptr(host, 8) ? *(uint64_t *)(uintptr_t)host : 0;
    if (lg && ct_main_base)
        LOG("[trigger] ZR on actor %llx: %s (vtable main+%llx)\n", (unsigned long long)host, cls,
            (unsigned long long)(vt ? vt - ct_main_base : 0));
}

// al::sendMsgScreenPointTarget(message, screen pointer, target), wrapped by the generator too: the touch pointer sends each
// thing under it that isn't solid (coins, plants, items, enemies; the target's host +0x40) its messages, every frame it
// is on it. From it (owner 2026-12-09):
// - what the cursor is on now (cursor_on): a coin touched spins on by itself for 1.1 s, and R2 went on with it when the
//   cursor was on something else already (pointer_state).
// - the plants to pull out (PullOutObj and its kind, FlowerRhythm): they shake when touched but answer "not touched", so
//   the pointer runs no state and R2 felt nothing. Each shake - their state's nerve just set by the message (al::
//   NerveKeeper +0x18, its step, -1 until it runs) - knocks R2, as a thing pressed.
// - the items that answer "touched" and do nothing with it (their receiveMsgScreenPoint is only that answer): the double
//   cherry (DoubleMario), the mushrooms, the pickaxe; the dragon boss too (BossFire, BossFireDown), the
//   lava's fish (MagmaFish). The pointer strokes them, R2 felt an enemy: nothing now
//   (only_answers, pointer_state). The controller's own short rumble there ("CursorTouchTrigger", on lava too) is the
//   game's and stays: only the triggers are ours (owner 2026-12-09).
static struct { _Atomic uint64_t host, ns; } on_now[2][8];
static _Atomic unsigned on_next[2];
static void cursor_on_note(int player, uint64_t host) {
    uint64_t now = plat_now_ns();
    for (int i = 0; i < 8; i++)
        if (atomic_load(&on_now[player][i].host) == host) { atomic_store(&on_now[player][i].ns, now); return; }
    unsigned i = atomic_fetch_add(&on_next[player], 1) % 8;
    atomic_store(&on_now[player][i].host, host), atomic_store(&on_now[player][i].ns, now);
}
static bool cursor_on(int player, uint64_t host) {  // (within 4 frames)
    for (int i = 0; host && i < 8; i++)
        if (atomic_load(&on_now[player][i].host) == host) return plat_now_ns() - atomic_load(&on_now[player][i].ns) < 66000000ull;
    return false;
}
static bool cursor_on_class(int player, const char *name) {
    for (int i = 0; i < 8; i++) {
        uint64_t host = atomic_load(&on_now[player][i].host);
        char cls[64];
        if (!cursor_on(player, host)) continue;
        actor_class(host, cls, sizeof cls);
        if (!strcmp(cls, name)) return true;
    }
    return false;
}
// (the pointer's target answered: one of those items, or anything else)
static _Atomic uint64_t answer_item_ns[2], answer_other_ns[2];
static bool only_answers(uint64_t host) {
    static const char *const items[] = {"DoubleMario", "KinokoBig", "KinokoOneUp", "KinokoSuper", "KinokoTreasure", "PickaxeItem",
                                        "BossFire", "BossFireDown", "MagmaFish"};
    static _Atomic uint64_t cache[64];  // (the vtable, bit 0: one of them)
    uint64_t vt = guest_ptr(host, 8) ? *(uint64_t *)(uintptr_t)host : 0;
    if (!vt) return false;
    _Atomic uint64_t *e = &cache[vt >> 4 & 63];
    uint64_t v = atomic_load(e);
    if ((v & ~1ull) == vt) return v & 1;
    char cls[64];
    actor_class(host, cls, sizeof cls);
    bool is = false;
    for (unsigned i = 0; i < sizeof items / sizeof *items; i++) is |= !strcmp(cls, items[i]);
    atomic_store(e, vt | is);
    return is;
}
// The nerve keeper of a plant's shaking, 0 for anything else
static uint64_t plant_keeper(uint64_t host) {
    static _Atomic uint64_t plant_vt[8], other_vt[64];
    static _Atomic unsigned nplant, nother;
    static _Atomic uint8_t plant_at[8];  // (its state's offset; 0: the actor itself)
    uint64_t vt = guest_ptr(host, 0x118) ? *(uint64_t *)(uintptr_t)host : 0;
    if (!vt) return 0;
    for (int i = 0; i < 64; i++) if (atomic_load(&other_vt[i]) == vt) return 0;
    int k = 0;
    while (k < 8 && atomic_load(&plant_vt[k]) != vt) k++;
    if (k == 8) {
        static const struct { const char *cls; int at; } plants[] = {
            {"PullOutObj", 0x110}, {"PullOutRadishBig", 0x108}, {"PullOutKinopicoNpc", 0x108}, {"FlowerRhythm", 0}};
        char cls[64];
        actor_class(host, cls, sizeof cls);
        int f = 0;
        while (f < 4 && strcmp(cls, plants[f].cls)) f++;
        if (f == 4) { atomic_store(&other_vt[atomic_fetch_add(&nother, 1) % 64], vt); return 0; }
        k = (int)(atomic_fetch_add(&nplant, 1) % 8);
        atomic_store(&plant_at[k], plants[f].at / 8), atomic_store(&plant_vt[k], vt);
        LOG("[trigger] a plant under the cursor: %s\n", cls);
    }
    int at = atomic_load(&plant_at[k]) * 8;
    uint64_t state = at ? *(uint64_t *)(uintptr_t)(host + at) : 0;  // (al::NerveExecutor: its keeper +8; al::LiveActor's +0x88)
    uint64_t keeper = at ? (guest_ptr(state, 16) ? *(uint64_t *)(uintptr_t)(state + 8) : 0) : *(uint64_t *)(uintptr_t)(host + 0x88);
    return guest_ptr(keeper, 0x1c) ? keeper : 0;
}
void ct_screen_point(Cpu *c, GuestFn original) {
    extern uint64_t input_buttons_now(void), input_p2_buttons_now(void);
    uint64_t sp = c->x[1], host = guest_ptr(c->x[2], 0x48) ? *(uint64_t *)(uintptr_t)(c->x[2] + 0x40) : 0;
    if (!host) { original(c); return; }
    // (whose: DrcTouchPointer's screen pointer is its +0x118)
    uint64_t tp2 = atomic_load(&tp_pointer[1]);
    extern uint32_t input_p2_id(void);
    int player = input_p2_id() && (ct_shared_play() || (guest_ptr(tp2, 0x120) && *(uint64_t *)(uintptr_t)(tp2 + 0x118) == sp));
    cursor_on_note(player, host);
    uint64_t keeper = plant_keeper(host);
    bool waits = keeper && *(int32_t *)(uintptr_t)(keeper + 0x18) < 0;
    original(c);
    if (c->x[0] & 1) atomic_store(only_answers(host) ? &answer_item_ns[player] : &answer_other_ns[player], plat_now_ns());
    if (keeper && !waits && *(int32_t *)(uintptr_t)(keeper + 0x18) < 0 &&
        ((player ? input_p2_buttons_now() : input_buttons_now()) >> BIND_ZR & 1))
        renhdrum_ct_pointer(player, RH_TP_TOUCH);
}

// Things touched (ZR, ct_touch_trig) whose pointer then ran none of its own states within 0.3 s - as KyoroHei, the
// wall-like Shy Guy: R2 feels them by their class there, the knock for any other (owner 2026-12-07: find the others
// in normal play, not each enemy by hand). Logged once per class, always: "[trigger] no pointer state: <class>" - the
// class from its vtable's symbol (loader_object_at).
// Things the pointer touches without that message don't show here.
static _Atomic uint64_t quiet_host, quiet_ns;
void ct_quiet_touch(uint64_t host) { atomic_store(&quiet_ns, plat_now_ns()), atomic_store(&quiet_host, host); }
static void actor_class(uint64_t host, char *out, size_t n) {
    snprintf(out, n, "?");
    uint64_t vt = guest_ptr(host, 8) ? *(uint64_t *)(uintptr_t)host : 0;
    const char *nm = vt ? loader_object_at(vt, NULL) : NULL;  // ("_ZTV" + the class, mangled: 8KyoroHei, N2al13FixedMapPartsE)
    if (!nm || strncmp(nm, "_ZTV", 4)) return;
    const char *q = nm + 4;
    bool nested = *q == 'N';
    if (nested) q++;
    size_t o = 0;
    while (*q >= '0' && *q <= '9' && o + 1 < n) {
        int l = atoi(q);
        while (*q >= '0' && *q <= '9') q++;
        o += snprintf(out + o, n - o, "%s%.*s", o ? "::" : "", l, q);
        q += l;
        if (!nested || o >= n) break;
    }
}
// What the touch pointer is on this frame while ZR is held: the host of the sensor it hit (DrcTouchPointer +0x128,
// cleared and found again each frame by calcHitPosAndNormal; +0x120 keeps the last one). 0: nothing solid, or no pointer.
static uint64_t pointed_host(int player) {
    uint64_t tp = atomic_load(&tp_pointer[player]), vt = guest_ptr(tp, 0x160) ? *(uint64_t *)(uintptr_t)tp : 0;
    static uint64_t pointer_vt;
    if (!vt) return 0;
    if (vt != pointer_vt) {  // (a level left: its pointer's memory may be anything's)
        const char *nm = loader_object_at(vt, NULL);
        if (!nm || strcmp(nm, "_ZTV15DrcTouchPointer")) return 0;
        pointer_vt = vt;
    }
    uint64_t sensor = *(uint64_t *)(uintptr_t)(tp + 0x128);
    return guest_ptr(sensor, 0x48) ? *(uint64_t *)(uintptr_t)(sensor + 0x40) : 0;
}

// R2 while ZR is held, each frame (owner 2026-12-09: rubbing an enemy "sometimes works, sometimes not"):
// - KyoroHei, which runs no pointer state: felt while the cursor is on it, also when ZR was pressed beside it and the
//   cursor came onto it after (only the press counted before); it ends as the cursor leaves it (0.1 s, renhdrum.c). NukkunHole:
//   from the press (ct_touch_trig) while the cursor is on its hole or on the plant come out of it (Nukkun).
// - a Shy Guy: its stroke state stops for 0.1 - 0.25 s about every 1.4 s while it is still held: felt on through it. Only
//   after a stroke of 0.2 s at least: some things (AssistSlideMapParts) take one frame's only.
static _Atomic uint64_t stroke_from_ns[2], stroke_ns[2];  // (the pointer's own stroke state: its run's start, its last frame)
static void held_feel(int player) {
    extern uint64_t input_buttons_now(void);
    extern uint64_t input_p2_buttons_now(void);
    static struct { uint64_t vt; bool kyoro, held; } seen[2];
    __typeof__(seen[0]) *s = &seen[player];
    if (!((player ? input_p2_buttons_now() : input_buttons_now()) >> BIND_ZR & 1)) {
        atomic_store(&tp_holding[player], 0), atomic_store(&stroke_ns[player], 0), s->held = false;
        return;
    }
    uint64_t now = plat_now_ns(), host = pointed_host(player), vt = guest_ptr(host, 8) ? *(uint64_t *)(uintptr_t)host : 0;
    if (vt && vt != s->vt) {
        char cls[64];
        actor_class(host, cls, sizeof cls);
        s->vt = vt, s->kyoro = !strcmp(cls, "KyoroHei");
    }
    bool on_kyoro = vt && s->kyoro && s->held;  // (the press's first frame still has what the last press was on)
    s->held = true;
    // (a pointer state of its own running - within 0.1 s - comes first: the piranha plant stroked after ZR landed on the
    // scenery behind it, owner 2026-12-07)
    if (now - atomic_load(&tp_state_ns[player]) <= 100000000ull) return;
    uint64_t last = atomic_load(&stroke_ns[player]);
    bool bridged = last && now - last < 160000000ull && last - atomic_load(&stroke_from_ns[player]) >= 200000000ull;
    bool on_held = atomic_load(&tp_holding[player]) &&
                   ((host && host == atomic_load(&tp_held_host[player])) || cursor_on_class(player, "Nukkun"));
    if (on_held) renhdrum_ct_pointer(player, atomic_load(&tp_holding[player]));
    else if (on_kyoro || bridged) renhdrum_ct_pointer(player, RH_TP_STROKE);
}

// CTOAD_LOG_TRIGGER=1: while ZR is held, each change of what the pointer is on (player 1's, pointed_host:
// its class) and of what R2 answers - to find the things whose effect stops while they are still held.
static void held_log(void) {
    static int lg = -1;
    if (lg < 0) lg = getenv("CTOAD_LOG_TRIGGER") != NULL;
    if (!lg) return;
    extern uint64_t input_buttons_now(void);
    extern int renhdrum_ct_state(int player);
    static uint64_t was_host = 1, since;
    static int was_state = -1;
    static bool was_held;
    uint64_t now = plat_now_ns();
    if (!(input_buttons_now() >> BIND_ZR & 1)) {
        if (was_held) LOG("[trigger] t=%llu ZR let go after %llu ms\n", (unsigned long long)(now / 1000000),
                          (unsigned long long)((now - since) / 1000000));
        was_held = false, was_host = 1, was_state = -1;
        return;
    }
    if (!was_held) was_held = true, since = now;
    uint64_t host = pointed_host(0);
    int st = renhdrum_ct_state(0);
    if (host == was_host && st == was_state) return;
    was_host = host, was_state = st;
    char cls[64];
    actor_class(host, cls, sizeof cls);
    LOG("[trigger] t=%llu held %llu ms: on %s %llx, R2 state %d\n", (unsigned long long)(now / 1000000),
        (unsigned long long)((now - since) / 1000000), host ? cls : "nothing solid", (unsigned long long)host, st);
}
static void quiet_touch_check(void) {
    uint64_t host = atomic_load(&quiet_host), t = atomic_load(&quiet_ns), now = plat_now_ns();
    if (!host || now - t < 300000000ull) return;
    atomic_store(&quiet_host, 0);
    if (atomic_load(&tp_state_ns[0]) >= t || atomic_load(&tp_state_ns[1]) >= t) return;  // (a state of its own: the pointer's effect)
    uint64_t vt = guest_ptr(host, 8) ? *(uint64_t *)(uintptr_t)host : 0;
    static uint64_t seen[64];
    static int nseen;
    for (int i = 0; i < nseen; i++) if (seen[i] == vt) return;
    if (nseen < 64) seen[nseen++] = vt;
    char cls[64];
    actor_class(host, cls, sizeof cls);
    LOG("[trigger] no pointer state: %s (vtable main+%llx)\n", cls,
        (unsigned long long)(vt && ct_main_base ? vt - ct_main_base : 0));
}

// Native HDR, its calibration and the color grading (1.1.0, owner 2026-12-11): written and tried, then turned off -
// the game's SDR art looked "plastic" in HDR on the owner's display. The code stays (exec.c glow_comp finds the game's
// tone mapping draw, translate.c comp_main, menu.mm's HDR / Color grading rows and hdr_cal_draw); the menu hides them
// and ct_settings keeps them off. CTOAD_HDR_MENU=1 shows them again, for development.
bool ct_hdr_offered(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("CTOAD_HDR_MENU");
        on = e && *e == '1';
    }
    return on;
}
// Accessibility > Touch screen (Auto / Touch / Mouse: what the tutorials show for the mouse's clicks): written, then
// hidden by the owner for now (2026-12-16) - Auto always (ct_settings). CTOAD_TOUCH_MENU=1 shows it, for development.
bool ct_touch_menu_offered(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("CTOAD_TOUCH_MENU");
        on = e && *e == '1';
    }
    return on;
}

// The settings Captain Toad's menu doesn't show (runtime/ui/menu.mm: Odyssey's own code, or effects found by how
// Odyssey draws them) kept at the Switch's, whatever a settings file says: none of them is tested on this game.
void ct_settings(void) {  // (also after the menu's Restore defaults)
    g_settings.temporal_off = 1;           // (DLSS, FSR 2-4, XeSS: they need the camera Odyssey's code hands over)
    g_settings.frame_gen = FG_OFF;
    g_settings.ambient_occlusion = 0;      // (the same camera)
#ifndef __APPLE__
    if (g_settings.upscaler != UPSCALE_FSR1 && g_settings.upscaler != UPSCALE_MITCHELL) g_settings.upscaler = UPSCALE_BILINEAR;
#endif
    g_settings.bloom_quality = 0;
    g_settings.motion_blur = true;
    g_settings.shadow_soft = 0;
    g_settings.hud_quality = 0;
    g_settings.fast_arrival = false;
    if (!ct_touch_menu_offered()) g_settings.touch_screen = 0;  // (hidden: Auto)
    // (button icons: the Accessibility page's Button prompts, nvn/kbprompts.c.) CTOAD_PROMPTS=switch|xbox|playstation|
    // keyboard: one of them always, whatever the setting (tests)
    if (getenv("CTOAD_PROMPTS")) {
        const char *e = getenv("CTOAD_PROMPTS");
        g_settings.prompts = !strcmp(e, "switch") ? PROMPTS_SWITCH : !strcmp(e, "xbox") ? PROMPTS_XBOX :
                             !strcmp(e, "playstation") ? PROMPTS_PLAYSTATION : !strcmp(e, "keyboard") ? PROMPTS_KEYBOARD : PROMPTS_AUTO;
    }
    g_settings.amiibo = 0;
    if (!ct_hdr_offered()) {  // (HDR and color grading: off and hidden - ct_hdr_offered)
        g_settings.hdr = false;
        g_settings.grade_exposure = 100;
        g_settings.grade_highlights = g_settings.grade_shadows = g_settings.grade_contrast = 50;
        g_settings.grade_saturation = g_settings.grade_highlight_sat = g_settings.grade_bloom = 50;
        g_settings.grade_blowout = g_settings.grade_flare = 0;
    }
    // (owner 2026-12-06: not in the menu - Discord, and the Performance tab's experimental options, at their defaults)
    g_settings.discord_presence = false;
    g_settings.early_fences = 1;           // (Early frame hand-off: always on)
    g_settings.memory = MEMORY_NORMAL;     // (Memory use: Normal)
    g_settings.low_gpu_memory = false;
    g_settings.warmup = WARMUP_AUTO;       // (Warm-up at start: Short)
    g_settings.record_thread = -1;         // (Auto: off - exec.c dq_enabled)
    g_settings.shader_known_only = false;
    g_settings.shader_preload = false;
}

// The touch pointer's states on the DualSense's R2 trigger (renhdrum.c triggers_frame): DrcTouchPointer's nerves, as
// the game calls them (their execute: virtual, no name - `ldr x0, [x1]; b exeX`, or the state inlined after
// `str x19, [sp, #-0x20]!; ...; ldr x19, [x1]`, each starting its own action: "Throw", "Stroke", "BurnLoop", "Hold"),
// each checked in place. Each reports its state, then runs as before. Also a coin spun with the pointer (owner
// 2026-12-07: it shows, it is held with ZR and spins on): ItemStateAssistRotate's spinning nerve (exeSpin; the
// pointer meanwhile knocks each frame). Its slowing (exeLerp) left out: owner, no slowing feel.
static const struct { uint32_t off; const char *exe; int state; } tp_nerves[] = {
    {0x131090, "_ZN15DrcTouchPointer8exeKnockEv", RH_TP_KNOCK},
    {0x1310a0, "_ZN15DrcTouchPointer16exeGrabItemStartEv", RH_TP_GRAB_START},
    {0x131080, "_ZN15DrcTouchPointer11exeGrabItemEv", RH_TP_GRAB},
    {0x130c80, NULL, RH_TP_THROW},
    {0x130cf0, NULL, RH_TP_STROKE},
    {0x130d50, NULL, RH_TP_BURN},
    {0x130db0, NULL, RH_TP_HOLD},
    {0x14c370, "_ZN21ItemStateAssistRotate7exeSpinEv", RH_TP_SPIN},
};
#define TP_N (int)(sizeof tp_nerves / sizeof tp_nerves[0])
static GuestFn tp_original[TP_N];
static void stroke_frame(int player) {  // (held_feel)
    uint64_t now = plat_now_ns();
    if (now - atomic_load(&stroke_ns[player]) > 100000000ull) atomic_store(&stroke_from_ns[player], now);
    atomic_store(&stroke_ns[player], now);
}
// A nerve's execute called (x1 its keeper, the pointer first in it) with one of those states: whose R2 it is. A coin's
// spin has no pointer: the player's whose cursor is on it (its state's actor, +0x18), nobody's when it only spins on.
static void pointer_state(Cpu *c, int state) {
    int player = 0;
    uint64_t self = guest_ptr(c->x[1], 8) ? *(uint64_t *)(uintptr_t)c->x[1] : 0;
    if (state == RH_TP_SPIN) {
        uint64_t coin = guest_ptr(self, 0x20) ? *(uint64_t *)(uintptr_t)(self + 0x18) : 0;
        player = cursor_on(1, coin);
        if (!player && !cursor_on(0, coin)) return;
    } else if (self) {
        player = pointer_player(self);
        atomic_store(&tp_pointer[player], self);
        if (state == RH_TP_BURN) return;  // (the cursor on lava: nothing, the trigger loose - owner 2026-12-09)
        if (state == RH_TP_KNOCK || state == RH_TP_STROKE || state == RH_TP_HOLD) {
            uint64_t item = atomic_load(&answer_item_ns[player]);
            if (plat_now_ns() - item < 66000000ull && atomic_load(&answer_other_ns[player]) < item) return;
        }
        uint64_t pressed = atomic_exchange(&tp_pressed_ns[player], 0);
        if ((state == RH_TP_HOLD || state == RH_TP_STROKE) && pressed && plat_now_ns() - pressed < 100000000ull) {
            atomic_store(&tp_state_ns[player], plat_now_ns());  // (the press's knock first; the state from the next frame on)
            renhdrum_ct_pointer(player, RH_TP_TOUCH);
            return;
        }
    }
    atomic_store(&tp_state_ns[player], plat_now_ns());
    if (state == RH_TP_STROKE) stroke_frame(player);
    renhdrum_ct_pointer(player, state);
}
#define TP_HOOK(i) \
    static void tp_hook##i(Cpu *c) { pointer_state(c, tp_nerves[i].state); tp_original[i](c); }
TP_HOOK(0) TP_HOOK(1) TP_HOOK(2) TP_HOOK(3) TP_HOOK(4) TP_HOOK(5) TP_HOOK(6) TP_HOOK(7)
static void (*const tp_hooks[TP_N])(Cpu *) = {tp_hook0, tp_hook1, tp_hook2, tp_hook3, tp_hook4, tp_hook5, tp_hook6,
                                              tp_hook7};
static void tp_install(Module *m) {
    int n = 0;
    for (int i = 0; m && i < TP_N; i++) {
        uint64_t a = m->base + tp_nerves[i].off;
        const uint32_t *w = (const uint32_t *)(uintptr_t)a;
        bool ok;
        if (tp_nerves[i].exe) {
            uint64_t exe = loader_find_symbol(tp_nerves[i].exe);
            int32_t imm = (int32_t)(w[1] << 6) >> 6;
            ok = exe && w[0] == 0xf9400020u && (w[1] >> 26) == 0x05 && a + 4 + (int64_t)imm * 4 == exe;
        } else
            ok = w[0] == 0xf81e0ff3u && w[3] == 0xf9400033u;
        if (ok && (tp_original[i] = dispatch_lookup(a))) hle_override(a, tp_hooks[i], "Captain Toad: the touch pointer on R2"), n++;
    }
    LOG("[ct] hooks: touch pointer states for the R2 trigger: %d of %d\n", n, TP_N);
}

// The pause menu without its camera and (?) buttons (owner 2026-12-10): what the camera's window sets is in our menu
// (Accessibility: stage_control below) and the controls guide is its Layout tab. PauseMenu::control (virtual, each tick
// after the menu's own step) turns the two off as the game does Restart in the levels without one - the buttons' own
// function (vtable +0x90), after which the cursor passes over them, drawn faint - and hides their panes. Each tick, as the menu shows all its buttons again
// when it opens and after a change between one and two players; +0x98 tells whether one is off already.
static GuestFn original_pause_control;
static uint64_t fn_group_button, fn_hide_pane;
static void hide_pane(Cpu *c, uint64_t layout, const char *pane) {  // (layout: its IUseLayout)
    c->x[0] = layout, c->x[1] = (uint64_t)(uintptr_t)pane;
    guest_call(c, fn_hide_pane);
}
// The two-player modes: offered from version 1.1.0 (owner 2026-12-14; hidden in 1.0, owner 2026-12-10). The game's
// three ways in, closed when they aren't offered: the pause menu's button, and "-" in the level book and in the title
// menu. A mode is never in the save: a game always starts with one player. CTOAD_TWO_PLAYERS=0 hides them (tests).
bool ct_two_players_offered(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("CTOAD_TWO_PLAYERS");
        on = !(e && *e == '0');
    }
    return on;
}
static void pause_control(Cpu *c) {
    // (the buttons' names in the game: "camera", in Japanese; the last two: to two players and to one)
    static const char *const gone[4] = {"\xe3\x82\xab\xe3\x83\xa1\xe3\x83\xa9", "Help", "P2Continue", "P1Continue"};
    static const char *const panes[3] = {"FrameSetting", "FrameSettingHelp", "FrameSetting1P2P"};  // (PauseMenu.bflyt)
    int buttons = ct_two_players_offered() ? 2 : 4;
    uint64_t self = c->x[0], lr = c->x[30];
    original_pause_control(c);
    uint64_t group = guest_ptr(self + 0x140, 8) ? *(uint64_t *)(uintptr_t)(self + 0x140) : 0;
    for (int i = 0; i < buttons && guest_ptr(group, 0x20); i++) {
        if (i < 3) hide_pane(c, self + 8, panes[i]);
        c->x[0] = group, c->x[1] = (uint64_t)(uintptr_t)gone[i];
        guest_call(c, fn_group_button);
        uint64_t b = c->x[0];
        if (!guest_ptr(b, 8)) continue;
        uint64_t vt = *(uint64_t *)(uintptr_t)b;
        guest_call(c, *(uint64_t *)(uintptr_t)(vt + 0x98));
        if (c->x[0] & 1) continue;
        c->x[0] = b;
        guest_call(c, *(uint64_t *)(uintptr_t)(vt + 0x90));
    }
    c->x[30] = lr;
}

// The camera's directions (our menu's Accessibility). The game keeps them in the save (GameDataFile +0x0C: bit 0 up /
// down, 1 left / right, 4 up / down in first person), where its pause menu's window put them, and StageScene::control
// gives them to the camera every tick: ours go there before it. Until the settings have them (the first level played
// with this version) they are taken from the save, so what the player had chosen stays.
static GuestFn original_stage_control;
static uint64_t fn_data_accessor;
static void stage_control(Cpu *c) {
    uint64_t self = c->x[0], lr = c->x[30], holder = 0;
    c->x[0] = (uint64_t)(uintptr_t)&holder, c->x[1] = self + 0x20;  // (its IUseSceneObjHolder)
    guest_call(c, fn_data_accessor);
    uint64_t file = guest_ptr(holder, 0x18) ? *(uint64_t *)(uintptr_t)(holder + 0x10) : 0;
    if (guest_ptr(file, 0x10)) {
        uint8_t *f = (uint8_t *)(uintptr_t)(file + 0x0c);
        if (!g_settings.camera_invert_set) {
            g_settings.camera_invert_y = *f & 1, g_settings.camera_invert_x = *f >> 1 & 1;
            g_settings.camera_invert_first_y = *f >> 4 & 1;
            g_settings.camera_invert_set = true;
            settings_save();
            LOG("[ct] camera directions taken from the save: x %d y %d first person y %d\n", g_settings.camera_invert_x,
                g_settings.camera_invert_y, g_settings.camera_invert_first_y);
        }
        *f = (uint8_t)((*f & ~0x13) | (g_settings.camera_invert_y ? 1 : 0) | (g_settings.camera_invert_x ? 2 : 0) |
                       (g_settings.camera_invert_first_y ? 0x10 : 0));
    }
    c->x[0] = self, c->x[30] = lr;
    original_stage_control(c);
}

// The level book's and the title menu's "-" (their text at the top: the pane 2PShareInfo). The book takes it only with
// its flag +0x1A0 set (validateModeChange, allowed by +0x1A1): both kept off before each tick. The title menu has no
// flag: the state "-" takes it to, PreModeChange, goes straight back to Wait, and nothing has happened yet by then.
static GuestFn original_book_movement, original_season_wait;
static void book_movement(Cpu *c) {
    uint64_t self = c->x[0], lr = c->x[30];
    *(uint8_t *)(uintptr_t)(self + 0x1a0) = *(uint8_t *)(uintptr_t)(self + 0x1a1) = 0;
    original_book_movement(c);
    hide_pane(c, self + 8, "2PShareInfo");
    c->x[30] = lr;
}
static GuestFn original_opening_appear;
static void opening_appear(Cpu *c) {  // (WipeOpening, the curtain between the two: it has the text as well)
    uint64_t self = c->x[0], lr = c->x[30];
    original_opening_appear(c);
    hide_pane(c, self + 8, "2PShareInfo");
    c->x[30] = lr;
}
static void season_text_hidden(Cpu *c, uint64_t self) {
    if (!ct_two_players_offered() && fn_hide_pane) hide_pane(c, self + 8, "2PShareInfo");
}
static void season_wait(Cpu *c) {  // (the nerve's execute: x1 the keeper, its first field the SeasonSelect)
    uint64_t self = guest_ptr(c->x[1], 8) ? *(uint64_t *)(uintptr_t)c->x[1] : 0, lr = c->x[30];
    original_season_wait(c);
    if (guest_ptr(self, 0x150)) season_text_hidden(c, self);
    c->x[30] = lr;
}
static void season_mode_change(Cpu *c) {
    uint64_t self = guest_ptr(c->x[1], 8) ? *(uint64_t *)(uintptr_t)c->x[1] : 0, lr = c->x[30];
    if (!guest_ptr(self, 0x150)) return;
    c->x[0] = self, c->x[1] = vr_wait;
    guest_call(c, vr_set_nerve);
    c->x[30] = lr;
}
// A nerve's execute (`ldr x0, [x1]; b exe`, a virtual function without a name), found in its vtable; 0: not that nerve
static uint64_t nerve_execute(uint64_t nerve, const char *exe_name) {
    uint64_t exe = loader_find_symbol(exe_name), vt = guest_ptr(nerve, 8) ? *(uint64_t *)(uintptr_t)nerve : 0;
    for (int i = 0; exe && i < 4 && guest_ptr(vt, 32); i++) {
        uint64_t a = ((uint64_t *)(uintptr_t)vt)[i];
        const uint32_t *w = guest_ptr(a, 8) ? (const uint32_t *)(uintptr_t)a : NULL;
        if (w && w[0] == 0xf9400020u && (w[1] >> 26) == 0x05 && a + 4 + (int64_t)((int32_t)(w[1] << 6) >> 6) * 4 == exe)
            return a;
    }
    return 0;
}
static void two_players_install(Module *m) {  // (after the title menu's and the pause menu's hooks)
    if (ct_two_players_offered()) {
        LOG("[ct] hooks: two players offered\n");
        return;
    }
    int n = 0;
    uint64_t book = loader_find_symbol("_ZN18CourseSelectLayout8movementEv");
    if (book && fn_hide_pane && (original_book_movement = dispatch_lookup(book)))
        hle_override(book, book_movement, "Captain Toad: no two players in the level book"), n++;
    uint64_t opening = loader_find_symbol("_ZN11WipeOpening6appearEv");
    if (opening && fn_hide_pane && (original_opening_appear = dispatch_lookup(opening)))
        hle_override(opening, opening_appear, "Captain Toad: no two players in the way to the level book"), n++;
    if (m && vr_wait_ok && fn_hide_pane) {
        uint64_t wait = nerve_execute(vr_wait, "_ZN12SeasonSelect7exeWaitEv");
        uint64_t change = nerve_execute(m->base + 0xfa7780, "_ZN12SeasonSelect16exePreModeChangeEv");
        if (wait && (original_season_wait = dispatch_lookup(wait)))
            hle_override(wait, season_wait, "Captain Toad: no two players in the title menu"), n++;
        if (change && dispatch_lookup(change))
            hle_override(change, season_mode_change, "Captain Toad: no two players in the title menu"), n++;
    }
    LOG("[ct] hooks: two players not offered: %d of 4, pause menu %s\n", n, original_pause_control ? "too" : "NOT");
}
static void pause_camera_install(void) {
    uint64_t pc = loader_find_symbol("_ZN9PauseMenu7controlEv"), sc = loader_find_symbol("_ZN10StageScene7controlEv");
    fn_group_button = loader_find_symbol("_ZNK11ButtonGroup9getButtonEPKc");
    fn_hide_pane = loader_find_symbol("_ZN2al8hidePaneEPNS_10IUseLayoutEPKc");
    fn_data_accessor = loader_find_symbol("_ZN22GameDataHolderAccessorC1EPKN2al18IUseSceneObjHolderE");
    // (both or none: the buttons go only if our menu does what they did)
    if (pc && sc && fn_group_button && fn_hide_pane && fn_data_accessor && (original_pause_control = dispatch_lookup(pc)) &&
        (original_stage_control = dispatch_lookup(sc))) {
        hle_override(pc, pause_control, "Captain Toad: the pause menu without the camera and (?) buttons");
        hle_override(sc, stage_control, "Captain Toad: the camera's directions");
    }
    LOG("[ct] hooks: pause menu buttons, camera directions %s\n", original_stage_control ? "on" : "off (not found)");
}

// The text's fonts as the game uses them: nvn/kbprompts.c font_widths (the DualSense's width in the Joy-Cons' places).
// nn::font::ResFontBase's GetGlyph / GetCharWidths / GetCharWidth (virtual: the text's layout and drawing) - the font
// file in memory at +0x18, each font told once.
static GuestFn original_font_fn[3];
static uint64_t fonts_seen[16];
static void font_seen(uint64_t self) {
    for (int i = 0; i < 16; i++) {
        if (fonts_seen[i] == self) return;
        if (!fonts_seen[i]) {
            fonts_seen[i] = self;
            extern void kbprompts_font_loaded(uint64_t file);
            uint64_t file = guest_ptr(self, 0x28) ? *(uint64_t *)(uintptr_t)(self + 0x18) : 0;
            if (guest_ptr(file, 16)) kbprompts_font_loaded(file);
            return;
        }
    }
}
static void font_glyph(Cpu *c) { font_seen(c->x[0]); original_font_fn[0](c); }
static void font_widths_fn(Cpu *c) { font_seen(c->x[0]); original_font_fn[1](c); }
static void font_width_fn(Cpu *c) { font_seen(c->x[0]); original_font_fn[2](c); }

// The tutorials' panel of the Joy-Con, ZR and a hand turning the controller (the keys turned with the gyro: the
// layout's DiagJoyconZR, GuideMessage's kind 9, "JoyconZR") is not shown with other icons than the Switch's (owner
// 2026-12-08): the tutorial is shown as the plain kind (10, "Joycon1player": the Joy-Con's picture - the mouse or the
// controller, nvn/kbprompts.c - and its text box). The kind is GuideMessage::startAppear's and startRestore's first
// argument, kept at +0x134 and read from there by setupGuideMessage, setText and setAlpha. Wrapped by the generator
// (tools/gen.py ORIGINAL_WRAPPERS_BY_BUILD): direct calls.
void ct_guide_type(Cpu *c, GuestFn original) {
    extern int kbprompts_resolved(void);
    if ((int32_t)c->x[1] == 9 && kbprompts_resolved() != PROMPTS_SWITCH) c->x[1] = 10;
    original(c);
}

// The layouts' text boxes' strings (eui::TextBoxEx::doSetString_, virtual: this, the string, its length, ...): the
// tutorials' own texts for the controls in use (hle/ct_texts.c)
static uint64_t fn_language;  // (al::getLanguageString: "EUes"; it changes x0, x8 and x9 alone)
static void texts_language(Cpu *c) {
    extern void ct_texts_language(const char *name);
    if (!fn_language) return;
    uint64_t x0 = c->x[0], x8 = c->x[8], x9 = c->x[9], lr = c->x[30];
    guest_call(c, fn_language);
    if (guest_ptr(c->x[0], 8)) ct_texts_language((const char *)(uintptr_t)c->x[0]);
    c->x[0] = x0, c->x[8] = x8, c->x[9] = x9, c->x[30] = lr;
}
static GuestFn original_text_set;
static void text_set(Cpu *c) {
    extern bool ct_text_for_controls(const uint16_t *s, size_t n, const uint16_t **out, size_t *out_n);
    const uint16_t *ours;
    size_t n;
    texts_language(c);
    if (guest_ptr(c->x[1], 2) && ct_text_for_controls((const uint16_t *)(uintptr_t)c->x[1], (uint16_t)c->x[2], &ours, &n))
        c->x[1] = (uint64_t)(uintptr_t)ours, c->x[2] = n;
    original_text_set(c);
}

// The windows with pages (WindowMessage: the book's tips; AmiiboWindowMessage: the hide-and-seek's) count and turn the
// pages of the text at +0x130 themselves: given the whole of ours before they appear (virtual). Until 2026-12-10 only
// the text box had ours, its first page, and the game's other pages followed it ("if you're playing in TV mode...").
static GuestFn original_window_appear[2];
static void window_appear(Cpu *c, int which) {
    extern bool ct_text_for_controls(const uint16_t *s, size_t n, const uint16_t **out, size_t *out_n);
    uint64_t self = c->x[0];
    if (guest_ptr(self, 0x144)) {
        uint64_t *text = (uint64_t *)(uintptr_t)(self + 0x130);
        const uint16_t *ours;
        size_t n;
        texts_language(c);
        if (guest_ptr(*text, 2) && ct_text_for_controls((const uint16_t *)(uintptr_t)*text, 0x4000, &ours, &n))
            *text = (uint64_t)(uintptr_t)ours;
    }
    original_window_appear[which](c);
}
static void window_message_appear(Cpu *c) { window_appear(c, 0); }
static void amiibo_window_appear(Cpu *c) { window_appear(c, 1); }

// GuideMessage (the levels' tutorials) is started with its text at +0x158; its Appear and Wait nerves' executes
// (main + 0xccd10, exeAppear inlined in it, no name; main + 0xccd90) are hooked.
static GuestFn original_guide_appear, original_guide_wait;
static uint64_t ga_set_text, ga_set_alpha;

// The window's text follows the controls in use while it is shown (owner 2026-12-09: started with the DualSense, then
// the mouse taken, it still said "slide a finger" with the mouse's icon in it). Run on each frame of its Appear and
// Wait nerves: the game's own text is kept (+0x158 when it isn't what was put there), and with other controls
// (kbprompts_resolved, input_ct_aim) the text for them is put there and in its box (GuideMessage::setText), from its
// first page, with the pages' timers as setupGuideMessage sets them.
// Two players on different devices (owner 2026-12-13, overlay-menu/tutorial-two-players-mockup.html, "alternate"):
// the tutorial goes from player 1's text to player 2's and back every TEXT_TURN_NS, from player 1's - its icons player
// 2's too then (nvn/kbprompts.c wanted_style). ct_text_player: whose text is shown (0 as long as no tutorial takes
// turns). Kept TEXT_KEEP_NS after the tutorial's last Appear / Wait frame: it fades out still showing that player's
// text, and its icons changed under it (owner 2026-12-13).
#define TEXT_TURN_NS 3000000000ull
#define TEXT_KEEP_NS 1000000000ull
static _Atomic int g_text_player;
static _Atomic uint64_t g_text_turn_ns;  // (a tutorial taking turns was last shown)
// The assist mode's minecart and cannon, player 2's: the game's prompts (throw, switch the view) are player 2's buttons
// (nvn/kbprompts.c: the sideways Joy-Con's glyphs turned into them)
bool ct_shared_ride(void) {
    const bool paused = plat_now_ns() - atomic_load(&play_ns) > 200000000ull;  // (no play frame: the pause, a menu)
    return ct_shared_play() && (truck_cursor_riding() || (paused && atomic_load(&ride_at_play)));
}
int ct_text_player(void) {
    if (ct_shared_ride()) return 1;
    return plat_now_ns() - atomic_load(&g_text_turn_ns) < TEXT_KEEP_NS ? atomic_load(&g_text_player) : 0;
}
// The balloons' own (below: their icons are pictures and a font of their own - nvn/kbprompts.c draws them for this
// player whatever a tutorial shows; owner 2026-12-13: a tutorial's turns didn't look right in them)
static _Atomic int g_balloon_player;
static _Atomic uint64_t g_balloon_ns;
int ct_balloon_player(void) {
    return plat_now_ns() - atomic_load(&g_balloon_ns) < TEXT_KEEP_NS ? atomic_load(&g_balloon_player) : 0;
}
// (a tutorial's - or a balloon's - turns now: its player 1's icons player 1's own, not the device used last)
bool ct_turns_active(bool balloon) {
    return plat_now_ns() - atomic_load(balloon ? &g_balloon_ns : &g_text_turn_ns) < TEXT_KEEP_NS;
}
// The tutorial shown is of the kind with the right Joy-Con alone (GuideMessage +0x134 - setupGuideMessage's kind - 17:
// its state 2Player_SingleJoyPointer, the assist mode's player 2 cursor tutorials; 19, TouchRotate2P, has the pair):
// nvn/kbprompts.c pad_pic draws the controller in the middle of that picture
static _Atomic uint64_t g_right_alone_ns;
bool ct_guide_right_alone(void) { return plat_now_ns() - atomic_load(&g_right_alone_ns) < TEXT_KEEP_NS; }
static void guide_text_sync(Cpu *c, uint64_t host) {
    extern bool ct_text_for_controls(const uint16_t *s, size_t n, const uint16_t **out, size_t *out_n);
    extern int kbprompts_resolved_for(int player), input_ct_aim(void), input_p2_aim(void), ct_text_pages(const uint16_t *s);
    extern uint32_t input_p2_id(void);
    static struct { uint64_t host, game, shown, t0; int mode; int8_t pages; } win[8];  // (the windows: one or two)
    static unsigned next;
    if (!guest_ptr(host, 0x168)) return;
    if (*(int32_t *)(uintptr_t)(host + 0x134) == 17) atomic_store(&g_right_alone_ns, plat_now_ns());
    uint64_t text = *(uint64_t *)(uintptr_t)(host + 0x158);
    // (and player 1's touch on the screen: the touch's text with the same icons - the Legion Go 2's tutorials stayed the
    // controller's, owner 2026-12-16)
    extern bool kbprompts_touch_p1(void);
    const int key1 = (kbprompts_resolved_for(0) * 4 + input_ct_aim()) * 2 + kbprompts_touch_p1();
    const bool two = input_p2_id() && ct_two_players();
    const int key2 = two ? kbprompts_resolved_for(1) * 4 + input_p2_aim() : key1;
    int mode = key1, k = 0;
    while (k < 8 && win[k].host != host) k++;
    // (a text of ours is in this program, not in the game's memory: guest_ptr refuses it - it stopped here after the
    // first change, and no other came)
    if (!(k < 8 && text && win[k].shown == text) && !guest_ptr(text, 2)) return;
    if (k == 8) k = (int)(next++ % 8), win[k].host = host, win[k].shown = 0;
    bool started = win[k].shown != text;  // (a text the game has just put there: its box has the one for these controls)
    if (started) win[k].game = win[k].shown = text, win[k].pages = *(int8_t *)(uintptr_t)(host + 0x150), win[k].t0 = plat_now_ns();
    // (the assist mode: a tutorial about the cursor is player 2's alone - ct_texts.c ct_text_cursor_only)
    extern bool ct_text_cursor_only(const uint16_t *s);
    const bool p2_only = two && ct_shared_play() && ct_text_cursor_only((const uint16_t *)(uintptr_t)win[k].game);
    if (key2 != key1 || p2_only) {  // (whose turn: player 1's first)
        uint64_t now = plat_now_ns();
        int player = p2_only ? 1 : (int)((now - win[k].t0) / TEXT_TURN_NS & 1);
        atomic_store(&g_text_player, player), atomic_store(&g_text_turn_ns, now);
        if (player) mode = 100 + key2;
    } else atomic_store(&g_text_player, 0);
    if (!started && win[k].mode == mode) return;
    win[k].mode = mode;
    const uint16_t *ours;
    size_t n;
    // (a text of ours: the window's own copy too - its pages (+0x150 count, +0x151 the one shown, +0x160 its start)
    // were counted in the game's: the game's next pages would follow ours)
    bool mine = ct_text_for_controls((const uint16_t *)(uintptr_t)win[k].game, 0x4000, &ours, &n);
    uint64_t want = mine ? (uint64_t)(uintptr_t)ours : win[k].game;
    if (want == text) return;
    *(uint64_t *)(uintptr_t)(host + 0x158) = *(uint64_t *)(uintptr_t)(host + 0x160) = win[k].shown = want;
    *(int8_t *)(uintptr_t)(host + 0x150) = mine ? (int8_t)ct_text_pages(ours) : win[k].pages;
    *(uint8_t *)(uintptr_t)(host + 0x151) = 0;
    // (just started: its box has player 1's text - text_set - and keeps fading in; player 2's alone (p2_only) put there
    // now - owner 2026-12-14, the valve's: player 1's mouse text stayed, with player 2's icons)
    if (started && mode != key1 && ga_set_text) {
        uint64_t x0 = c->x[0], x1 = c->x[1], lr = c->x[30];
        c->x[0] = host, c->x[1] = want;
        guest_call(c, ga_set_text);
        c->x[0] = x0, c->x[1] = x1, c->x[30] = lr;
    }
    if (started || !ga_set_text || !ga_set_alpha) return;
    *(int32_t *)(uintptr_t)(host + 0x144) = 0;
    *(int32_t *)(uintptr_t)(host + 0x148) = *(int32_t *)(uintptr_t)(host + 0x14c) = 12;
    uint64_t x0 = c->x[0], x1 = c->x[1], lr = c->x[30];
    c->x[0] = host, c->x[1] = 0xff;
    guest_call(c, ga_set_alpha);
    c->x[0] = host, c->x[1] = want;
    guest_call(c, ga_set_text);
    c->x[0] = x0, c->x[1] = x1, c->x[30] = lr;
    static int nlog;
    if (nlog++ < 16) LOG("[texts] the tutorial shown: its text changed for the controls now in use\n");
}
static void guide_wait(Cpu *c) {
    guide_text_sync(c, guest_ptr(c->x[1], 8) ? *(uint64_t *)(uintptr_t)c->x[1] : 0);
    original_guide_wait(c);
}
static void guide_appear(Cpu *c) {
    guide_text_sync(c, guest_ptr(c->x[1], 8) ? *(uint64_t *)(uintptr_t)c->x[1] : 0);
    original_guide_appear(c);
}
// Each player's controls in place of the game's two-player screen (owner 2026-12-13): WindowControls::appear (its layout
// Window2PControls: the journey's "two Toads" page, the assist mode's hands and buttons) shows our window instead
// (ui/menu.mm menu_two_controls_run: the Layout's stage for each player, with each one's device), then the game's
// appears and is killed at once - its vtable's +0x10, as its exeEnd ends it - before it is drawn, so whatever waits for
// it (isEnd) goes on. The mode as its updateInfo reads it: kp::isEnableSharedPlay (ct_shared_play), the assist mode.
// CTOAD_GAME_2P_CONTROLS=1 keeps the game's.
static GuestFn original_controls_appear;
static void controls_appear(Cpu *c) {
    extern void menu_two_controls_run(bool coop);
    uint64_t self = c->x[0];
    bool coop = ct_shared_play();
    LOG("[ct] two players' controls: our window (%s)\n", coop ? "assist mode" : "journey");
    menu_two_controls_run(coop);
    original_controls_appear(c);
    uint64_t vt = guest_ptr(self, 8) ? *(uint64_t *)(uintptr_t)self : 0;
    uint64_t kill = vt && guest_ptr(vt + 0x10, 8) ? *(uint64_t *)(uintptr_t)(vt + 0x10) : 0;
    if (kill) c->x[0] = self, guest_call(c, kill);
}
static void controls_appear_install(void) {
    const char *e = getenv("CTOAD_GAME_2P_CONTROLS");
    uint64_t a = loader_find_symbol("_ZN14WindowControls6appearEv");
    if (!(e && atoi(e)) && a && (original_controls_appear = dispatch_lookup(a)))
        hle_override(a, controls_appear, "Captain Toad: each player's controls in our window");
    LOG("[ct] hooks: two players' controls screen %s\n", original_controls_appear ? "ours" : "the game's");
}
static void cam_guide_install(Module *m) {
    const char *e = getenv("CTOAD_CT_CAM_GUIDE");
    fn_cam_guide_hide = e && atoi(e) ? 0 : loader_find_symbol("_ZN15GuideMessageCam4hideEv");
    // (the execute: `ldr x19, [x1]` at +0x10, and its bl at +0x3c to kp::disappearGuideGameWindow - checked, then hooked)
    uint64_t gone = loader_find_symbol("_ZN2kp24disappearGuideGameWindowEPKN2al18IUseSceneObjHolderEb");
    if (fn_cam_guide_hide && m && gone) {
        uint64_t a = m->base + 0xcd670;
        const uint32_t *w = (const uint32_t *)(uintptr_t)a;
        int32_t imm = (int32_t)(w[15] << 6) >> 6;
        if (w[4] == 0xf9400033u && (w[15] >> 26) == 0x25 && a + 0x3c + (int64_t)imm * 4 == gone &&
            (original_cam_hide_guide = dispatch_lookup(a)))
            hle_override(a, cam_guide_keep_tutorial, "Captain Toad: the look-around box doesn't hide a tutorial");
    }
    LOG("[ct] hooks: the \"look around\" box %s%s\n", fn_cam_guide_hide ? "not shown" : "as the game has it",
        fn_cam_guide_hide && !original_cam_hide_guide ? " (a tutorial hidden by it: not found)" : "");
}
// The balloons (GuideBalloon: a button over Toad - a pipe, a cannon) take turns too (owner 2026-12-13): the game puts
// player 1's button in them (updateIcon: the main controller's), and with two players on different devices their
// icons go from player 1's to player 2's and back as a tutorial's do - from player 1's, every TEXT_TURN_NS, from the
// balloon's first frame (ct_balloon_player). Its Appear, Wait and End nerves' executes (main +
// 0xc9b00, 0xc9be0, 0xc9b10: no names - exeWait and exeEnd inlined in theirs) mark it shown.
static GuestFn original_balloon[3], original_point[3];
static uint64_t fn_nearest_player;  // al::findNearestPlayerId(al::LiveActor const*, float)
// nearest: the player a level's balloon is for (-1: take turns)
// (-1: the two players' devices alike, nothing to do; else whose icons, 0 or 1)
static int balloon_turn_for(int nearest) {
    extern int kbprompts_resolved_for(int player), input_ct_aim(void), input_p2_aim(void);
    extern uint32_t input_p2_id(void);
    static uint64_t t0, last;
    uint64_t now = plat_now_ns();
    if (now - last > 500000000ull) t0 = now;  // (a balloon after none: player 1's first)
    last = now;
    if (!input_p2_id() || !ct_two_players() ||
        kbprompts_resolved_for(0) * 4 + input_ct_aim() == kbprompts_resolved_for(1) * 4 + input_p2_aim())
        return -1;
    int player = nearest >= 0 ? nearest : (int)((now - t0) / TEXT_TURN_NS & 1);
    atomic_store(&g_balloon_player, player), atomic_store(&g_balloon_ns, now);
    return player;
}
// The player nearest a level's balloon (owner 2026-12-13: its icons that one's, not taking turns - the game puts that
// player's controller's button in it too, GuideAppearPoint::updateIcon): al::findNearestPlayerId(actor, -1), as it asks
static int point_turn(Cpu *c, uint64_t actor) {
    int nearest = -1;
    if (fn_nearest_player && guest_ptr(actor, 8)) {
        uint64_t x0 = c->x[0], x1 = c->x[1], lr = c->x[30];
        __uint128_t v0 = c->v[0];
        float f = -1.0f;
        uint32_t b;
        memcpy(&b, &f, 4);
        c->x[0] = actor, c->v[0] = b;
        guest_call(c, fn_nearest_player);
        // (its ids as the game counts its players' actors: player 1's 0, player 2's 2 - seen 2026-12-13; -1 none)
        int id = (int)(int32_t)c->x[0];
        nearest = id < 0 ? -1 : id > 0;
        c->x[0] = x0, c->x[1] = x1, c->x[30] = lr, c->v[0] = v0;
    }
    return balloon_turn_for(nearest);
}

// A balloon each with two players on different devices, each with its player's button (owner 2026-12-13). The
// balloons' button pictures are one texture for all (and their TexMaps shared too), so a player 2's balloon draws its
// button - and its shadow, a picture of its own with the same texture - with the material of a picture the game never
// shows here (always docked), whose texture nvn/kbprompts.c draws as player 2's (and the ones they stand for always
// as player 1's): the pane's own material pointer swapped, the pane, its animations and its children as they were:
//  - the levels' "pull" (the diamond, GenericRIGHT and its kind) and the A: the Switch's picture, the GamePad's screen;
//  - the ZR of a balloon the game marks player 2's (its effect ZRbuttonPulseFast_P2 / _P2J: the nearest player's
//    controller isn't the main one - updateIcon): the Switch held in hand's;
//  - a button in the text (TxtIcon, the icon font's - always player 1's): its icon action Text made DRCTouch.
// The layout's actions as the game starts them (al::startAction / isActionPlaying on its IUseLayoutAction), with the
// game's own names (pt_str: found in its strings); a picture found by name from the layout's root (+0x60, as
// al::setPaneTexture finds it), its material (+0x58).
static uint64_t pt_start, pt_playing, pt_str[8];
enum { PT_ZR, PT_TEXT, PT_ICON, PT_P2, PT_P2J, PT_FAST, PT_DRC, PT_NX };
static bool pt_call(Cpu *c, uint64_t fn, uint64_t la, int name, int group) {
    c->x[0] = la, c->x[1] = pt_str[name], c->x[2] = pt_str[group];
    guest_call(c, fn);
    return c->x[0] & 1;
}
static uint64_t vcall(Cpu *c, uint64_t self, unsigned off, uint64_t a1, uint64_t a2) {
    if (!guest_ptr(self, 8)) return 0;
    uint64_t vt = *(uint64_t *)(uintptr_t)self;
    if (!guest_ptr(vt + off, 8)) return 0;
    c->x[0] = self, c->x[1] = a1, c->x[2] = a2;
    guest_call(c, *(uint64_t *)(uintptr_t)(vt + off));
    return c->x[0];
}
// (a picture of the layout - IUseLayout iul - by name: the pane found from the layout's root, +0x60, as
// al::setPaneTexture finds it; its material, +0x58; where the pane keeps it - the field holding it, found once)
static uint64_t find_pane(Cpu *c, uint64_t iul, const char *name) {
    uint64_t keeper = vcall(c, iul, 8, 0, 0);
    uint64_t lyt = guest_ptr(keeper, 0x18) ? *(uint64_t *)(uintptr_t)(keeper + 0x10) : 0;
    uint64_t root = guest_ptr(lyt, 0x20) ? *(uint64_t *)(uintptr_t)(lyt + 0x18) : 0;
    return root ? vcall(c, root, 0x60, (uint64_t)(uintptr_t)name, 1) : 0;
}
static int g_mat_at = -1;
static uint64_t *pane_material(Cpu *c, uint64_t pane) {
    uint64_t mat = pane ? vcall(c, pane, 0x58, 0, 0) : 0;
    if (!mat || !guest_ptr(pane, 0x200)) return NULL;
    if (g_mat_at < 0)
        for (int o = 0x40; o < 0x200; o += 8)
            if (*(uint64_t *)(uintptr_t)(pane + o) == mat) { g_mat_at = o; LOG("[ct] balloons: a picture's material at +%#x\n", o); break; }
    uint64_t *at = g_mat_at > 0 ? (uint64_t *)(uintptr_t)(pane + g_mat_at) : NULL;
    return at && *at == mat ? at : NULL;
}
// (a picture's own material, by layout: kept while it isn't the other one's - the panes looked for each time, a
// layout's place may be another's in the next level. Materials, not textures: the layouts of one archive share their
// TexMaps - one balloon's given player 2's picture gave it to all, owner 2026-12-13)
static struct { uint64_t iul, orig[14]; } g_pt_tex[16];
static unsigned g_pt_next;
// The picture `pic` of the balloon drawn with the material of `other` (p2), or its own back
static void swap_texture(Cpu *c, uint64_t iul, int which, const char *pic, const char *other, bool p2) {
    int k = 0;
    while (k < 16 && g_pt_tex[k].iul != iul) k++;
    if (k == 16) k = (int)(g_pt_next++ % 16), g_pt_tex[k].iul = iul, memset(g_pt_tex[k].orig, 0, sizeof g_pt_tex[k].orig);
    uint64_t *mine = pane_material(c, find_pane(c, iul, pic));
    uint64_t theirs_pane = find_pane(c, iul, other);
    uint64_t theirs = theirs_pane ? vcall(c, theirs_pane, 0x58, 0, 0) : 0;
    if (!mine || !theirs) return;
    if (*mine != theirs) g_pt_tex[k].orig[which] = *mine;
    if (!g_pt_tex[k].orig[which]) return;
    uint64_t want = p2 ? theirs : g_pt_tex[k].orig[which];
    if (*mine == want) return;
    *mine = want;
    static int nlog;
    if (nlog++ < 20) LOG("[ct] balloon %llx: its %s player %d's\n", (unsigned long long)iul, pic, p2 ? 2 : 1);
}
// iul / la: the balloon's IUseLayout and IUseLayoutAction; player: whose (-1 the game's, as it is)
static void balloon_icon(Cpu *c, uint64_t iul, uint64_t la, int player, bool zr_too) {
    if (!pt_start) return;
    uint64_t x0 = c->x[0], x1 = c->x[1], x2 = c->x[2], lr = c->x[30];
    // (the text's button: Text <-> DRCTouch)
    bool text = pt_call(c, pt_playing, la, PT_TEXT, PT_ICON), drc = !text && pt_call(c, pt_playing, la, PT_DRC, PT_ICON);
    if (text && player == 1) pt_call(c, pt_start, la, PT_DRC, PT_ICON);
    else if (drc && player != 1) pt_call(c, pt_start, la, PT_TEXT, PT_ICON);
    // (the pictures of the A - the levels' "pull" is the diamond, GenericRIGHT - player 2's when the balloon is: the
    // materials of the GamePad's screen's picture and of the Switch's; the ZR's when the game marks it player 2's: the
    // Switch held in hand's. Each with its shadow: a picture of its own drawn with the same texture, grey - owner
    // 2026-12-13: player 1's key showed through as a grey square behind player 2's button)
    swap_texture(c, iul, 0, "PicAbut", "PicDRCTouch", player == 1);
    swap_texture(c, iul, 2, "PicAbutShadow", "PicDRCTouchShadow", player == 1);
    static const char *const generic[5] = {"PicGenericRIGHT", "PicGenericDOWN", "PicGenericLEFT", "PicGenericUP", "PicGenericUPTouch"};
    for (int i = 0; i < 5; i++) {
        char ds[32];
        snprintf(ds, sizeof ds, "%s_ds", generic[i]);
        swap_texture(c, iul, 3 + i, generic[i], "PicNX", player == 1);
        swap_texture(c, iul, 8 + i, ds, "PicNXShadow", player == 1);
    }
    if (zr_too) {
        bool p2 = player >= 0 && pt_call(c, pt_playing, la, PT_ZR, PT_ICON) &&
                  (pt_call(c, pt_playing, la, PT_P2J, PT_FAST) || pt_call(c, pt_playing, la, PT_P2, PT_FAST));
        swap_texture(c, iul, 1, "PicZRbut", "PicNXhandTouch", p2);
        swap_texture(c, iul, 13, "PicZRbutShadow", "PicNXhandTouchShadow", p2);
    }
    c->x[0] = x0, c->x[1] = x1, c->x[2] = x2, c->x[30] = lr;
}
// (the pipes' balloons, GuideBalloon: itself the layout - IUseLayout +8, IUseLayoutAction +0x10; taking turns)
static void balloon_appear(Cpu *c) { balloon_turn_for(-1); original_balloon[0](c); }
static void balloon_wait(Cpu *c) {
    uint64_t self = guest_ptr(c->x[1], 8) ? *(uint64_t *)(uintptr_t)c->x[1] : 0;
    int player = balloon_turn_for(-1);
    original_balloon[1](c);
    if (guest_ptr(self, 0x20)) balloon_icon(c, self + 8, self + 0x10, player, false);
}
static void balloon_end(Cpu *c) { balloon_turn_for(-1); original_balloon[2](c); }
// (the levels' balloons are GuideAppearPoint's - its own layout of GuideBalloon's at +0x108: its Appear, Wait and End
// nerves' executes, main + 0xc90e0, 0xc90c0, 0xc90d0, each `ldr x0, [x1]; b exe...`): the nearest player's icons)
static void point_run(Cpu *c, int which, bool icon) {
    uint64_t actor = guest_ptr(c->x[1], 8) ? *(uint64_t *)(uintptr_t)c->x[1] : 0;
    int player = point_turn(c, actor);
    original_point[which](c);
    uint64_t layout = icon && guest_ptr(actor, 0x110) ? *(uint64_t *)(uintptr_t)(actor + 0x108) : 0;
    if (guest_ptr(layout, 0x20)) balloon_icon(c, layout + 8, layout + 0x10, player, true);
}
static void point_appear(Cpu *c) { point_run(c, 0, true); }
static void point_wait(Cpu *c) { point_run(c, 1, true); }
static void point_end(Cpu *c) { point_run(c, 2, false); }
static void balloon_install(Module *m) {
    uint64_t appear = loader_find_symbol("_ZN12GuideBalloon9exeAppearEv"), upd = loader_find_symbol("_ZN12GuideBalloon10updateIconEb");
    if (!m || !appear || !upd) { LOG("[ct] hooks: the balloons keep player 1's icons (GuideBalloon not found)\n"); return; }
    const uint64_t at[3] = {m->base + 0xc9b00, m->base + 0xc9be0, m->base + 0xc9b10};
    const uint32_t *a = (const uint32_t *)(uintptr_t)at[0], *w = (const uint32_t *)(uintptr_t)at[1], *e = (const uint32_t *)(uintptr_t)at[2];
    // (Appear: `ldr x0, [x1]; b exeAppear`; Wait and End: `ldr x19, [x1]` as their fifth word, Wait calling updateIcon)
    bool ok = a[0] == 0xf9400020u && (a[1] >> 26) == 0x05 && at[0] + 4 + (int64_t)((int32_t)(a[1] << 6) >> 6) * 4 == appear &&
              w[4] == 0xf9400033u && e[4] == 0xf9400033u && (w[38] >> 26) == 0x25 &&
              at[1] + 38 * 4 + (int64_t)((int32_t)(w[38] << 6) >> 6) * 4 == upd;
    static const HostFn fn[3] = {balloon_appear, balloon_wait, balloon_end};
    int on = 0;
    for (int i = 0; ok && i < 3; i++)
        if ((original_balloon[i] = dispatch_lookup(at[i]))) hle_override(at[i], fn[i], "Captain Toad: the balloons' icons take turns"), on++;
    LOG("[ct] hooks: the balloons' icons take turns with two players: %s\n", on == 3 ? "on" : "off (their nerves differ)");
    static const char *const pn[3] = {"_ZN16GuideAppearPoint9exeAppearEv", "_ZN16GuideAppearPoint7exeWaitEv", "_ZN16GuideAppearPoint6exeEndEv"};
    static const HostFn pf[3] = {point_appear, point_wait, point_end};
    const uint64_t pat[3] = {m->base + 0xc90e0, m->base + 0xc90c0, m->base + 0xc90d0};
    int pon = 0;
    fn_nearest_player = loader_find_symbol("_ZN2al19findNearestPlayerIdEPKNS_9LiveActorEf");
    for (int i = 0; fn_nearest_player && i < 3; i++) {
        uint64_t exe = loader_find_symbol(pn[i]);
        const uint32_t *w = (const uint32_t *)(uintptr_t)pat[i];
        if (exe && w[0] == 0xf9400020u && (w[1] >> 26) == 0x05 &&
            pat[i] + 4 + (int64_t)((int32_t)(w[1] << 6) >> 6) * 4 == exe && (original_point[i] = dispatch_lookup(pat[i])))
            hle_override(pat[i], pf[i], "Captain Toad: the levels' balloons' icons take turns"), pon++;
    }
    LOG("[ct] hooks: the levels' balloons' icons take turns with two players: %s\n", pon == 3 ? "on" : "off (their nerves differ)");
    // (the names: the game's own strings, found in its read-only data - their 0 too: some are others' ends; its
    // functions by name)
    static const char *const names[8] = {"ZRbutton", "Text", "Icon", "ZRbuttonPulseFast_P2", "ZRbuttonPulseFast_P2J",
                                         "Effect_Fast", "DRCTouch", "NXhandTouch"};
    bool names_ok = pon == 3;
    const uint8_t *ro = (const uint8_t *)(uintptr_t)(m->base + m->ro_off);
    for (int i = 0; names_ok && i < 8; i++) {
        size_t len = strlen(names[i]) + 1;
        pt_str[i] = 0;
        for (const uint8_t *p = ro + 1, *end = ro + m->ro_size; p + len <= end; p++)
            if (*p == (uint8_t)names[i][0] && !memcmp(p, names[i], len)) { pt_str[i] = (uint64_t)(uintptr_t)p; break; }
        // (not there - DRCTouch: the game never starts it - ours: the game reads this program's memory as its own, as
        // the tutorials' texts)
        if (!pt_str[i]) pt_str[i] = (uint64_t)(uintptr_t)names[i];
    }
    uint64_t start = loader_find_symbol("_ZN2al11startActionEPNS_16IUseLayoutActionEPKcS3_"),
             playing = loader_find_symbol("_ZN2al15isActionPlayingEPKNS_16IUseLayoutActionEPKcS4_");
    if (names_ok && start && playing) pt_start = start, pt_playing = playing;
    LOG("[ct] hooks: a balloon each with its player's button: %s\n", pt_start ? "on" : "off");
}
static void guide_appear_install(Module *m) {
    uint64_t appear = loader_find_symbol("_ZN12GuideMessage9exeAppearEv");
    if (!m || !appear) { LOG("[ct] hooks: the tutorial shown keeps its text (GuideMessage not found)\n"); return; }
    uint64_t ap = m->base + 0xccd10;
    // (the Appear nerve's execute: exeAppear's own words follow its first `ldr x19, [x1]` - checked, then hooked)
    const uint32_t *aw = (const uint32_t *)(uintptr_t)ap;
    bool ap_ok = aw[3] == 0xf9400033u && ap < appear + 0x1000 && ap > appear;
    if (ap_ok && (original_guide_appear = dispatch_lookup(ap)))
        hle_override(ap, guide_appear, "Captain Toad: a tutorial starts with the text for the controls in use");
    // (the Wait nerve's execute, main + 0xccd90: `ldr x0, [x1]; b exeWait`)
    uint64_t wt = m->base + 0xccd90, wait = loader_find_symbol("_ZN12GuideMessage7exeWaitEv");
    const uint32_t *ww = (const uint32_t *)(uintptr_t)wt;
    ga_set_text = loader_find_symbol("_ZN12GuideMessage7setTextEPKDs");
    ga_set_alpha = loader_find_symbol("_ZN12GuideMessage8setAlphaEh");
    if (wait && ww[0] == 0xf9400020u && (ww[1] >> 26) == 0x05 && wt + 4 + (int64_t)((int32_t)(ww[1] << 6) >> 6) * 4 == wait &&
        (original_guide_wait = dispatch_lookup(wt)))
        hle_override(wt, guide_wait, "Captain Toad: the tutorial shown follows the controls in use");
    LOG("[ct] hooks: the tutorial shown %s\n", original_guide_wait ? "follows the controls" : "keeps its text (Wait nerve differs)");
    LOG("[ct] hooks: a tutorial's first text %s\n", original_guide_appear ? "for the controls" : "the game's (Appear nerve differs)");
    uint64_t wa[2] = {loader_find_symbol("_ZN13WindowMessage6appearEv"), loader_find_symbol("_ZN19AmiiboWindowMessage6appearEv")};
    static const HostFn wf[2] = {window_message_appear, amiibo_window_appear};
    int on = 0;
    for (int i = 0; i < 2; i++)
        if (wa[i] && (original_window_appear[i] = dispatch_lookup(wa[i])))
            hle_override(wa[i], wf[i], "Captain Toad: the windows' pages for the controls in use"), on++;
    LOG("[ct] hooks: windows with pages %d of 2\n", on);
}

void ct_fps_boot(void);  // (ct_fps.c)
void ct_wide_boot(void);  // (ct_wide.c)
void ct_sounds_boot(void);  // (ct_sounds.c)
void ct_boot(void) {
    ct_settings();
    ct_fps_boot();
    ct_wide_boot();
    ct_sounds_boot();
    {   // (the names and the "VR" string checked: another build leaves the menu as it is)
        Module *mm = loader_module("main");
        static const char *const gfn[6] = {"_ZNK11ButtonGroup21getSelectedButtonNameEv", "_ZN11ButtonGroup5resetEv",
                                           "_ZN11ButtonGroup6selectEPKc", "_ZN17ButtonCursorParts5resetEv",
                                           "_ZN11ButtonGroup10showCursorEv", "_ZN11ButtonGroup8validateEv"};
        bool vr_ok = mm != NULL;
        for (int k = 0; k < 6; k++) vr_ok &= (vr_group_fn[k] = loader_find_symbol(gfn[k])) != 0;
        vr_set_nerve = loader_find_symbol("_ZN2al8setNerveEPNS_9IUseNerveEPKNS_5NerveE");
        uint64_t wexe = loader_find_symbol("_ZN12SeasonSelect7exeWaitEv");
        vr_wait = mm ? mm->base + 0xfa7758 : 0;
        {   // (the Wait nerve: its vtable's execute runs exeWait)
            uint64_t vt = vr_ok && guest_ptr(vr_wait, 8) ? *(uint64_t *)(uintptr_t)vr_wait : 0;
            bool wait_ok = false;
            for (int i = 0; i < 4 && guest_ptr(vt, 32); i++) {
                uint64_t a = ((uint64_t *)(uintptr_t)vt)[i];
                const uint32_t *w = guest_ptr(a, 8) ? (const uint32_t *)(uintptr_t)a : NULL;
                wait_ok |= w && w[0] == 0xf9400020u && (w[1] >> 26) == 0x05 &&
                           a + 4 + (int64_t)((int32_t)(w[1] << 6) >> 6) * 4 == wexe;
            }
            vr_wait_ok = vr_ok &= wait_ok && vr_set_nerve && wexe;
        }
        fn_vr_shown = loader_find_symbol("_ZN16GameDataFunction22isAlreadyShowVRWelcomeE22GameDataHolderAccessor");
        fn_set_vr_shown = loader_find_symbol("_ZN16GameDataFunction16setShowVRWelcomeE20GameDataHolderWriter");
        fn_msg_shown = loader_find_symbol("_ZN16GameDataFunction27isAlreadyShowWelcomeMessageE22GameDataHolderAccessor");
        fn_set_msg_shown = loader_find_symbol("_ZN16GameDataFunction22setShownWelcomeMessageE20GameDataHolderWriterj");
        if (fn_vr_shown && fn_set_vr_shown && fn_msg_shown && fn_set_msg_shown)
            fn_data_holder = loader_find_symbol("_ZN16GameDataFunction20getGameDataHolderPtrEPKN2al18IUseSceneObjHolderE");
        LOG("[ct] hooks: title menu presentations %s\n", fn_data_holder ? "off" : "as the game's");
        static const struct { uint32_t off; const char *exe; } vr_nerves[] = {
            {0xdc110, "_ZN12SeasonSelect12exeVRWelcomeEv"}, {0xdc5d0, "_ZN12SeasonSelect19exeVRWelcomeConfirmEv"},
            {0xdc270, "_ZN12SeasonSelect16exeConfirm2pToVREv"}, {0xdc440, "_ZN12SeasonSelect11exeVRUndockEv"},
            {0xdc450, "_ZN12SeasonSelect16exeVRCalibrationEv"}, {0xdc5f0, "_ZN12SeasonSelect23exeVRCalibrationConfirmEv"},
            {0xdc080, "_ZN12SeasonSelect18exeVRRemoveGogglesEv"}, {0xdc5e0, "_ZN12SeasonSelect25exeVRWaitFadeReturnToMenuEv"}};
        int vr_n = 0;
        for (int k = 0; vr_ok && k < 8; k++) {
            uint64_t en = mm->base + vr_nerves[k].off, eexe = loader_find_symbol(vr_nerves[k].exe);
            const uint32_t *ew = (const uint32_t *)(uintptr_t)en;
            if (eexe && ew[0] == 0xf9400020u && (ew[1] >> 26) == 0x05 &&
                en + 4 + (int64_t)((int32_t)(ew[1] << 6) >> 6) * 4 == eexe && dispatch_lookup(en))
                hle_override(en, vr_to_menu, "Captain Toad: the VR button opens the options menu"), vr_n++;
        }
        LOG("[ct] hooks: title menu VR button: %d of 8 VR states open the options menu\n", vr_n);
        static const struct { uint32_t off; const char *exe; } shop_nerves[] = {
            {0xdc530, "_ZN12SeasonSelect15exeEShopWelcomeEv"}, {0xdc0a0, "_ZN12SeasonSelect8exeEShopEv"}};
        int shop_n = 0;
        for (int k = 0; mm && k < 2; k++) {
            uint64_t en = mm->base + shop_nerves[k].off, eexe = loader_find_symbol(shop_nerves[k].exe);
            const uint32_t *ew = (const uint32_t *)(uintptr_t)en;
            if (eexe && ew[0] == 0xf9400020u && (ew[1] >> 26) == 0x05 &&
                en + 4 + (int64_t)((int32_t)(ew[1] << 6) >> 6) * 4 == eexe && dispatch_lookup(en))
                hle_override(en, eshop_welcome, "Captain Toad: the eShop button closes the game"), shop_n++;
        }
        uint64_t sa = loader_find_symbol("_ZN12SeasonSelect6appearEv");
        fn_get_button = loader_find_symbol("_ZNK11ButtonGroup9getButtonEPKc");
        fn_is_button = loader_find_symbol("_ZNK11ButtonGroup13isExistButtonEPKc");
        fn_pane_trans = loader_find_symbol("_ZN2al17setPaneLocalTransEPNS_10IUseLayoutEPKcRKN4sead7Vector2IfEE");
        fn_pane_scale = loader_find_symbol("_ZN2al17setPaneLocalScaleEPNS_10IUseLayoutEPKcRKN4sead7Vector2IfEE");
        fn_pane_size = loader_find_symbol("_ZN2al16setPaneLocalSizeEPNS_10IUseLayoutEPKcRKN4sead7Vector2IfEE");
        fn_show_pane = loader_find_symbol("_ZN2al8showPaneEPNS_10IUseLayoutEPKc");
        uint64_t mb = mm ? mm->base : 0;
        if (mb && sa && fn_get_button && !strcmp((const char *)(uintptr_t)(mb + ct_at(0xd1539d)), "Cleared") &&
            !strcmp((const char *)(uintptr_t)(mb + ct_at(0xd13ac6)), "State") && !strcmp((const char *)(uintptr_t)(mb + ct_at(0xcec41c)), "eShop") &&
            (original_season_appear = dispatch_lookup(sa)))
            season_base = mb, hle_override(sa, season_appear, "Captain Toad: the title menu's Quit button as the others");
        uint64_t aa = loader_find_symbol("_ZN17AmiiboButtonParts6appearEv");
        amiibo_hide = loader_find_symbol("_ZN17AmiiboButtonParts4hideEv");
        int amiibo_n = 0;
        if (mb && !strcmp((const char *)(uintptr_t)(mb + ct_at(0xd07731)), "GuideT00")) {  // (main's own build: hidePane's place)
            amiibo_base = mb;
            if (aa && amiibo_hide && dispatch_lookup(aa)) hle_override(aa, amiibo_appear, "Captain Toad: no amiibo button"), amiibo_n++;
            static const char *const no_touch[] = {"_ZNK17AmiiboButtonParts10checkTouchEv", "_ZN17AmiiboButtonParts9tryDecideEv"};
            for (int k = 0; k < 2; k++) {
                uint64_t f = loader_find_symbol(no_touch[k]);
                if (f && dispatch_lookup(f)) hle_override(f, amiibo_not_touched, "Captain Toad: no amiibo button"), amiibo_n++;
            }
        }
        LOG("[ct] hooks: eShop button %s, amiibo button hidden (%d of 3 hooks)\n", shop_n == 2 ? "closes the game" : "as the game's",
            amiibo_n);
    }
    // (exePlay is reached from its nerve's execute - a virtual function without a name: `ldr x0, [x1]; b exePlay` at
    // main + 0x250550 - which is what the game calls through its vtable; checked against exePlay's own address)
    uint64_t play = loader_find_symbol("_ZN10StageScene7exePlayEv"), nrv = 0;
    Module *m = loader_module("main");
    if (play && m) {
        uint64_t a = m->base + 0x250550;
        const uint32_t *w = (const uint32_t *)(uintptr_t)a;
        int32_t imm = (int32_t)(w[1] << 6) >> 6;
        if (w[0] == 0xf9400020u && (w[1] >> 26) == 0x05 && a + 4 + (int64_t)imm * 4 == play) nrv = a;
    }
    if (nrv && (original_stage_play = dispatch_lookup(nrv))) hle_override(nrv, stage_play, "Captain Toad: a level is played");
    LOG("[ct] hooks: level play %s\n", original_stage_play ? "on" : "off (StageScene's play nerve not found)");
    if (m) ct_main_base = m->base;
    tp_install(m);
    pause_camera_install();
    two_players_install(m);
    controls_appear_install();
    cam_guide_install(m);
    guide_appear_install(m);
    balloon_install(m);
    {
        static const char *const names[3] = {"_ZNK2nn4font11ResFontBase8GetGlyphEPNS0_5GlyphEj",
            "_ZNK2nn4font11ResFontBase13GetCharWidthsEj", "_ZNK2nn4font11ResFontBase12GetCharWidthEj"};
        static const HostFn fns[3] = {font_glyph, font_widths_fn, font_width_fn};
        int on = 0;
        for (int i = 0; i < 3; i++) {
            uint64_t a = loader_find_symbol(names[i]);
            if (a && (original_font_fn[i] = dispatch_lookup(a))) hle_override(a, fns[i], "Captain Toad: the text's fonts"), on++;
        }
        LOG("[ct] hooks: fonts %d of 3\n", on);
        fn_language = loader_find_symbol("_ZN2al17getLanguageStringEv");
        uint64_t ts = loader_find_symbol("_ZN3eui9TextBoxEx12doSetString_EPKDstPbibPv");
        if (ts && (original_text_set = dispatch_lookup(ts))) hle_override(ts, text_set, "Captain Toad: the text boxes' strings");
        LOG("[ct] hooks: text boxes %s\n", original_text_set ? "on" : "off");
    }
    fn_is_joy_dual = loader_find_symbol("_ZN2al16isPadTypeJoyDualEi");
    fn_shared_play = loader_find_symbol("_ZN2kp18isEnableSharedPlayEv");
    fn_main_port = loader_find_symbol("_ZN2al21getMainControllerPortEv");
    fn_shared_port = loader_find_symbol("_ZN2kp27getSharedPlayControllerPortEv");
    {   // (the assist mode's state: SharedPlayDirector::get's own load checked - adrp x8, ...; ldr x8, [x8, #0x4b0])
        uint64_t g = loader_find_symbol("_ZN18SharedPlayDirector3getEv");
        const uint32_t *w = g ? (const uint32_t *)(uintptr_t)g : NULL;
        shared_ok = w && m && g - m->base == ct_at(0x2a4db0) && (w[0] & 0x9f00001fu) == 0x90000008u &&
                    (w[1] & 0xffc003ffu) == 0xf9400108u && ((w[1] >> 10) & 0xfff) * 8 == 0x4b0;
        LOG("[ct] hooks: assist mode %s\n", shared_ok ? "Joy-Con styles on" : "not found (SharedPlayDirector differs)");
    }
    {   // (the flag's place checked in kp::isGyroCursorAlwaysOn itself: adrp x8, ...; ldrb w0, [x8, #0xe68])
        uint64_t f = loader_find_symbol("_ZN2kp20isGyroCursorAlwaysOnEv");
        const uint32_t *w = f ? (const uint32_t *)(uintptr_t)f : NULL;
        const char *e = getenv("CTOAD_CT_CURSOR_ALWAYS");
        if (m && w && (w[0] & 0x9f00001fu) == 0x90000008u && (w[1] & 0xffc003ffu) == 0x39400100u &&
            ((w[1] >> 10) & 0xfff) == 0xe68 && f - m->base == ct_at(0x27dd90) && !(e && atoi(e)))
            cursor_always_on = (uint8_t *)(uintptr_t)(m->base + 0x1006e68);
        LOG("[ct] hooks: gyro cursor %s\n", cursor_always_on ? "hidden without a gyro or the mouse" : "as the game has it");
    }
    const char *e = getenv("CTOAD_MOUSE_DIRECT");
    uint64_t upd = loader_find_symbol("_ZN25CameraPoserKinopioBrigade6updateEv");
    if ((!e || atoi(e) != 0) && upd && (original_brigade_update = dispatch_lookup(upd)))
        hle_override(upd, brigade_update, "Captain Toad camera: the mouse turns it directly");
    else
        LOG("[ct] mouse camera hook off (%s)\n", e && !atoi(e) ? "CTOAD_MOUSE_DIRECT=0" : "CameraPoserKinopioBrigade::update not found");
    uint64_t sub = loader_find_symbol("_ZN21CameraPoserSubjective6updateEv");
    if ((!e || atoi(e) != 0) && sub && (original_subjective_update = dispatch_lookup(sub)))
        hle_override(sub, subjective_update, "Captain Toad first-person camera: the mouse turns it directly");
    else
        LOG("[ct] first-person mouse camera hook off\n");
    {
        const char *t = getenv("CTOAD_CT_TPS_SIGHT");
        uint64_t ctl = loader_find_symbol("_ZN5Truck7controlEv");
        fn_tps_mode = loader_find_symbol("_ZN2kp35isCurrentDrcCameraSubjectiveTpsModeEPKN2al10IUseCameraE");
        fn_sight_subjective = loader_find_symbol("_ZN9SightMark21changeTruckSubjectiveEv");
        fn_pane_scale = loader_find_symbol("_ZN2al17setPaneLocalScaleEPNS_10IUseLayoutEPKcRKN4sead7Vector2IfEE");
        // (the pane's name: main's own "Truck", as SightMark::tryHideAiming passes it)
        Module *mm = loader_module("main");
        uint64_t nm = mm ? mm->base + ct_at(0xce7950) : 0;
        if (nm && !memcmp((const void *)(uintptr_t)nm, "Truck", 6)) truck_pane_name = nm;
        uint64_t cn = mm ? mm->base + ct_at(0xcef387) : 0;  // (the cannon's sight: "Canon")
        if (cn && !memcmp((const void *)(uintptr_t)cn, "Canon", 6)) canon_pane_name = cn;
        fn_hide_pane = loader_find_symbol("_ZN2al8hidePaneEPNS_10IUseLayoutEPKc");
        if (!(t && !atoi(t)) && ctl && fn_tps_mode && fn_sight_subjective && (original_truck_control = dispatch_lookup(ctl)))
            hle_override(ctl, truck_control, "Captain Toad minecart: the sight in third person too");
        else
            LOG("[ct] minecart third-person sight hook off\n");
    }
}
