// Control remapping (runtime/hle/bindings.c): which controller button / key drives each Switch input. Edited from
// the in-game menu's Controls tab (runtime/ui/controls_ui.mm), saved in settings.ini.
// The menu itself never uses these: they keep the fixed default layout, so no binding can lock
// the player out.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef union SDL_Event SDL_Event;

// A stick's position (-1..1 each axis, y up) through the Controls tab's deadzone and range for that stick (right: the
// right one; runtime/hle/input.c): inside the deadzone circle it is at rest; outside, the travel is stretched from
// there (round: a diagonal keeps its direction), then scaled by the range and kept within full tilt.
void stick_shape(float *x, float *y, bool right);

// Switch inputs, in nn::hid button-bit order (runtime/hle/input.c BTN_*), then the keyboard's stick directions.
enum {
    BIND_A, BIND_B, BIND_X, BIND_Y, BIND_LSTICK, BIND_RSTICK, BIND_L, BIND_R, BIND_ZL, BIND_ZR, BIND_PLUS, BIND_MINUS,
    BIND_LEFT, BIND_UP, BIND_RIGHT, BIND_DOWN,
    BIND_PAD_COUNT,                                      // controller: the 16 buttons (its sticks stay the sticks)
    BIND_LS_UP = BIND_PAD_COUNT, BIND_LS_DOWN, BIND_LS_LEFT, BIND_LS_RIGHT,
    BIND_RS_UP, BIND_RS_DOWN, BIND_RS_LEFT, BIND_RS_RIGHT,
    BIND_KEY_COUNT                                       // keyboard: buttons + both sticks
};
enum { BIND_DEV_PAD, BIND_DEV_KEY };
// Controller binding values: an SDL_GamepadButton, or the analog triggers as buttons
enum { PADB_LTRIGGER = 26 /* SDL_GAMEPAD_BUTTON_COUNT */, PADB_RTRIGGER, PADB_HOST_COUNT };

extern int16_t g_bind_pad[BIND_PAD_COUNT];  // PADB value per Switch button
extern int16_t g_bind_key[BIND_KEY_COUNT];  // SDL_Scancode per input (0 = none), or a mouse button (BIND_MOUSE_*)

// Mouse buttons and the wheel as keyboard bindings: codes past SDL's scancodes (SDL_SCANCODE_COUNT = 512), so they bind,
// swap, save and show like any key (#11). The wheel's two directions are a short press each.
enum { BIND_MOUSE_LEFT = 513, BIND_MOUSE_MIDDLE, BIND_MOUSE_RIGHT, BIND_MOUSE_X1, BIND_MOUSE_X2, BIND_WHEEL_UP,
       BIND_WHEEL_DOWN, BIND_KEY_CODE_COUNT };
static inline bool bind_is_mouse(int code) { return code >= BIND_MOUSE_LEFT && code < BIND_KEY_CODE_COUNT; }

const char *bind_input_name(int slot);         // "A", "D-pad Up", "Left stick Up"
const char *bind_pad_label(int host, int fam); // controller button in the pad family's own words (fam: input_pad_family)
const char *bind_key_label(int scancode);
int bind_label_family(void);                   // the connected controller's family
void bind_reset(int dev);
bool bind_is_default(int dev);
bool bind_is_default_slot(int dev, int slot);
int bind_default(int dev, int slot);           // the default binding of an input (PADB value / scancode)

// "Click a binding, then press": begun from the UI; the next press (any thread's SDL event) is taken. Escape cancels,
// as does BIND_CAPTURE_MS without a press. A button / key already on another input leaves it unassigned (pad -1, key 0).
#define BIND_CAPTURE_MS 5000
void bind_capture_begin(int dev, int slot);
void bind_capture_cancel(void);
// capturing: dev / slot (else -1), ms left
bool bind_capture_active(int *dev, int *slot, int *ms_left);
// Main thread, before anything else sees the event: true = consumed by a capture
bool bind_capture_event(const SDL_Event *e);
// Last change for the UI: 0 none, 1 set, 2 swapped (with *other), 3 cancelled, 4 timed out, 5 reset; *serial bumps
int bind_last_result(int *dev, int *slot, int *other, int *serial);

// settings.ini: bind_pad_<input> / bind_key_<input> (only the ones that differ from the defaults are written)
bool bind_settings_load(const char *key, const char *val);
void bind_settings_save(FILE *f);

// bind_* names (settings.ini): Switch input "a", "zl", "ls_up"... -> slot; controller button "south"... -> PADB value
int bind_slot_from_name(const char *name);
int bind_pad_from_name(const char *name);

// Button prompts (runtime/nvn/texpatch.c): the controller button now driving Switch input `slot` (BIND_A..)
int bind_prompt_host(int slot);

// Extra actions with a button and a key of their own (settings.h spin_pad...): bind_capture_begin(BIND_DEV_ACT_PAD or
// BIND_DEV_ACT_KEY, BIND_ACT_*) takes the next press for one of them (Esc cancels, Delete / Backspace clears it). A
// button or key given to an action is taken from the others, and stops pressing the game button it is bound to.
enum { BIND_ACT_SHAKE, BIND_ACT_SPIN, BIND_ACT_SHOT, BIND_ACT_UP, BIND_ACT_DOWN, BIND_ACT_COUNT };
enum { BIND_DEV_ACT_PAD = 2, BIND_DEV_ACT_KEY = 3 };
int *bind_action_pad(int act);   // PADB value, -1 none
int *bind_action_key(int act);   // scancode or BIND_MOUSE_*, 0 none
const char *bind_action_name(int act);
bool bind_action_owns_pad(int host);  // the controller button is an action's: not a game button
bool bind_action_owns_key(int code);

#ifdef __cplusplus
}
#endif
