#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    float bias[3];           // the gyro's reading at rest (turns/s)
    double sum[3], sq[3];    // (the window being measured)
    unsigned n, learned;     // (its samples; the windows learned from)
    uint64_t start_ns, last_ns;
} MotionBias;

// The gyro's offset at rest, learned only from a controller lying still: half a second whose readings vary by under
// 0.2 degrees a second on each axis (a DualSense on a table: 0.07 .. 0.14; held in the hands, as still as can be: 0.25
// and more) around a small offset (3 degrees a second). It was learned for 1 s as the controller was taken and as a
// menu closed, from any reading under 7 degrees a second: in the hands, their slow turn was taken for the offset (1.7
// degrees a second, another each time), and Captain Toad's gyro cursor drifted by it as soon as anything took it over
// the rest threshold (owner 2026-12-09). gyro: the reading, less the offset after.
static inline void motion_bias_sample(MotionBias *b, const float accel[3], float gyro[3], bool learn, uint64_t now) {
    float gravity = 0;
    for (int i = 0; i < 3; i++) gravity += accel[i] * accel[i];
    bool still = learn && gravity > 0.8f * 0.8f && gravity < 1.2f * 1.2f;
    if (!still || !b->n || now < b->last_ns || now - b->last_ns > 100000000ull) {  // (a new window)
        memset(b->sum, 0, sizeof b->sum), memset(b->sq, 0, sizeof b->sq);
        b->n = 0, b->start_ns = now;
    }
    b->last_ns = now;
    if (still) {
        for (int i = 0; i < 3; i++) b->sum[i] += gyro[i], b->sq[i] += (double)gyro[i] * gyro[i];
        b->n++;
        if (now - b->start_ns >= 500000000ull && b->n >= 50) {
            const double spread = 0.2 / 360, most = 3.0 / 360;
            bool rest = true;
            double mean[3];
            for (int i = 0; i < 3; i++) {
                mean[i] = b->sum[i] / b->n;
                if (b->sq[i] / b->n - mean[i] * mean[i] > spread * spread || mean[i] > most || mean[i] < -most) rest = false;
            }
            if (rest) {
                const float alpha = b->learned++ ? 0.25f : 1.0f;
                for (int i = 0; i < 3; i++) b->bias[i] += alpha * ((float)mean[i] - b->bias[i]);
            }
            b->n = 0;  // (the next sample begins another)
        }
    }
    for (int i = 0; i < 3; i++) gyro[i] -= b->bias[i];
}

typedef struct {
    float last[18], resume_accel[3];
    bool blocked;
    uint64_t resume_ns, settle_until_ns;
} MotionGate;

static inline void motion_gate_init(MotionGate *g) {
    memset(g, 0, sizeof *g);
    g->last[2] = -1;
    g->last[9] = g->last[13] = g->last[17] = 1;
}

static inline void motion_gate_settle(MotionGate *g, uint64_t now) {
    g->settle_until_ns = now + 1000000000ull;
    g->blocked = true;
}

// Keep the reported gravity and orientation continuous at menu transitions.
// A synthetic identity pose is a physical jerk to the game's shake detector.
static inline void motion_gate_sample(MotionGate *g, float sample[18], bool blocked, uint64_t now) {
    blocked = blocked || now < g->settle_until_ns;
    if (blocked) {
        memcpy(sample, g->last, sizeof g->last);
        memset(sample + 3, 0, 3 * sizeof(float));
        g->blocked = true;
    } else {
        if (g->blocked) {
            memcpy(g->resume_accel, g->last, sizeof g->resume_accel);
            g->resume_ns = now;
            g->blocked = false;
        }
        if (g->resume_ns && now - g->resume_ns < 250000000ull) {
            float blend = (float)(now - g->resume_ns) / 250000000.0f;
            for (int i = 0; i < 3; i++) sample[i] = g->resume_accel[i] + blend * (sample[i] - g->resume_accel[i]);
            memset(sample + 3, 0, 3 * sizeof(float));
        }
    }
    memcpy(g->last, sample, sizeof g->last);
}
