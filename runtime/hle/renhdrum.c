// The game's HD rumble on a DualSense's voice-coil actuators, through RenHDrum (github.com/trzz1214/RenHDrum, MIT OR
// Apache-2.0; tools/fetch_renhdrum.sh puts the author's release library next to the program; header and licences in
// third_party/renhdrum). The library turns the Switch's vibration values - each side's low and high band, amplitude
// and frequency, as the game sends them (input.c input_vibration) - into the actuators' waveform, much as a Joy-Con
// plays them, where SDL's rumble has only two plain motors. Each player's DualSense its own (owner 2026-12-14: slots[2]).
// Loaded at run time: without the library, a version of another ABI or another controller, the vibration is SDL's.
// - Bluetooth: a thread of its own sends the library's HID output report 0x32 (motors only) every 10.67 ms
//   (RENHDRUM_DS5_BT_PERIOD_NS) to the controller's HID path (SDL_GetGamepadPath, SDL_hid_open_path), while it
//   vibrates and 2 s after.
// - USB: the controller's own 4-channel 48 kHz audio device (channels 2 and 3 are the actuators), fed by the library
//   from SDL's audio thread; looked for again every 2 s while it hasn't appeared (it comes up after the HID device).
// The controller's speaker (owner 2026-12-11; Controls > DualSense > Controller speaker, Speaker volume): the sounds
// the owner chose (hle/ct_sounds.c) come from player 1's DualSense, with one player only (two: the PC's, owner
// 2026-12-14) - instead of the PC's: audio.c
// pushes their voices here (renhdrum_speaker_push), class DEVICE. As in the owner's SuperWonders integration, where
// the speaker never beeped: set_speaker is an on/off gate of 1 (higher also mixes the rumble's taps into the speaker),
// the volume scales the pushed sound by (volume/100)^2, and over Bluetooth the library's report 0x36 (rumble + speaker)
// replaces 0x32, sent only when the library returns 1; once a 0x36 went to a controller, its rumble stays on 0x36
// until it is taken again (a 0x32 after a 0x36 came out as a beep, 2026-12-06). USB: the speaker is channel 1 of the
// controller's audio device. Off: speaker 0, the plain 0x32 report, as before.
// Strength: Controls > Vibration strength
// (the library's volume); Vibration off sends nothing. SDL's rumble is stopped on the controller while the library
// drives it. CTOAD_RENHDRUM=0 turns it off; CTOAD_LOG_RUMBLE=1 logs what it does.
// Captain Toad's touch pointer on the R2 trigger: triggers_frame.
// An Xbox controller (owner 2026-12-11, 1.1.0): the library's Xbox translation instead of SDL's plain rumble - xbox_*.
#include <SDL3/SDL.h>
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../../third_party/renhdrum/renhdrum.h"
#include "../rt.h"
#include "../settings.h"
#include "renhdrum_ct.h"

uint32_t input_primary_id(void);

static struct {
    uint32_t (*version)(void);
    RenHdcDualSenseDsp *(*create)(int32_t volume_percent, bool crisp_notes);
    void (*destroy)(RenHdcDualSenseDsp *dsp);
    int32_t (*half_target)(RenHdcDualSenseDsp *dsp, bool is_right, float al, float fl, float ah, float fh);
    int32_t (*speaker)(RenHdcDualSenseDsp *dsp, int32_t percent);
    int32_t (*fill)(RenHdcDualSenseDsp *dsp, float *out_interleaved_4ch, size_t frame_count);
    int32_t (*bt_report)(RenHdcDualSenseDsp *dsp, uint8_t buffer_length, uint8_t *out_report142);
    int32_t (*bt36_report)(RenHdcDualSenseDsp *dsp, const uint8_t *state47_or_null, uint8_t seq, uint8_t *out_report398);
    int32_t (*audio_push)(RenHdcDualSenseDsp *dsp, uint32_t voice_id, int32_t cls, const float *pcm, size_t frames,
                          int32_t channels, int32_t rate);
    RenHdcTriggerPreset *(*preset_create)(void);
    void (*preset_destroy)(RenHdcTriggerPreset *h);
    void (*preset_set)(RenHdcTriggerPreset *h, uint8_t preset_id, float level, uint32_t now_ms);
    void (*preset_strength)(RenHdcTriggerPreset *h, int32_t percent);
    int32_t (*preset_tick)(RenHdcTriggerPreset *h, uint32_t now_ms, uint8_t *out11);
    int32_t (*trigger_block)(int32_t is_right, const uint8_t *effect11_or_null, uint8_t *out47);
    RenHdcXboxRumble *(*xb_create_motors)(bool is_bluetooth, int32_t motors);  // (0.8.0)
    void (*xb_destroy)(RenHdcXboxRumble *x);
    int32_t (*xb_push)(RenHdcXboxRumble *x, int64_t now_us, bool is_right, float al, float fl, float ah, float fh);
    int32_t (*xb_tick)(RenHdcXboxRumble *x, int64_t now_us, uint16_t *out_motors4);
    int32_t (*xb_resend)(RenHdcXboxRumble *x);
} rh;
static int loaded = -1;  // (-1 not tried yet, 0 missing, 1 loaded)

// One per player (owner 2026-12-14: each DualSense its own HD rumble): [0] player 1's DualSense, [1] player 2's
static SDL_Mutex *lock;               // (the DSPs: created / destroyed on the event thread, fed by the game's, read by the
                                      //  Bluetooth threads or the audio callbacks)
