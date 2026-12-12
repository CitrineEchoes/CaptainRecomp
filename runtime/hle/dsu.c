// DSU / cemuhook motion client (#156): gyro and accelerometer from a DSU server - DS4Windows, BetterJoy,
// Handheld Companion and the like - for controllers whose motion SDL can't read (Steam Input hides
// most controllers' gyro, the Steam Controller's, PC handhelds' built-in sensors). The same protocol Cemu, Dolphin,
// Ryujinx and other recompilations read.
//
// Controls > "Motion from a DSU server" (settings dsu, dsu_host, dsu_port, dsu_slot). A thread asks the server for one
// slot's pad data (every second: servers stop sending after 5 s without a request) and hands each sample to the input
// code as an SDL sensor event from the made-up controller DSU_JOYSTICK_ID (input.c motion_event), so it goes through the
// same calibration, inversion, sensitivity and shake handling as a controller's own gyro. When the server goes quiet
// for a second, the controller's own sensors are used again (SDL_SENSOR_INVALID: input.c).
//
// The protocol (https://v1993.github.io/cemuhook-protocol/): UDP, little-endian. A 16-byte header - "DSUC" (client) /
// "DSUS" (server), version 1001, the length after the header, a CRC-32 of the whole packet with that field zeroed, an
// id - then the message type. Pad data (0x100002), from offset 20: slot, state (2 connected), model, connection, MAC,
// battery, active; at 32 a packet number, buttons and sticks, touch; at 68 the motion timestamp (us, u64), accelerometer
// x y z (G, f32) at 76, gyro pitch yaw roll (deg/s, f32) at 88 - 100 bytes.
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET dsu_sock;
#define DSU_BAD INVALID_SOCKET
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
typedef int dsu_sock;
#define DSU_BAD (-1)
#define closesocket close
#endif
#include <SDL3/SDL.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../hle.h"
#include "../settings.h"
#include "../platform.h"
#include "dsu.h"

static uint32_t crc32_of(const uint8_t *p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = c >> 1 ^ (0xEDB88320u & (0u - (c & 1)));
    }
    return ~c;
}
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8), p[2] = (uint8_t)(v >> 16), p[3] = (uint8_t)(v >> 24); }
static uint32_t get32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static float getf(const uint8_t *p) { uint32_t u = get32(p); float f; memcpy(&f, &u, 4); return f; }

// one packet: header + message type + body (type and body: n bytes), its length and CRC filled in
static size_t dsu_packet(uint8_t *out, uint32_t id, uint32_t type, const uint8_t *body, size_t nbody) {
    memcpy(out, "DSUC", 4);
    out[4] = 1001 & 0xFF, out[5] = 1001 >> 8;
    uint16_t len = (uint16_t)(4 + nbody);
    out[6] = (uint8_t)len, out[7] = (uint8_t)(len >> 8);
    put32(out + 8, 0);
    put32(out + 12, id);
    put32(out + 16, type);
    if (nbody) memcpy(out + 20, body, nbody);
    size_t n = 20 + nbody;
    put32(out + 8, crc32_of(out, n));
    return n;
}

// the parsed sample; false: not a pad data packet for this slot from a connected controller
bool dsu_parse(const uint8_t *p, size_t n, int slot, DsuSample *s) {
    if (n < 100 || memcmp(p, "DSUS", 4) || get32(p + 16) != 0x100002) return false;
    uint32_t len = p[6] | (uint32_t)p[7] << 8;
    if (16 + len > n) return false;
    uint8_t tmp[128];
    size_t total = 16 + len;
    if (total > sizeof tmp) return false;
    memcpy(tmp, p, total);
    uint32_t crc = get32(tmp + 8);
    put32(tmp + 8, 0);
    if (crc32_of(tmp, total) != crc) return false;
    if (p[20] != slot || p[21] != 2) return false;
    s->timestamp_us = (uint64_t)get32(p + 68) | (uint64_t)get32(p + 72) << 32;
    for (int i = 0; i < 3; i++) s->accel_g[i] = getf(p + 76 + 4 * i), s->gyro_dps[i] = getf(p + 88 + 4 * i);
    s->model = p[22];
    memcpy(s->mac, p + 24, 6);
    return true;
}

// A sample as SDL's sensors report it (x right, y up, z toward the player; m/s^2 and rad/s), so input.c's conversion
// to the Switch's axes applies unchanged. DSU's accelerometer axes are SDL's, in G; its gyro is pitch (about x), yaw
// (about y, sign flipped) and roll (about z, sign flipped), in degrees a second - the mapping Ryujinx's DSU client
// makes to the Switch's axes, which input.c's SDL -> Switch step then gives back.
void dsu_to_sdl(const DsuSample *s, float accel[3], float gyro[3]) {
    const float G = SDL_STANDARD_GRAVITY, RAD = 3.14159265f / 180.0f;
    // CTOAD_DSU_ACCEL_FLIP=1 (test, #156): the accelerometer the other way round. A tester needed a 2.0 G shake
    // threshold with a DSU server, which gravity read upside down would explain; to be confirmed with real servers
    // before it is the default.
    static int flip = -1;
    if (flip < 0) flip = getenv("CTOAD_DSU_ACCEL_FLIP") && atoi(getenv("CTOAD_DSU_ACCEL_FLIP"));
    for (int i = 0; i < 3; i++) accel[i] = (flip ? -s->accel_g[i] : s->accel_g[i]) * G;
    gyro[0] = s->gyro_dps[0] * RAD, gyro[1] = -s->gyro_dps[1] * RAD, gyro[2] = -s->gyro_dps[2] * RAD;
}

