#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
union SDL_Event;
#ifdef __cplusplus
extern "C" {
#endif
// SDL instance IDs are session-local. Requests are applied on the UI/event thread.
uint32_t input_primary_id(void);
uint32_t input_p2_id(void);
bool input_p2_assigned(void); // includes a disconnected controller awaiting reconnect
int input_p2_family(void);
void input_p2_assign(uint32_t id); // zero disconnects player two
void input_p2_service(uint32_t primary_id);
bool input_p2_event(const union SDL_Event *event);
bool input_p2_state(void *state, bool menu);
uint64_t input_p2_buttons_now(void);
void input_p2_rumble(float low, float high);
bool input_p2_test_device(uint32_t id); // only process-local test devices
bool input_p2_touchpad(float *dx, float *dy); // Captain Toad: player 2's touchpad movement since the last call
bool input_p2_cursor_aimable(void);           // player 2 has a gyro (Motion controls on) or a touchpad
// The keyboard and mouse as player 2 (input_p2_id() is this then): player 1 has its controller only
#define INPUT_P2_KBM 0xFFFFFFF0u
bool input_p2_kbm(void);
bool input_p2_takes_primary(void);            // player 2 has, or would get, player 1's only controller
uint32_t input_p2_choice(const char *choice, bool *found); // the device of a p2_device setting (found: it is here)
void input_p2_pad_choice(uint32_t id, char *out, size_t n); // a controller's p2_device setting
void input_primary_leave(uint32_t id);        // input.c: player 1 lets this controller go, for player 2
void input_primary_fill(void);                // input.c: player 1 without one takes the first there is
uint32_t input_p2_candidate(void);            // the controller to assign if the game asks for two players
int input_p2_candidate_family(void);          // its family, as input_p2_family
#ifdef __cplusplus
}
#endif