typedef struct {
    RenHdcDualSenseDsp *dsp;
    _Atomic uint32_t id;              // the controller it drives (0: none): input_vibration skips SDL's rumble
    int volume;                       // (the DSP's volume)
    bool wired;
    SDL_hid_device *hid;              // Bluetooth: the controller's HID device, and the thread writing to it
    SDL_Thread *bt_thread;
    _Atomic bool bt_stop;
    _Atomic uint64_t last_active_ns;  // (the last value with an amplitude: Bluetooth sends 2 s after it)
    SDL_AudioStream *stream;          // USB: the controller's audio device
    SDL_AudioDeviceID audio_dev;
    uint64_t audio_tried_ns;
    _Atomic uint32_t bt36_id;         // (Bluetooth: the controller a 0x36 went to - its reports stay 0x36 while it's taken)
    uint32_t tried;                   // (a controller it didn't open: not again until another is that player's)
    uint32_t mic_id;                  // (the microphone muted: once per controller)
    uint64_t mic_ns;
} Slot;
static Slot slots[2];
// The speaker plays the chosen sounds from player 1's DualSense, with one player only (owner 2026-12-14: with two, on the
// TV - and never from two controllers, an echo). -1: none (the setting, two players, no DualSense, its link)
static _Atomic int speaker_slot = -1;
static int log_on = -1;

static bool load(void) {
    if (loaded >= 0) return loaded;
    loaded = 0;
    const char *e = getenv("CTOAD_RENHDRUM");
    if (e && !atoi(e)) return false;
#ifdef _WIN32
    const char *name = "renhdrum.dll";
#else
    const char *name = "librenhdrum.so";
#endif
    char path[1024];
    const char *base = SDL_GetBasePath();
    SDL_snprintf(path, sizeof path, "%s%s", base ? base : "", name);
    SDL_SharedObject *so = SDL_LoadObject(path);
    if (!so) { LOG("[rumble] RenHDrum: no %s (the controllers' rumble is SDL's)\n", name); return false; }
#define SYM(f, n) (*(void **)&rh.f = (void *)SDL_LoadFunction(so, n))
    SYM(version, "renhdrum_version");
    SYM(create, "renhdrum_dualsense_dsp_create");
    SYM(destroy, "renhdrum_dualsense_dsp_destroy");
    SYM(half_target, "renhdrum_dualsense_dsp_set_half_target");
    SYM(speaker, "renhdrum_dualsense_dsp_set_speaker");
    SYM(fill, "renhdrum_dualsense_dsp_fill_f32");
    SYM(bt_report, "renhdrum_dualsense_dsp_build_bt_report");
    SYM(bt36_report, "renhdrum_dualsense_dsp_build_bt36_report");
    SYM(audio_push, "renhdrum_game_audio_push");
    SYM(preset_create, "renhdrum_trigger_preset_create");
    SYM(preset_destroy, "renhdrum_trigger_preset_destroy");
    SYM(preset_set, "renhdrum_trigger_preset_set");
    SYM(preset_strength, "renhdrum_trigger_preset_set_strength");
    SYM(preset_tick, "renhdrum_trigger_preset_tick");
    SYM(trigger_block, "renhdrum_hd_haptics_trigger_block");
    SYM(xb_create_motors, "renhdrum_xbox_rumble_create_motors");
    SYM(xb_destroy, "renhdrum_xbox_rumble_destroy");
    SYM(xb_push, "renhdrum_xbox_rumble_push_half_sample");
    SYM(xb_tick, "renhdrum_xbox_rumble_tick");
    SYM(xb_resend, "renhdrum_xbox_rumble_resend");
#undef SYM
    uint32_t v = rh.version ? rh.version() : 0;
    if (!rh.create || !rh.destroy || !rh.half_target || !rh.speaker || !rh.fill || !rh.bt_report || !RENHDRUM_ABI_COMPATIBLE(v)) {
        LOG("[rumble] RenHDrum %u.%u.%u: not usable (this program was built for %u.%u.x)\n", v >> 16, (v >> 8) & 0xff,
            v & 0xff, RENHDRUM_VERSION >> 16, (RENHDRUM_VERSION >> 8) & 0xff);
        SDL_UnloadObject(so);
        return false;
    }
    lock = SDL_CreateMutex();
    LOG("[rumble] RenHDrum %u.%u.%u loaded\n", v >> 16, (v >> 8) & 0xff, v & 0xff);
    return loaded = 1;
}

static int strength(int k) {  // (that player's Vibration strength)
    int r = k ? g_settings.p2_rumble_strength : g_settings.rumble_strength;
    int s = r > 0 && r <= 100 ? r : 100;
    return s < 10 ? 10 : s;
}

// Bluetooth: one report every RENHDRUM_DS5_BT_PERIOD_NS while it vibrates and 2 s after; on a failed write, a short
// wait and on (the controller gone: the event thread stops this)
static int SDLCALL bt_main(void *arg) {
    Slot *sl = arg;
    const int k = (int)(sl - slots);
    uint8_t rep[RENHDRUM_DS5_BT_REPORT_SIZE], rep36[RENHDRUM_DS5_BT36_REPORT_SIZE];
    uint64_t next = SDL_GetTicksNS();
    unsigned fails = 0;
    while (!atomic_load(&sl->bt_stop)) {
        uint64_t now = SDL_GetTicksNS();
        if (now < next) SDL_DelayPrecise(next - now);
        next += RENHDRUM_DS5_BT_PERIOD_NS;
        if (SDL_GetTicksNS() > next + 50000000ull) next = SDL_GetTicksNS();  // (fell behind: from now on)
        if (plat_now_ns() - atomic_load(&sl->last_active_ns) > 2000000000ull) continue;  // (quiet: the radio stays idle)
        uint32_t me = atomic_load(&sl->id);
        bool use36 = rh.bt36_report && (atomic_load(&speaker_slot) == k || (me && atomic_load(&sl->bt36_id) == me));
        SDL_LockMutex(lock);
        int32_t r = !sl->dsp ? -1 : use36 ? rh.bt36_report(sl->dsp, NULL, 0, rep36) : rh.bt_report(sl->dsp, RENHDRUM_DS5_BT_BUFFER_LENGTH_DEFAULT, rep);
        SDL_UnlockMutex(lock);
        if (r < 0 || (use36 && r != 1)) continue;
        if (use36 && atomic_exchange(&sl->bt36_id, me) != me)
            LOG("[rumble] RenHDrum: player %d's speaker on: report 0x36 from now on (Bluetooth)\n", k + 1);
        if (SDL_hid_write(sl->hid, use36 ? rep36 : rep, use36 ? sizeof rep36 : sizeof rep) < 0) {
            if (fails++ % 200 == 0) LOG("[rumble] RenHDrum: the Bluetooth write failed (%s)\n", SDL_GetError());
            SDL_Delay(100);
        } else fails = 0;
    }
    return 0;
}