static void push_sensor(SDL_SensorType type, const float d[3], uint64_t ts_ns) {
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = SDL_EVENT_GAMEPAD_SENSOR_UPDATE;
    e.gsensor.which = DSU_JOYSTICK_ID;
    e.gsensor.sensor = type;
    if (d) memcpy(e.gsensor.data, d, 3 * sizeof(float));
    e.gsensor.sensor_timestamp = ts_ns;
    SDL_PushEvent(&e);
}

static _Atomic int dsu_state;  // 0 off, 1 waiting for the server, 2 receiving
int dsu_status(void) { return atomic_load(&dsu_state); }

static void *dsu_thread(void *arg) {
    (void)arg;
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) { LOG("[dsu] winsock unavailable\n"); return NULL; }
#endif
    dsu_sock s = DSU_BAD;
    struct sockaddr_in to;
    char host_was[64] = "";
    int port_was = -1, slot = 0;
    uint64_t asked_ns = 0, last_ns = 0, last_ts = 0;
    bool receiving = false, logged_fail = false;
    uint32_t id = (uint32_t)SDL_GetTicksNS() ^ 0x5D50D5D5u;
    for (;;) {
        bool on = g_settings.dsu != 0;
        if (!on || strcmp(host_was, g_settings.dsu_host) || port_was != g_settings.dsu_port) {  // (off, or another server)
            if (s != DSU_BAD) closesocket(s), s = DSU_BAD;
            if (receiving) push_sensor(SDL_SENSOR_INVALID, NULL, 0), receiving = false;
            atomic_store(&dsu_state, 0);
            snprintf(host_was, sizeof host_was, "%s", g_settings.dsu_host);
            port_was = g_settings.dsu_port;
            if (!on) { SDL_Delay(500); continue; }
        }
        if (s == DSU_BAD) {
            memset(&to, 0, sizeof to);
            to.sin_family = AF_INET;
            to.sin_port = htons((uint16_t)port_was);
            if (inet_pton(AF_INET, host_was, &to.sin_addr) != 1) {  // (a name: resolved once)
                struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM}, *ai = NULL;
                if (getaddrinfo(host_was, NULL, &hints, &ai) || !ai) {
                    if (!logged_fail) LOG("[dsu] can't find the server \"%s\"\n", host_was), logged_fail = true;
                    SDL_Delay(2000);
                    continue;
                }
                to.sin_addr = ((struct sockaddr_in *)ai->ai_addr)->sin_addr;
                freeaddrinfo(ai);
            }
            s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (s == DSU_BAD) { SDL_Delay(2000); continue; }
#ifdef _WIN32
            DWORD tmo = 200;
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof tmo);
#else
            struct timeval tmo = {0, 200000};
            setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tmo, sizeof tmo);
#endif
            LOG("[dsu] asking %s:%d (slot %d) for motion\n", host_was, port_was, g_settings.dsu_slot);
            atomic_store(&dsu_state, 1);
            asked_ns = 0;
        }
        slot = g_settings.dsu_slot >= 0 && g_settings.dsu_slot < 4 ? g_settings.dsu_slot : 0;
        uint64_t now = SDL_GetTicksNS();
        if (!asked_ns || now - asked_ns > 1000000000ull) {  // pad data, this slot (flags 1: by slot)
            uint8_t body[8] = {1, (uint8_t)slot}, pkt[32];
            size_t n = dsu_packet(pkt, id, 0x100002, body, sizeof body);
            sendto(s, (const char *)pkt, (int)n, 0, (struct sockaddr *)&to, sizeof to);
            asked_ns = now;
        }
        uint8_t buf[512];
        int n = (int)recv(s, (char *)buf, sizeof buf, 0);
        DsuSample smp;
        if (n > 0 && dsu_parse(buf, (size_t)n, slot, &smp)) {
            // (a repeat: some servers send each sample twice. A server that sends no timestamp - always 0 - had every
            // sample dropped as a repeat: its samples get the host's clock instead)
            if (smp.timestamp_us && smp.timestamp_us == last_ts) continue;
            last_ts = smp.timestamp_us;
            if (!smp.timestamp_us) smp.timestamp_us = SDL_GetTicksNS() / 1000;
            last_ns = SDL_GetTicksNS();
            if (!receiving) {
                receiving = true;
                atomic_store(&dsu_state, 2);
                LOG("[dsu] motion from %s:%d slot %d (model %d, %02x:%02x:%02x:%02x:%02x:%02x)\n", host_was, port_was, slot,
                    smp.model, smp.mac[0], smp.mac[1], smp.mac[2], smp.mac[3], smp.mac[4], smp.mac[5]);
            }
            float a[3], g[3];
            dsu_to_sdl(&smp, a, g);
            push_sensor(SDL_SENSOR_ACCEL, a, smp.timestamp_us * 1000);  // (the accelerometer first: the gyro step reads it)
            push_sensor(SDL_SENSOR_GYRO, g, smp.timestamp_us * 1000);
        } else if (receiving && SDL_GetTicksNS() - last_ns > 1000000000ull) {
            receiving = false;
            atomic_store(&dsu_state, 1);
            push_sensor(SDL_SENSOR_INVALID, NULL, 0);
            LOG("[dsu] the server stopped sending: the controller's own sensors again\n");
        }
    }
    return NULL;
}

void dsu_start(void) {
    static bool started;
    if (started) return;
    started = true;
    pthread_t t;
    if (pthread_create(&t, NULL, dsu_thread, NULL) == 0) pthread_detach(t);
}
