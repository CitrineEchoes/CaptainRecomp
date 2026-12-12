// DSU / cemuhook motion client (#156): see dsu.c
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define DSU_JOYSTICK_ID 0x7D500001u  // (the made-up SDL controller id its sensor events carry: input.c motion_event)

typedef struct {
    uint64_t timestamp_us;
    float accel_g[3], gyro_dps[3];  // (as the server sends them: G; pitch, yaw, roll in degrees a second)
    uint8_t model, mac[6];
} DsuSample;

void dsu_start(void);   // the client thread (once); it follows settings dsu / dsu_host / dsu_port / dsu_slot
int dsu_status(void);   // 0 off, 1 waiting for the server, 2 receiving motion
bool dsu_parse(const uint8_t *p, size_t n, int slot, DsuSample *s);
void dsu_to_sdl(const DsuSample *s, float accel[3], float gyro[3]);
#ifdef __cplusplus
}
#endif