// USB: SDL's audio thread asks for frames: the library's (silence on an error)
static void SDLCALL audio_cb(void *ud, SDL_AudioStream *s, int additional, int total) {
    Slot *sl = ud;
    (void)total;
    float chunk[256 * 4];
    int frames = additional / (int)(4 * sizeof(float));
    while (frames > 0) {
        int n = frames < 256 ? frames : 256;
        SDL_LockMutex(lock);
        if (!sl->dsp || rh.fill(sl->dsp, chunk, (size_t)n) < 0) memset(chunk, 0, sizeof chunk);
        SDL_UnlockMutex(lock);
        SDL_PutAudioStreamData(s, chunk, n * (int)(4 * sizeof(float)));
        frames -= n;
    }
}
// (another DualSense's audio device - player 1's, its own on USB - never taken: renhdrum_frame keeps two on USB from both
// having it)
static bool audio_open(Slot *sl) {
    int n = 0;
    SDL_AudioDeviceID *ids = SDL_GetAudioPlaybackDevices(&n), dev = 0, other = slots[sl == slots].audio_dev;
    for (int i = 0; ids && i < n && !dev; i++) {
        if (ids[i] == other) continue;
        const char *name = SDL_GetAudioDeviceName(ids[i]);
        SDL_AudioSpec spec;
        if (name && (strstr(name, "DualSense") || strstr(name, "Wireless Controller")) &&
            SDL_GetAudioDeviceFormat(ids[i], &spec, NULL) && spec.channels >= 4)
            dev = ids[i];
    }
    SDL_free(ids);
    if (!dev) return false;
    SDL_AudioSpec want = {SDL_AUDIO_F32, 4, 48000};
    sl->stream = SDL_OpenAudioDeviceStream(dev, &want, audio_cb, sl);
    if (!sl->stream) { LOG("[rumble] RenHDrum: the controller's audio device didn't open (%s)\n", SDL_GetError()); return false; }
    sl->audio_dev = dev;
    SDL_ResumeAudioStreamDevice(sl->stream);
    LOG("[rumble] RenHDrum: player %d's DualSense's actuators through its audio device (USB)\n", (int)(sl - slots) + 1);
    return true;
}

// Captain Toad: the R2 trigger answers the touch pointer (ZR, the Wii U's touch screen) - the game's own pointer states,
// reported by captain_toad.c's hooks on DrcTouchPointer's nerves (renhdrum_ct_pointer): a tap on something knocks the
// trigger back, holding an enemy or a platform still weighs on it, stroking or a burn rumbles in it, grabbing knocks,
// a throw kicks (holding an enemy - a Shy Guy - is the stroke state). CTOAD_LOG_TRIGGER=1 logs states and effects. The library's trigger presets (its safety caps and soft releases), sent with SDL_SendGamepadEffect
// from this thread only. Not on the Switch (no adaptive triggers): CTOAD_CT_TRIGGERS=0 turns it off; Vibration off
// too; the strength follows Vibration strength.
// (Each [2]: player 1's, player 2's - its own DualSense. Only while input.c input_ct_triggers says so.)
static _Atomic int tp_state[2];          // (the pointer's state, last reported; RH_TP_*)
static _Atomic uint64_t tp_ns[2];        // (when)
static _Atomic int tp_shot[2];           // a state just entered with a one-shot effect, for the event thread (0: none)
static _Atomic bool tp_live[2];       // (its R2 answers: a DualSense, the settings and the cursor's way allow it)
static struct {                       // (the event thread's)
    uint32_t id;                      // (the controller)
    RenHdcTriggerPreset *tri;
    bool tri_sent;                    // (an effect sent since the last release)
    uint8_t vib[11], sent[11];        // (the preset's last effect; the last one sent)
    int held;                         // (the state that lasts - an enemy, a platform, a burn, a carry - in the last frame; 0: none)
    bool spun;                        // (a coin: in the last frame)
} trig[2];
static const struct { const char *name; uint8_t preset; float level; bool shot; } tp_fx[] = {
    [RH_TP_KNOCK] = {"knock", RENHDRUM_TRIG_KNOCK, 1.0f, true},
    [RH_TP_HOLD] = {"hold", RENHDRUM_TRIG_HEAVY_LOAD, 0.6f, false},
    [RH_TP_STROKE] = {"stroke", RENHDRUM_TRIG_ENGINE_ROUGH, 0.8f, false},  // (a held Shy Guy: owner, firmer)
    [RH_TP_BURN] = {"burn", RENHDRUM_TRIG_ENGINE_ROUGH, 0.7f, false},
    [RH_TP_GRAB_START] = {"grab", RENHDRUM_TRIG_KNOCK, 0.6f, true},
    [RH_TP_GRAB] = {"carry", RENHDRUM_TRIG_HEAVY_LOAD, 0.35f, false},
    [RH_TP_THROW] = {"throw", RENHDRUM_TRIG_IMPACT_PULSE, 0.7f, true},
    [RH_TP_TOUCH] = {"touch", RENHDRUM_TRIG_KNOCK, 0.8f, true},  // (ZR pressed on something: knocks, as the pointer's own)
    [RH_TP_SPIN] = {"spin", RENHDRUM_TRIG_OFF, 0, false},  // (a coin spinning: a steady vibration of its own, triggers_frame)
};
static int triggers_on = -1;

