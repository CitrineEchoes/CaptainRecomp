// XInput fallback (Windows): an Xbox controller that XInput reports but SDL doesn't list - a virtual one some
// streaming hosts make (Sunshine's Xbox 360 emulation through ViGEmBus, played from Moonlight) - becomes an SDL
// virtual gamepad fed from XInputGetState, so the game sees it like any other. Only while SDL lists no controller of
// its own for 2 s: a controller SDL sees is used as before, and the fallback's goes away as soon as SDL lists one (no
// doubled input). The same way Super3D's 0.4.0 fixed it for its players.
// CTOAD_XINPUT_FALLBACK=0: off; =force: also while SDL lists controllers (tests); CTOAD_XINPUT_TEST=1 (tests): a
// pretend XInput pad in slot 0 that presses B every second, for a machine without one.
#include "xinput_fallback.h"

#ifdef _WIN32
#include <windows.h>
#include <SDL3/SDL.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "rt.h"

typedef struct { WORD wButtons; BYTE bLeftTrigger, bRightTrigger; SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY; } XPad;
typedef struct { DWORD dwPacketNumber; XPad Gamepad; } XState;
typedef struct { WORD wLeftMotorSpeed, wRightMotorSpeed; } XVibration;
typedef DWORD (WINAPI *GetStateFn)(DWORD, XState *);
typedef DWORD (WINAPI *SetStateFn)(DWORD, XVibration *);
static GetStateFn get_state;
static SetStateFn set_state;

typedef struct { int slot; SDL_JoystickID id; SDL_Joystick *js; } FbPad;
static FbPad g_pad = {-1, 0, NULL};
static bool g_test;

static bool load_xinput(void) {
    static const char *const dlls[] = {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"};
    for (size_t i = 0; i < sizeof dlls / sizeof dlls[0] && !get_state; i++) {
        HMODULE m = LoadLibraryA(dlls[i]);
        if (!m) continue;
        get_state = (GetStateFn)(void *)GetProcAddress(m, "XInputGetState");
        set_state = (SetStateFn)(void *)GetProcAddress(m, "XInputSetState");
    }
    return get_state != NULL;
}

static bool read_slot(int slot, XState *s) {
    if (g_test) {
        if (slot) return false;
        memset(s, 0, sizeof *s);
        uint64_t ms = SDL_GetTicks();
        s->dwPacketNumber = (DWORD)(ms / 100);
        if (ms % 1000 < 150) s->Gamepad.wButtons = 0x2000;  // (B: the confirm button where A is on the east)
        return true;
    }
    return get_state && get_state((DWORD)slot, s) == ERROR_SUCCESS;
}

static bool SDLCALL rumble(void *userdata, Uint16 low, Uint16 high) {
    FbPad *p = userdata;
    if (!set_state || p->slot < 0 || g_test) return true;
    XVibration v = {low, high};
    return set_state((DWORD)p->slot, &v) == ERROR_SUCCESS;
}

// does SDL list a controller of its own (not a virtual one: ours, a Switch 2 controller's)?
static bool sdl_has_real(void) {
    int n = 0;
    bool real = false;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; i < n; i++) real |= !SDL_IsJoystickVirtual(ids[i]);
    SDL_free(ids);
    return real;
}

static void attach(int slot) {
    SDL_VirtualJoystickDesc d;
    SDL_INIT_INTERFACE(&d);
    d.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    d.vendor_id = 0x045e;   // an Xbox 360 controller's ids: SDL labels it as one (A on the south button)
    d.product_id = 0x028e;
    d.naxes = SDL_GAMEPAD_AXIS_COUNT;
    d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    d.name = "Xbox 360 Controller (XInput)";
    d.userdata = &g_pad;
    d.Rumble = rumble;
    g_pad.slot = slot;
    g_pad.id = SDL_AttachVirtualJoystick(&d);
    g_pad.js = g_pad.id ? SDL_OpenJoystick(g_pad.id) : NULL;
    if (!g_pad.js) {
        LOG("[input] XInput fallback: no virtual gamepad (%s)\n", SDL_GetError());
        if (g_pad.id) SDL_DetachVirtualJoystick(g_pad.id);
        g_pad = (FbPad){-1, 0, NULL};
        return;
    }
    LOG("[input] XInput fallback: an Xbox controller in XInput slot %d that SDL doesn't list - used through XInput\n", slot);
}