// The game's thread, each frame a pointer is in one of those states (captain_toad.c)
void renhdrum_ct_pointer(int player, int state) {
    if (player < 0 || player > 1 || state <= 0 || state >= (int)(sizeof tp_fx / sizeof tp_fx[0])) return;
    uint64_t now = plat_now_ns();
    static int lg = -1;
    if (lg < 0) lg = getenv("CTOAD_LOG_TRIGGER") != NULL;
    int was = atomic_load(&tp_state[player]);
    uint64_t gap = now - atomic_load(&tp_ns[player]);
    // (ZR pressed on something doesn't replace a pointer state that runs: a Shy Guy, stroked, is sent it too)
    if (state == RH_TP_TOUCH && was > 0 && was != RH_TP_TOUCH && gap < 100000000ull) return;
    // (a coin spinning: the pointer knocks each frame meanwhile - each knock would restart R2's knock over the spin)
    if (state == RH_TP_KNOCK && was == RH_TP_SPIN && gap < 100000000ull) return;
    if (lg && (was != state || gap > 30000000ull))  // (each run of one state: where it starts, after what gap)
        LOG("[trigger] t=%llu ms pointer %s%s (after %s, %llu ms quiet)\n", (unsigned long long)(now / 1000000), player ? "(player 2) " : "", tp_fx[state].name,
            was ? tp_fx[was].name : "-", (unsigned long long)(gap / 1000000));
    if (atomic_exchange(&tp_state[player], state) != state || gap > 100000000ull)  // (entered)
        if (tp_fx[state].shot) atomic_store(&tp_shot[player], state);
    atomic_store(&tp_ns[player], now);
}

// (the gyro's measurement, input.c gyro_log) what R2 answers now: the pointer's state (RH_TP_*), 0 none
int renhdrum_ct_state(int player) {
    return plat_now_ns() - atomic_load(&tp_ns[player]) < 100000000ull ? atomic_load(&tp_state[player]) : 0;
}

// R2 vibrates now without a pause (a coin spinning, a Shy Guy held, a burn): its shaking reaches the
// controller's gyro (input.c gyro_steady)
bool renhdrum_ct_vibrates(int player) {
    if (!atomic_load(&tp_live[player])) return false;
    int st = renhdrum_ct_state(player);
    return st == RH_TP_SPIN || st == RH_TP_STROKE || st == RH_TP_BURN;
}

// A player's R2 loose again, and its state forgotten (p: the controller, NULL when it's gone)
static void triggers_release(int player, SDL_Gamepad *p) {
    __typeof__(trig[0]) *t = &trig[player];
    atomic_store(&tp_live[player], false), atomic_store(&tp_shot[player], 0);
    if (t->tri) rh.preset_destroy(t->tri);
    uint8_t block[RENHDRUM_DS5_EFFECTS_SIZE];
    if (t->tri_sent && p && rh.trigger_block(1, NULL, block) == 0) SDL_SendGamepadEffect(p, block, sizeof block);
    memset(t, 0, sizeof *t);
}

static void triggers_frame(int player, SDL_Gamepad *p) {
    extern bool input_ct_triggers(int player);
    if (triggers_on < 0) {
        const char *e = getenv("CTOAD_CT_TRIGGERS");
        triggers_on = game_is_captain_toad() && !(e && !atoi(e)) && rh.preset_create && rh.preset_destroy && rh.preset_set &&
                      rh.preset_strength && rh.preset_tick && rh.trigger_block;
        if (triggers_on) LOG("[rumble] RenHDrum: the R2 trigger answers the touch pointer (CTOAD_CT_TRIGGERS=0: off)\n");
    }
    __typeof__(trig[0]) *t = &trig[player];
    const uint32_t id = p ? SDL_GetGamepadID(p) : 0;
    if (t->id && t->id != id) triggers_release(player, SDL_GetGamepadFromID(t->id));  // (another controller)
    if (!triggers_on || !(player ? g_settings.p2_rumble : g_settings.rumble) || !p || !input_ct_triggers(player)) { triggers_release(player, p); return; }
    t->id = id;
    atomic_store(&tp_live[player], true);
    const int volume = strength(player);
    int st = atomic_load(&tp_state[player]);
    bool now_in = plat_now_ns() - atomic_load(&tp_ns[player]) < 100000000ull;
    // Whatever lasts (an enemy, a platform or a rock held, a burn, something carried) no longer under the cursor: its
    // vibration or resistance off at once, for all of them (owner 2026-12-09). The preset's own release went on for
    // 0.7 s, at full strength for most of it.
    int held_now = now_in && !tp_fx[st].shot && st != RH_TP_SPIN ? st : 0;
    bool ended = t->held && held_now != t->held;
    t->held = held_now;
    if (ended && t->tri) rh.preset_destroy(t->tri), t->tri = NULL, memset(t->vib, 0, sizeof t->vib);
    if (!t->tri && !(t->tri = rh.preset_create())) return;
    rh.preset_strength(t->tri, volume);
    uint32_t ms = (uint32_t)SDL_GetTicks();
    int shot = atomic_exchange(&tp_shot[player], 0);
    if (shot) rh.preset_set(t->tri, tp_fx[shot].preset, tp_fx[shot].level, ms);
    if (now_in && !tp_fx[st].shot) rh.preset_set(t->tri, tp_fx[st].preset, tp_fx[st].level, ms);  // (sustained: renewed)
    if (log_on > 0 && (shot || (now_in && !tp_fx[st].shot))) {
        static int logged;
        if (shot || logged != st) LOG("[rumble] RenHDrum R2: pointer %s\n", tp_fx[shot ? shot : st].name);
        logged = shot ? 0 : st;
    }
    uint8_t fx[11], block[RENHDRUM_DS5_EFFECTS_SIZE];
    bool fresh = rh.preset_tick(t->tri, ms, fx) == 1;
    if (fresh) memcpy(t->vib, fx, sizeof fx);
    // A held Shy Guy (stroke): the trigger can't resist and vibrate at once - so it alternates, 100 ms of the preset's
    // vibration, 50 ms of resistance (the library's heavy-load bytes at 0.5: feedback strength 3 over zones 1-9; owner:
    // the vibration as it was, more resistance)
    // The vibration at its first strength for as long as it is held: the preset weakens after 10 s, counted on through
    // short gaps, so the next enemies held felt weak too (owner 2026-12-09: "sometimes it works, sometimes not")
    static uint8_t stroke[11];
    static int stroke_volume = -1;
    if (now_in && st == RH_TP_STROKE && stroke_volume != volume) {
        RenHdcTriggerPreset *one = rh.preset_create();
        if (one) {
            rh.preset_strength(one, volume);
            rh.preset_set(one, tp_fx[st].preset, tp_fx[st].level, ms);
            if (rh.preset_tick(one, ms, stroke) == 1 && stroke[0] == 0x26) stroke_volume = volume;
            rh.preset_destroy(one);
        }
    }
    if (now_in && st == RH_TP_STROKE && t->vib[0] == 0x26) {
        static const uint8_t resist[11] = {0x21, 0xfe, 0x03, 0x90, 0x24, 0x49, 0x12, 0, 0, 0, 0};
        memcpy(fx, ms % 150 >= 100 ? resist : stroke_volume == volume ? stroke : t->vib, sizeof fx);
        fresh = memcmp(fx, t->sent, sizeof fx) != 0;
    }
    // A coin spinning (owner 2026-12-07): a steady vibration for as long as one spins, a new coin held going on with it -
    // not the library's wheelspin preset, which fades and stops after 5 s and wasn't started again for the next coin.
    // The vibration (mode 0x26, positions 2-9, its amplitudes, 32 Hz) is the preset's first at 0.7; off when it stops.
    bool spin_now = now_in && st == RH_TP_SPIN;
    if (spin_now) {
        static const uint8_t spin[11] = {0x26, 0xfc, 0x03, 0xc0, 0xb6, 0x6d, 0x1b, 0, 0, 0x20, 0};
        memcpy(fx, spin, sizeof fx);
        fresh = memcmp(fx, t->sent, sizeof fx) != 0;
    } else if ((t->spun || ended) && !fresh) {
        memset(fx, 0, sizeof fx), fx[0] = 0x05;  // (off)
        fresh = true;
    }
    t->spun = spin_now;
    // (an enemy's vibration to a coin's, or back: off for one frame between them, as when each starts by itself - straight
    // from one to the other, the coin's felt too fast, owner 2026-12-09. The next frame sends it: it isn't `sent`.)
    if (fresh && fx[0] == 0x26 && memcmp(fx, t->sent, sizeof fx) &&
        ((spin_now && (t->sent[0] == 0x26 || t->sent[0] == 0x21)) || (now_in && st == RH_TP_STROKE && t->sent[0] == 0x26)))
        memset(fx, 0, sizeof fx), fx[0] = 0x05;
    if (fresh) memcpy(t->sent, fx, sizeof fx);
    if (fresh && rh.trigger_block(1, fx, block) == 0) {
        SDL_SendGamepadEffect(p, block, sizeof block);
        t->tri_sent = true;
        static int lg = -1;
        if (lg < 0) lg = getenv("CTOAD_LOG_TRIGGER") != NULL;
        if (lg) LOG("[trigger] t=%llu ms R2 effect%s %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
                    (unsigned long long)(plat_now_ns() / 1000000), player ? " (player 2)" : "", fx[0], fx[1], fx[2], fx[3], fx[4], fx[5], fx[6], fx[7], fx[8],
                    fx[9], fx[10]);
    }
}

static void stop(int k) {
    Slot *sl = &slots[k];
    if (atomic_load(&speaker_slot) == k) atomic_store(&speaker_slot, -1);
    uint32_t id = atomic_exchange(&sl->id, 0);
    if (k == 0) triggers_release(0, id ? SDL_GetGamepadFromID(id) : NULL);
    if (sl->bt_thread) { atomic_store(&sl->bt_stop, true); SDL_WaitThread(sl->bt_thread, NULL); sl->bt_thread = NULL; }
    if (sl->hid) { SDL_hid_close(sl->hid); sl->hid = NULL; }
    if (sl->stream) { SDL_DestroyAudioStream(sl->stream); sl->stream = NULL; }
    sl->audio_dev = 0;
    if (sl->dsp) { SDL_LockMutex(lock); rh.destroy(sl->dsp); sl->dsp = NULL; SDL_UnlockMutex(lock); }
    sl->mic_ns = 0;
    if (id) LOG("[rumble] RenHDrum: off for player %d's controller\n", k + 1);
}