static void detach(const char *why) {
    if (!g_pad.js) return;
    LOG("[input] XInput fallback: controller from slot %d removed (%s)\n", g_pad.slot, why);
    SDL_CloseJoystick(g_pad.js);
    SDL_DetachVirtualJoystick(g_pad.id);
    g_pad = (FbPad){-1, 0, NULL};
}

static Sint16 stick(SHORT v, bool flip) {
    int x = flip ? -(int)v - 1 : v;  // (XInput: up is positive; SDL: down is)
    return (Sint16)(x < -32768 ? -32768 : x > 32767 ? 32767 : x);
}

static void feed(const XPad *g) {
    static const struct { WORD bit; SDL_GamepadButton b; } map[] = {
        {0x1000, SDL_GAMEPAD_BUTTON_SOUTH}, {0x2000, SDL_GAMEPAD_BUTTON_EAST}, {0x4000, SDL_GAMEPAD_BUTTON_WEST},
        {0x8000, SDL_GAMEPAD_BUTTON_NORTH}, {0x0010, SDL_GAMEPAD_BUTTON_START}, {0x0020, SDL_GAMEPAD_BUTTON_BACK},
        {0x0040, SDL_GAMEPAD_BUTTON_LEFT_STICK}, {0x0080, SDL_GAMEPAD_BUTTON_RIGHT_STICK},
        {0x0100, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER}, {0x0200, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
        {0x0001, SDL_GAMEPAD_BUTTON_DPAD_UP}, {0x0002, SDL_GAMEPAD_BUTTON_DPAD_DOWN},
        {0x0004, SDL_GAMEPAD_BUTTON_DPAD_LEFT}, {0x0008, SDL_GAMEPAD_BUTTON_DPAD_RIGHT}};
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++) SDL_SetJoystickVirtualButton(g_pad.js, map[i].b, (g->wButtons & map[i].bit) != 0);
    SDL_SetJoystickVirtualAxis(g_pad.js, SDL_GAMEPAD_AXIS_LEFTX, stick(g->sThumbLX, false));
    SDL_SetJoystickVirtualAxis(g_pad.js, SDL_GAMEPAD_AXIS_LEFTY, stick(g->sThumbLY, true));
    SDL_SetJoystickVirtualAxis(g_pad.js, SDL_GAMEPAD_AXIS_RIGHTX, stick(g->sThumbRX, false));
    SDL_SetJoystickVirtualAxis(g_pad.js, SDL_GAMEPAD_AXIS_RIGHTY, stick(g->sThumbRY, true));
    SDL_SetJoystickVirtualAxis(g_pad.js, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, (Sint16)(g->bLeftTrigger * 32767 / 255));
    SDL_SetJoystickVirtualAxis(g_pad.js, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, (Sint16)(g->bRightTrigger * 32767 / 255));
}

static int SDLCALL run(void *arg) {
    bool force = arg != NULL;
    uint64_t alone_since = 0;  // (when SDL was last seen without a controller of its own while XInput had one)
    for (;;) {
        XState s;
        if (g_pad.js) {
            if (!read_slot(g_pad.slot, &s)) detach("disconnected");
            else if (!force && sdl_has_real()) detach("SDL lists a controller now");
            else feed(&s.Gamepad);
            SDL_Delay(4);
            continue;
        }
        int slot = -1;
        for (int i = 0; i < 4 && slot < 0; i++) if (read_slot(i, &s)) slot = i;
        if (slot < 0 || (!force && sdl_has_real())) alone_since = 0;
        else if (!alone_since) alone_since = SDL_GetTicks();
        else if (SDL_GetTicks() - alone_since >= 2000) attach(slot);
        SDL_Delay(250);
    }
    return 0;
}

void xinput_fallback_start(void) {
    static bool started;
    if (started) return;
    started = true;
    const char *e = getenv("CTOAD_XINPUT_FALLBACK");
    if (e && !strcmp(e, "0")) return;
    g_test = getenv("CTOAD_XINPUT_TEST") && atoi(getenv("CTOAD_XINPUT_TEST"));
    if (!g_test && !load_xinput()) { LOG("[input] XInput fallback: no XInput on this PC\n"); return; }
    SDL_Thread *t = SDL_CreateThread(run, "xinput-fallback", e && !strcmp(e, "force") ? (void *)1 : NULL);
    if (t) SDL_DetachThread(t);
}

#else
void xinput_fallback_start(void) {}  // (XInput is Windows'; elsewhere SDL reads such controllers itself)
#endif