static void start(int k, SDL_Gamepad *p) {
    Slot *sl = &slots[k];
    sl->wired = SDL_GetGamepadConnectionState(p) == SDL_JOYSTICK_CONNECTION_WIRED;
    sl->volume = strength(k);
    RenHdcDualSenseDsp *d = rh.create(sl->volume, sl->wired);  // (the guide: crisp notes on USB, off over Bluetooth)
    if (!d) return;
    rh.speaker(d, 0);  // (as on the Switch: no sound from the controller's speaker)
    SDL_LockMutex(lock);
    sl->dsp = d;
    SDL_UnlockMutex(lock);
    uint32_t id = SDL_GetGamepadID(p);
    if (sl->wired) {
        sl->audio_tried_ns = plat_now_ns();
        if (!audio_open(sl)) LOG("[rumble] RenHDrum: player %d's DualSense (USB) has no audio device yet: looked for again every 2 s\n", k + 1);
    } else {
        const char *path = SDL_GetGamepadPath(p);
        sl->hid = path ? SDL_hid_open_path(path) : NULL;
        if (!sl->hid) {
            LOG("[rumble] RenHDrum: the DualSense's HID device didn't open (%s): SDL's rumble\n", path ? path : "no path");
            SDL_LockMutex(lock); rh.destroy(sl->dsp); sl->dsp = NULL; SDL_UnlockMutex(lock);
            return;
        }
        atomic_store(&sl->bt_stop, false);
        sl->bt_thread = SDL_CreateThread(bt_main, k ? "renhdrum bt 2" : "renhdrum bt", sl);
        LOG("[rumble] RenHDrum: player %d's DualSense's actuators through HID report 0x32 (Bluetooth, %s)\n", k + 1, path);
    }
    SDL_RumbleGamepad(p, 0, 0, 0);
    atomic_store(&sl->id, id);
}

// ---- An Xbox controller (owner 2026-12-11, 1.1.0) ----
// Player 1's Xbox One / Series or Xbox 360 controller (SDL types XBOXONE, XBOX360): the library's Xbox translation
// (renhdrum_xbox_rumble_*, RenHDrum's docs/integration/xbox.md) instead of SDL's plain rumble - each side's two bands,
// amplitude and frequency, become the two grip motors. Always the library's two-motor mode (0.8.0): the share it gives
// the trigger motors goes to the grip on that side. The trigger motors are left out (owner 2026-12-11: on Linux, wired,
// the xpad driver doesn't expose them; the trigger kicks and RT answering the touch pointer were tried and dropped).
// A thread of its own ticks the library every 5 ms (it says when to send: 10 ms apart wired, 20 over Bluetooth) and
// sends with SDL_RumbleGamepad (2 s). Strength: Controls > Vibration strength scales what the library returns.
// CTOAD_RENHDRUM_XBOX=0: SDL's rumble as before. CTOAD_LOG_RUMBLE=1 logs the motors sent.
static SDL_Mutex *xb_lock;              // (xb: created / destroyed on the event thread, fed by the game's, ticked by xb_thread)
static RenHdcXboxRumble *xb;
static _Atomic uint32_t xb_id;          // the controller it drives (0: none): input_vibration skips SDL's rumble
static SDL_Thread *xb_thread;
static _Atomic bool xb_stop_flag;
static int xb_on = -1;

static uint16_t xb_scale(uint32_t v, int s) { v = v * (uint32_t)s / 100u; return v > 65535 ? 65535 : (uint16_t)v; }

static int SDLCALL xb_main(void *arg) {
    (void)arg;
    uint16_t m[4] = {0}, sent[2] = {0};
    while (!atomic_load(&xb_stop_flag)) {
        SDL_DelayPrecise(5000000ull);
        uint64_t ns = SDL_GetTicksNS();
        const uint32_t id = atomic_load(&xb_id);
        bool due = false;
        SDL_LockMutex(xb_lock);
        if (xb) due = rh.xb_tick(xb, (int64_t)(ns / 1000), m) == 1;
        SDL_UnlockMutex(xb_lock);
        if (!due) continue;
        const int s = g_settings.rumble ? strength(0) : 0;
        uint16_t out[2] = {xb_scale(m[0], s), xb_scale(m[1], s)};
        if (out[0] == sent[0] && out[1] == sent[1] && !(out[0] | out[1])) continue;
        SDL_LockJoysticks();
        SDL_Gamepad *p = id ? SDL_GetGamepadFromID(id) : NULL;
        bool ok = p && SDL_RumbleGamepad(p, out[0], out[1], (out[0] | out[1]) ? 2000 : 0);
        SDL_UnlockJoysticks();
        if (!ok) {  // (some paths refuse it until a first press: the next tick sends it again)
            SDL_LockMutex(xb_lock);
            if (xb) rh.xb_resend(xb);
            SDL_UnlockMutex(xb_lock);
            continue;
        }
        if (log_on > 0 && (out[0] != sent[0] || out[1] != sent[1]))
            LOG("[rumble] RenHDrum Xbox: grips %.2f %.2f\n", out[0] / 65535.0, out[1] / 65535.0);
        sent[0] = out[0], sent[1] = out[1];
    }
    return 0;
}

static void xbox_stop(void) {
    uint32_t id = atomic_exchange(&xb_id, 0);
    if (xb_thread) { atomic_store(&xb_stop_flag, true); SDL_WaitThread(xb_thread, NULL); xb_thread = NULL; }
    if (id) {
        SDL_LockJoysticks();
        SDL_Gamepad *p = SDL_GetGamepadFromID(id);
        if (p) SDL_RumbleGamepad(p, 0, 0, 0);
        SDL_UnlockJoysticks();
        LOG("[rumble] RenHDrum: off for that Xbox controller\n");
    }
    SDL_LockMutex(xb_lock);
    if (xb) rh.xb_destroy(xb), xb = NULL;
    SDL_UnlockMutex(xb_lock);
}

static void xbox_start(SDL_Gamepad *p, bool one) {
    bool bt = SDL_GetGamepadConnectionState(p) == SDL_JOYSTICK_CONNECTION_WIRELESS;
    if (!xb_lock) xb_lock = SDL_CreateMutex();
    SDL_LockMutex(xb_lock);
    xb = rh.xb_create_motors(bt, 2);
    SDL_UnlockMutex(xb_lock);
    if (!xb) return;
    SDL_RumbleGamepad(p, 0, 0, 0);
    atomic_store(&xb_stop_flag, false);
    atomic_store(&xb_id, SDL_GetGamepadID(p));
    xb_thread = SDL_CreateThread(xb_main, "renhdrum xbox", NULL);
    LOG("[rumble] RenHDrum: the %s's grip motors (%s)\n", one ? "Xbox One / Series controller" : "Xbox 360 controller",
        bt ? "Bluetooth" : "wired");
}

// The event thread, every frame: player 1's controller, if it is an Xbox one
static void xbox_frame(uint32_t id, SDL_Gamepad *p) {
    if (xb_on < 0) {
        const char *e = getenv("CTOAD_RENHDRUM_XBOX");
        xb_on = !(e && !atoi(e)) && rh.xb_create_motors && rh.xb_destroy && rh.xb_push && rh.xb_tick && rh.xb_resend;
    }
    if (!xb_on) return;
    SDL_GamepadType t = p ? SDL_GetGamepadType(p) : SDL_GAMEPAD_TYPE_UNKNOWN;
    bool xbox = t == SDL_GAMEPAD_TYPE_XBOXONE || t == SDL_GAMEPAD_TYPE_XBOX360;
    static uint32_t tried;  // (a controller it didn't take: not again until another is player 1)
    uint32_t have = atomic_load(&xb_id);
    if (have && (have != id || !xbox)) xbox_stop(), have = 0, tried = 0;
    if (!have && xbox && tried != id) tried = id, xbox_start(p, t == SDL_GAMEPAD_TYPE_XBOXONE);
    if (!xbox) tried = 0;
}

// (renhdrum_vibration) one side's value for the Xbox controller: true when the library plays it
static bool xbox_vibration(uint32_t id, int side, const float a[4]) {
    if (!id || atomic_load(&xb_id) != id) return false;
    SDL_LockMutex(xb_lock);
    if (xb) rh.xb_push(xb, (int64_t)(SDL_GetTicksNS() / 1000), side == 1, a[0], a[1], a[2], a[3]);
    SDL_UnlockMutex(xb_lock);
    if (log_on > 0) LOG("[rumble] RenHDrum Xbox side %d: %.2f @ %.0f Hz, %.2f @ %.0f Hz\n", side, a[0], a[1], a[2], a[3]);
    return true;
}

// The event thread, every frame (input.c input_frame): each player's DualSense its own HD rumble (owner 2026-12-14), the
// vibration settings' strengths, a USB controller's late audio device, and the speaker on one of them
void renhdrum_frame(void) {
    if (!load()) return;
    if (log_on < 0) log_on = getenv("CTOAD_LOG_RUMBLE") != NULL;
    extern uint32_t input_p2_id(void);
    const uint32_t ids[2] = {input_primary_id(), input_p2_id()};
    SDL_Gamepad *pads[2];
    bool ds[2];
    for (int k = 0; k < 2; k++) {
        pads[k] = ids[k] ? SDL_GetGamepadFromID(ids[k]) : NULL;
        ds[k] = pads[k] && SDL_GetGamepadType(pads[k]) == SDL_GAMEPAD_TYPE_PS5;
    }
    // Two DualSenses on USB: the HD rumble on player 1's only (owner 2026-12-14) - their audio devices, which carry it,
    // have the same name and SDL can't tell which is whose, so the rumbles could cross; player 2's keeps SDL's rumble.
    // (Player 1's on Bluetooth, or none: player 2's on USB has it.)
    bool usb[2];
    for (int k = 0; k < 2; k++) usb[k] = ds[k] && SDL_GetGamepadConnectionState(pads[k]) == SDL_JOYSTICK_CONNECTION_WIRED;
    const bool p2_usb_off = usb[0] && usb[1];
    // (every stop first: a controller going from one player to the other is let go before it is taken again)
    for (int k = 0; k < 2; k++) {
        Slot *sl = &slots[k];
        uint32_t have = atomic_load(&sl->id);
        if (have && (have != ids[k] || !ds[k] || strength(k) != sl->volume || (k == 1 && p2_usb_off)))
            stop(k), sl->tried = 0;  // (a new strength: again)
        if (!ds[k]) sl->tried = 0;
    }
    static bool told;
    if (p2_usb_off && !told) LOG("[rumble] RenHDrum: two DualSenses on USB - HD rumble on player 1's only, SDL's on player 2's\n");
    told = p2_usb_off;
    for (int k = 0; k < 2; k++) {
        Slot *sl = &slots[k];
        if (k == 1 && p2_usb_off) continue;
        if (!atomic_load(&sl->id) && ds[k] && sl->tried != ids[k]) {
            if (atomic_load(&sl->bt36_id) != ids[k]) atomic_store(&sl->bt36_id, 0);  // (another controller: 0x32 until its speaker plays)
            sl->tried = ids[k];
            start(k, pads[k]);
        }
    }
    xbox_frame(ids[0], pads[0]);  // (player 1's Xbox controller)
    triggers_frame(0, ds[0] && atomic_load(&slots[0].id) == ids[0] ? pads[0] : NULL);
    triggers_frame(1, ds[1] ? pads[1] : NULL);  // (player 2's R2, if its controller is a DualSense)
    for (int k = 0; k < 2; k++) {
        Slot *sl = &slots[k];
        uint32_t id = atomic_load(&sl->id);
        // The microphone muted (owner 2026-12-07): ONCE per controller taken, 0.5 s after, with its mute light off - SDL's
        // DS5 effects block: [1] 0x01 mic light + 0x02 power save controlled, [8] the light (off), [9] 0x10 mic muted
        if (!id) sl->mic_ns = 0;
        else if (sl->mic_id != id) {
            if (!sl->mic_ns) sl->mic_ns = plat_now_ns();
            else if (plat_now_ns() - sl->mic_ns >= 500000000ull) {
                uint8_t fx[47] = {0};
                fx[1] = 0x03, fx[8] = 0x00, fx[9] = 0x10;
                bool ok = SDL_SendGamepadEffect(pads[k], fx, sizeof fx);
                LOG("[rumble] DualSense: player %d's microphone muted (light off)%s\n", k + 1, ok ? "" : ": SDL refused it");
                sl->mic_id = id, sl->mic_ns = 0;
            }
        }
        if (id && sl->wired && !sl->stream && plat_now_ns() - sl->audio_tried_ns > 2000000000ull) {
            sl->audio_tried_ns = plat_now_ns();
            audio_open(sl);
        }
    }
    {   // the speaker: player 1's DualSense, with one player only (owner 2026-12-14: with two, the game's sounds stay on
        // the TV), while the setting says so and the controller can play it (USB: its audio device is open)
        extern bool ct_two_players(void);
        bool two = ids[1] || ct_two_players();
        int k = !two && atomic_load(&slots[0].id) ? 0 : -1;
        const Slot *sl = k >= 0 ? &slots[k] : NULL;
        bool can = sl && g_settings.pad_speaker && g_settings.pad_speaker_volume > 0 && sl->dsp && rh.audio_push &&
                   (sl->wired ? sl->stream != NULL : sl->hid && rh.bt36_report);
        int want = can ? k : -1, was = atomic_load(&speaker_slot);
        if (want != was) {
            SDL_LockMutex(lock);
            if (was >= 0 && slots[was].dsp) rh.speaker(slots[was].dsp, 0);
            if (want >= 0) rh.speaker(slots[want].dsp, 1);
            SDL_UnlockMutex(lock);
            atomic_store(&speaker_slot, want);
            if (want >= 0) LOG("[rumble] RenHDrum: player %d's controller's speaker on (%s)\n", want + 1, slots[want].wired ? "USB" : "Bluetooth");
            else LOG("[rumble] RenHDrum: the controller's speaker off\n");
        }
    }
}

// The game's vibration value for one side of a player's controller (input.c input_vibration): true when the library
// plays it (SDL's rumble then stays off)
bool renhdrum_vibration(uint32_t id, int side, const float v[4]) {
    if (!id) return false;
    int k = atomic_load(&slots[0].id) == id ? 0 : atomic_load(&slots[1].id) == id ? 1 : -1;
    if (k < 0 && atomic_load(&xb_id) != id) return false;
    const bool on = k == 1 ? g_settings.p2_rumble : g_settings.rumble;  // (that player's Vibration)
    float a[4];
    for (int b = 0; b < 2; b++) {
        float amp = v[2 * b], f = v[2 * b + 1];
        a[2 * b] = isfinite(amp) && on ? fminf(fmaxf(amp, 0), 1) : 0;
        a[2 * b + 1] = isfinite(f) && f > 0 ? f : b ? 320 : 160;  // (the bands' neutral frequencies)
    }
    if (xbox_vibration(id, side, a)) return true;
    if (k < 0) return false;
    Slot *sl = &slots[k];
    if (a[0] > 0 || a[2] > 0) atomic_store(&sl->last_active_ns, plat_now_ns());
    SDL_LockMutex(lock);
    if (sl->dsp) rh.half_target(sl->dsp, side == 1, a[0], a[1], a[2], a[3]);
    SDL_UnlockMutex(lock);
    if (log_on > 0) LOG("[rumble] RenHDrum player %d side %d: %.2f @ %.0f Hz, %.2f @ %.0f Hz\n", k + 1, side, a[0], a[1], a[2], a[3]);
    return true;
}

// (ct_sounds.c, the game's thread) the chosen sounds go to the speaker now
bool renhdrum_speaker_wanted(void) { return atomic_load(&speaker_slot) >= 0; }

// (audio.c, its thread) one voice's sound for the speaker, mono, -1..1: false when the speaker isn't playing (the PC's
// speakers play it then)
bool renhdrum_speaker_push(uint32_t voice, const float *pcm, size_t frames, int rate) {
    int k = atomic_load(&speaker_slot);
    if (k < 0) return false;
    Slot *sl = &slots[k];
    float p = g_settings.pad_speaker_volume / 100.0f, gain = p * p, buf[1024];
    for (size_t off = 0; off < frames;) {
        size_t n = frames - off < 1024 ? frames - off : 1024;
        for (size_t i = 0; i < n; i++) buf[i] = pcm[off + i] * gain;
        SDL_LockMutex(lock);
        int32_t r = sl->dsp ? rh.audio_push(sl->dsp, voice, RENHDRUM_SND_DEVICE, buf, n, 1, rate) : -1;
        SDL_UnlockMutex(lock);
        static int logged;
        if (!logged++ || (r < 0 && logged < 20)) LOG("[rumble] RenHDrum: speaker sound pushed (%zu frames, %d Hz): %d\n", n, rate, r);
        off += n;
    }
    atomic_store(&sl->last_active_ns, plat_now_ns());
    return true;
}

void renhdrum_shutdown(void) {
    if (loaded != 1) return;
    stop(0), stop(1);
    xbox_stop();
    triggers_release(1, trig[1].id ? SDL_GetGamepadFromID(trig[1].id) : NULL);
}
