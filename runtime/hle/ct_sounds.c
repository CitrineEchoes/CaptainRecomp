// The game's sounds by name (owner 2026-12-11): the ones the owner chose play on the DualSense's speaker, and
// CTOAD_SOUND_LOG=1 shows every sound the game plays (for choosing them).
//
// Every sound the game starts - a sound effect, a held (looping) one, music, a jingle - passes through one of nn::atk's
// virtual detail_SetupSound functions (SoundStartable's StartSound / HoldSound / PrepareSound call it), with the sound's
// id in w2: a SoundActor's (the sound effects, its SoundArchivePlayer at +8) or sead::AudioPlayerNin's (music; its
// SoundArchivePlayer at +8, which its thunk's this already is). The player's SoundArchive is at +0x28.
//
// The speaker: audio.c (ct_speaker_wave) sends the voices of the chosen sounds (speaker_names) to the controller's
// speaker instead of the PC's (renhdrum.c renhdrum_speaker_push), recognised by the wave data they read:
// - most are sequence sounds (type 1): their notes come from banks the other sounds share. A chosen one's player
//   (SequenceSound +0x238, the driver::SequenceSoundPlayer) is marked when the sound starts (unmarked when its pooled
//   sound starts another); each note it plays goes through the virtual SequenceNoteOnCallback::NoteOn, which returns
//   the note's driver::Channel - its wave data per channel at +0x1a0 + c * 0x80 (Channel::AppendWaveBuffer), the
//   channel count at its MultiVoice (+0x190) +0x1c0. That data address is taken for the next voice that starts on it.
// - a wave sound (type 3, the Wsd ones): the game's own functions give where its wave files are - the wave sound file's
//   notes (WaveSoundFileReader::ReadNoteInfo: wave archive, index) and Util::GetWaveFile -, taken for any voice that
//   starts on them in the next second.
// A voice keeps its wave while it reads from it (until it's a new voice): the memory may hold other waves after a level
// is left, so a wave is only taken in the second after its sound or note starts.
// Settings: Controls > DualSense > Controller speaker, Speaker volume (renhdrum.c).
//
// CTOAD_SPEAKER_TEST=1 (tests without a DualSense): the chosen sounds are found and taken from the PC's speakers as if
// the speaker played them, and audio.c logs each voice it takes ("[speaker] voice").
// CTOAD_SOUND_LOG=1: the menu draws the recent sounds in a corner (menu.mm sound_log_overlay) and the log gets a line
// for each one the first time it's heard, numbered in that order: "[sound] #12 SeSyCoin".
#include <SDL3/SDL.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../rt.h"

bool renhdrum_speaker_wanted(void);  // (renhdrum.c: the setting on and a DualSense to play it)

typedef struct {
    char name[64];
    uint32_t id;
    int number;     // (in the order first heard, from 1)
    int count;      // times started (a held sound counts again only after a pause)
    bool hold;
    uint64_t last_ns, first_ns;
} CtSound;

#define MAX_SOUNDS 2048
static CtSound sounds[MAX_SOUNDS];
static int n_sounds;
static atomic_flag lock = ATOMIC_FLAG_INIT;
static uint64_t fn_label, archive_seen;
static bool log_on, hooks_on;
static __thread bool noted;  // (one start can pass through two of the hooked functions: counted once)

bool ct_sounds_on(void) { return log_on; }

bool ct_speaker_test(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CTOAD_SPEAKER_TEST"); on = e && *e == '1'; }
    return on;
}

static bool gp(uint64_t p) { return p >= GUEST_LO && p < GUEST_HI - 0x40 && !(p & 7); }

// A guest function's result, the caller's registers kept
static uint64_t gcall(Cpu *c, uint64_t fn, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    uint64_t save[8];
    memcpy(save, c->x, sizeof save);
    c->x[0] = a0, c->x[1] = a1, c->x[2] = a2, c->x[3] = a3;
    guest_call(c, fn);
    uint64_t r = c->x[0];
    memcpy(c->x, save, sizeof save);
    return r;
}

// ------------------------------------------------------------------ the speaker's sounds
// The owner's list (2026-12-11), with the archive's own spelling
static const char *const speaker_names[] = {
    "SeSySeasonSelectDecide", "SeSyCourseSelectBookPrevPage", "SeSyCourseSelectBookNextPage",
    "SeSyCourseSelectBookDecideCource", "SeSyPointerCenter", "SeSyCoinChameleonAppear", "SeOjBlockPowAct",
    "SeBvBossFireRoar2", "SeSyGoalItemSpin", "SePmSwitchLight", "SeSyGoalItemGot", "SeOjAssistCommonOn",
    "SeOjAssistCommonOff", "SeSyCollectItemEmptySpin", "SePvDoublePlayerAppear", "SeSyRiddleS",
    "SeSyTouchRotatePanelGuideOut", "SeSyTouchRotatePanelGuideIn", "SeSyTouchRotatePanelRotateLeft",
    "SeSyTouchRotatePanelRotateRight", "SeOjLauncherNormalLaunch", "WsdSyItemAppear", "SeSy1UP", "WsdSyPowerDown",
    "WsdSyPowerUpHigh", "SeSyPlayerNumDecrease", "SeSyDamageLast", "SeBvBossBirdDBSHello", "SeMeEchoBlockDrcTouched",
    "SeBvBossLavaWMagmaAppearVoice02", "SePvGetGreenStar", "SeSvDotKinopioShoutBravo",
    "SeSyWipeClearBonusAppearMiss", "SeSyCourseSelectBookGetComplete",
};
#define N_SPEAKER (sizeof speaker_names / sizeof speaker_names[0])
static struct { uint64_t archive; uint32_t ids[N_SPEAKER]; uint8_t types[N_SPEAKER]; } archives[4];  // (the game has two:
                                                                                                      //  music, sound effects)
static uint64_t seq_vtable;  // (nn::atk::detail::SequenceSound's, its address point)
static uint64_t fn_item_id, fn_sound_type, fn_file_id, fn_file_addr, fn_wsd_info, fn_wsd_reader, fn_note_count,
    fn_note_info, fn_wave_file;

// The chosen sounds' waves in memory, and when their sound last started (audio.c reads them on its own thread)
#define MAX_WAVES 128
static struct { _Atomic uint64_t lo, hi, ns; _Atomic int pending; } waves[MAX_WAVES];  // (pending: voices to take, -1 any)

static void wave_started(uint64_t lo, uint64_t hi, uint64_t now, int voices) {
    int slot = -1;
    for (int i = 0; i < MAX_WAVES; i++) {
        if (atomic_load(&waves[i].lo) == lo) { slot = i; break; }
        if (slot < 0 && !atomic_load(&waves[i].lo)) slot = i;
    }
    if (slot < 0) {  // (full: the one started longest ago)
        slot = 0;
        for (int i = 1; i < MAX_WAVES; i++) if (atomic_load(&waves[i].ns) < atomic_load(&waves[slot].ns)) slot = i;
    }
    bool live = atomic_load(&waves[slot].lo) == lo && now - atomic_load(&waves[slot].ns) < 1000000000ull;
    int was = live ? atomic_load(&waves[slot].pending) : 0;
    atomic_store(&waves[slot].pending, voices < 0 || was < 0 ? -1 : was + voices);
    atomic_store(&waves[slot].ns, now);
    atomic_store(&waves[slot].hi, hi);
    atomic_store(&waves[slot].lo, lo);
}

// (audio.c, its thread: a voice reading `addr`, which isn't the speaker's yet) the wave of a chosen sound started in the
// last second that holds addr: its range, true
bool ct_speaker_wave(uint64_t addr, uint64_t *lo, uint64_t *hi) {
    uint64_t now = SDL_GetTicksNS();
    for (int i = 0; i < MAX_WAVES; i++) {
        uint64_t l = atomic_load(&waves[i].lo);
        if (!l || addr < l || now - atomic_load(&waves[i].ns) > 1000000000ull) continue;
        uint64_t h = atomic_load(&waves[i].hi);
        if (addr >= h) continue;
        int p = atomic_load(&waves[i].pending);
        while (p > 0 && !atomic_compare_exchange_weak(&waves[i].pending, &p, p - 1)) {}
        if (p == 0) continue;  // (its voices taken already)
        *lo = l, *hi = h;
        return true;
    }
    return false;
}

// The chosen sounds' ids in an archive (found the first time it's seen; NULL with more than 4)
static int speaker_archive(Cpu *c, uint64_t archive) {
    int a = 0;
    for (; a < 4 && archives[a].archive; a++)
        if (archives[a].archive == archive) return a;
    if (a == 4) return -1;
    archives[a].archive = archive;
    int found = 0;
    for (size_t i = 0; i < N_SPEAKER; i++) {
        uint32_t id = (uint32_t)gcall(c, fn_item_id, archive, (uint64_t)(uintptr_t)speaker_names[i], 0, 0);
        archives[a].ids[i] = id;
        if (id == 0xffffffffu) { if (log_on) LOG("[speaker] %s: not in archive %d\n", speaker_names[i], a); continue; }
        uint32_t type = (uint32_t)gcall(c, fn_sound_type, archive, id, 0, 0);
        archives[a].types[i] = (uint8_t)type;
        if (type != 1 && type != 3) LOG("[speaker] %s: type %u, neither a sequence nor a wave sound: stays on the PC's speakers\n", speaker_names[i], type);
        found++;
    }
    LOG("[speaker] %d of %d chosen sounds in sound archive %d\n", found, (int)N_SPEAKER, a);
    if (ct_speaker_test())  // (the names like the two not found, for the list)
        for (uint32_t id = 0x01000000, misses = 0; misses < 256 && id < 0x01010000; id++) {
            uint64_t l = gcall(c, fn_label, archive, id, 0, 0);
            if (l < GUEST_LO || l >= GUEST_HI - 64) { misses++; continue; }
            misses = 0;
            const char *n = (const char *)(uintptr_t)l;
            if (strstr(n, "PowerUp") || strstr(n, "Numb") || strstr(n, "PlayerNum") || strstr(n, "Power"))
                LOG("[speaker] archive %d has %s\n", a, n);
        }
    return a;
}

// Sequence sounds: the players of the chosen ones playing now (a sound's player marked when it starts)
#define MAX_SEQ 64
static struct { _Atomic uint64_t player; _Atomic int chosen; } seqs[MAX_SEQ];  // (chosen: index + 1, 0 none)

// (after a sound's setup) its sound object's player marked with the chosen sound, or unmarked
static void seq_started(uint64_t handle, int chosen) {
    uint64_t sound = gp(handle) ? *(uint64_t *)(uintptr_t)handle : 0;
    if (!gp(sound) || !seq_vtable || *(uint64_t *)(uintptr_t)sound != seq_vtable) return;
    uint64_t player = sound + 0x238;
    int slot = -1, free_slot = -1;
    for (int i = 0; i < MAX_SEQ; i++) {
        uint64_t p = atomic_load(&seqs[i].player);
        if (p == player) { slot = i; break; }
        if (free_slot < 0 && (!p || !atomic_load(&seqs[i].chosen))) free_slot = i;
    }
    if (chosen < 0) { if (slot >= 0) atomic_store(&seqs[slot].chosen, 0); return; }
    if (slot < 0 && (slot = free_slot) < 0) return;
    atomic_store(&seqs[slot].chosen, chosen + 1);
    atomic_store(&seqs[slot].player, player);
}

// SequenceNoteOnCallback::NoteOn (the sound thread): (this, player, bank, NoteOnInfo) -> the note's Channel
static GuestFn original_note_on;
static void seq_note_on(Cpu *c) {
    uint64_t player = c->x[1];
    original_note_on(c);
    uint64_t ch = c->x[0];
    if (!gp(ch)) return;
    int chosen = 0;
    for (int i = 0; i < MAX_SEQ && !chosen; i++)
        if (atomic_load(&seqs[i].player) == player) chosen = atomic_load(&seqs[i].chosen);
    if (!chosen) return;
    uint64_t mv = *(uint64_t *)(uintptr_t)(ch + 0x190);
    uint32_t n = gp(mv) ? *(uint32_t *)(uintptr_t)(mv + 0x1c0) : 1;
    if (n < 1 || n > 2) n = 1;
    uint64_t now = SDL_GetTicksNS();
    for (uint32_t k = 0; k < n; k++) {
        uint64_t a = *(uint64_t *)(uintptr_t)(ch + 0x1a0 + k * 0x80);
        if (a >= GUEST_LO && a < GUEST_HI) wave_started(a, a + 1, now, 1);
    }
    if (ct_speaker_test() || log_on) LOG("[speaker] %s: a note (%u channel%s, data %llx)\n", speaker_names[chosen - 1], n,
                                         n > 1 ? "s" : "", (unsigned long long)*(uint64_t *)(uintptr_t)(ch + 0x1a0));
}

// A chosen sound starting: where its waves are, taken for the speaker for the next second
static void speaker_start(Cpu *c, uint64_t archive, uint64_t player, uint32_t id, const char *name) {
    if (!gp(player)) return;
    uint32_t file = (uint32_t)gcall(c, fn_file_id, archive, id, 0, 0);
    uint64_t wsd = gcall(c, fn_file_addr, player, file, 0, 0);
    if (!gp(wsd)) { LOG("[speaker] %s: its wave sound file isn't in memory\n", name); return; }
    uint32_t info[16] = {0};
    if (!(gcall(c, fn_wsd_info, archive, id, (uint64_t)(uintptr_t)info, 0) & 1)) return;
    uint64_t reader[8] = {0};
    gcall(c, fn_wsd_reader, (uint64_t)(uintptr_t)reader, wsd, 0, 0);
    uint32_t notes = (uint32_t)gcall(c, fn_note_count, (uint64_t)(uintptr_t)reader, info[0], 0, 0);
    uint64_t now = SDL_GetTicksNS();
    int n = 0;
    for (uint32_t k = 0; k < notes && k < 8; k++) {
        uint32_t note[16] = {0};
        gcall(c, fn_note_info, (uint64_t)(uintptr_t)reader, (uint64_t)(uintptr_t)note, info[0], k);
        uint64_t wav = gcall(c, fn_wave_file, note[0], note[1], archive, player);
        if (!gp(wav) || memcmp((const void *)(uintptr_t)wav, "FWAV", 4)) continue;
        uint32_t size = *(const uint32_t *)(uintptr_t)(wav + 0xc);
        if (size < 0x40 || size > 0x4000000) continue;
        wave_started(wav, wav + size, now, -1);
        n++;
    }
    static int logged;
    if (log_on || logged++ < 40) LOG("[speaker] %s: %d of %u waves to the speaker\n", name, n, notes);
}

// ------------------------------------------------------------------ the hooks
static __thread int t_chosen;     // (note: the sound starting is chosen sound t_chosen, a sequence; -1 not)
static __thread bool t_speaker;   // (note: the speaker is on: the hook marks or unmarks the sound's player)
static bool note(Cpu *c, uint64_t archive, uint64_t player, uint32_t id, bool hold) {
    t_chosen = -1, t_speaker = false;
    if (!gp(archive)) archive = archive_seen;
    if (!gp(archive) || !fn_label) return false;
    archive_seen = archive;
    int a = fn_wave_file && gp(player) && (renhdrum_speaker_wanted() || ct_speaker_test()) ? speaker_archive(c, archive) : -1;
    t_speaker = a >= 0;
    for (size_t i = 0; a >= 0 && i < N_SPEAKER; i++)
        if (archives[a].ids[i] == id) {
            if (archives[a].types[i] == 3) speaker_start(c, archive, player, id, speaker_names[i]);
            else if (archives[a].types[i] == 1) t_chosen = (int)i;
            break;
        }
    if (!log_on) return true;
    uint64_t label = gcall(c, fn_label, archive, id, 0, 0);
    char name[64];
    if (label >= GUEST_LO && label < GUEST_HI - 64) snprintf(name, sizeof name, "%s", (const char *)(uintptr_t)label);
    else snprintf(name, sizeof name, "(id 0x%x)", id);
    uint64_t now = SDL_GetTicksNS();
    while (atomic_flag_test_and_set_explicit(&lock, memory_order_acquire)) {}
    CtSound *s = NULL;
    for (int i = 0; i < n_sounds; i++)
        if (sounds[i].id == id && !strcmp(sounds[i].name, name)) { s = &sounds[i]; break; }
    bool fresh = false;
    if (!s && n_sounds < MAX_SOUNDS) {
        s = &sounds[n_sounds++];
        memset(s, 0, sizeof *s);
        snprintf(s->name, sizeof s->name, "%s", name);
        s->id = id, s->number = n_sounds, s->first_ns = now, fresh = true;
    }
    if (s) {
        if (fresh || !s->hold || now - s->last_ns > 200000000ull) s->count++;
        s->hold = hold, s->last_ns = now;
    }
    int number = s ? s->number : 0;
    atomic_flag_clear_explicit(&lock, memory_order_release);
    if (fresh) LOG("[sound] #%d %s%s\n", number, name, hold ? " (held)" : "");
    return true;
}

// (this, handle, id, hold, ...) for the detail_SetupSound ones; (this, handle, id, ...) for the ambient one
#define HOOK(fn, player_of, has_hold)                                                                    \
    static GuestFn original_##fn;                                                                        \
    static void fn(Cpu *c) {                                                                             \
        bool outer = !noted;                                                                             \
        uint64_t handle = c->x[1];                                                                       \
        if (outer) {                                                                                     \
            uint64_t self = c->x[0], player = player_of;                                                 \
            noted = note(c, gp(player) ? *(uint64_t *)(uintptr_t)(player + 0x28) : 0, player, (uint32_t)c->x[2], \
                         has_hold ? (c->x[3] & 1) != 0 : false);                                         \
        }                                                                                                \
        original_##fn(c);                                                                                \
        if (outer && noted && t_speaker) seq_started(handle, t_chosen);                                  \
        if (outer) noted = false;                                                                        \
    }
#define ACTOR_PLAYER (gp(self) ? *(uint64_t *)(uintptr_t)(self + 8) : 0)
HOOK(player_setup, self, true)
HOOK(actor_setup, ACTOR_PLAYER, true)
HOOK(actor_setup_ambient, ACTOR_PLAYER, false)
HOOK(sead_setup, self + 8, true)
HOOK(sead_setup_thunk, self, true)

// ---- the speaker's copy of the game's effects
// The game's reverb (sead::AudioFx*Nin on an nn::atk aux bus: the audio renderer sends the bus to the game's audio
// thread, which processes it and sends it back) runs once per frame for the PC's mix. The speaker's mix (audio.c, the
// chosen sounds alone) gets a copy of each such effect: the object, cloned with its own work memory (zeroed: no tail
// of the PC's sounds), run with the game's own code on the speaker's bus. Cloned again when the game sets the
// effect's parameters (a new level). One aux bus only: with more, the speaker's buses pass dry.
typedef struct {
    uint64_t obj, buf, last_ns, order;  // (order: when first run - a chain on one bus runs in its list's order)
    int type, dirty;
    uint32_t arg[6];
    uint8_t *clone, *wb;
    uint64_t wb_size;
} SpkFx;
enum { MAX_FX = 4, FX_OBJ = 0x800 };
static SpkFx spk_fx[MAX_FX];
static SDL_Mutex *fx_lock;
static GuestFn fx_orig[4], fx_set_orig[4];
static uint64_t fx_size_fn[4], fx_tpidr;
static const char *fx_names[4] = {"Delay", "ReverbHi", "ReverbStd", "I3DL2Reverb"};

static void fx_clone(Cpu *c, SpkFx *e) {
    uint64_t save[8];
    memcpy(save, c->x, sizeof save);
    c->x[0] = e->obj;
    guest_call(c, fx_size_fn[e->type]);
    uint64_t size = (uint32_t)c->x[0], lo = *(uint64_t *)(uintptr_t)(e->obj + 0x78);
    memcpy(c->x, save, sizeof save);
    if (!size || size > (64u << 20) || !gp(lo)) return;
    if (e->wb_size != size) {
        SDL_aligned_free(e->wb);  // (SDL's: the C library's aligned_alloc is not in Windows' C runtime)
        e->wb = SDL_aligned_alloc(64, (size + 63) & ~(uint64_t)63);
        e->wb_size = e->wb ? size : 0;
    }
    if (!e->clone) e->clone = SDL_aligned_alloc(64, FX_OBJ);
    if (!e->wb || !e->clone) return;
    memset(e->wb, 0, size);
    memcpy(e->clone, (const void *)(uintptr_t)e->obj, FX_OBJ);
    for (uint32_t off = 0x78; off < FX_OBJ; off += 8) {  // (its pointers into the work memory: into the clone's)
        uint64_t v;
        memcpy(&v, e->clone + off, 8);
        if (v >= lo && v < lo + size) v = v - lo + (uint64_t)(uintptr_t)e->wb, memcpy(e->clone + off, &v, 8);
    }
    e->dirty = 0;
    if (ct_speaker_test()) LOG("[speaker] effect %s %llx copied (%llu bytes of work memory)\n", fx_names[e->type],
                               (unsigned long long)e->obj, (unsigned long long)size);
}

static void fx_hook(Cpu *c, int k) {
    uint64_t self = c->x[0], buf = c->x[1], arg = c->x[2];
    fx_orig[k](c);
    if (!(renhdrum_speaker_wanted() || ct_speaker_test()) || !arg) return;
    uint64_t now = SDL_GetTicksNS();
    SDL_LockMutex(fx_lock);
    SpkFx *e = NULL;
    for (int i = 0; i < MAX_FX && !e; i++)
        if (spk_fx[i].obj == self) e = &spk_fx[i];
    if (!e) {  // (a new effect: in the stalest place)
        e = &spk_fx[0];
        for (int i = 1; i < MAX_FX; i++)
            if (spk_fx[i].last_ns < e->last_ns) e = &spk_fx[i];
        static uint64_t seq;
        e->obj = self, e->type = k, e->dirty = 1, e->order = ++seq;
    }
    e->buf = buf, e->last_ns = now;
    memcpy(e->arg, (const void *)(uintptr_t)arg, sizeof e->arg);
    fx_tpidr = c->tpidr;
    if (e->dirty || !e->clone) fx_clone(c, e);
    SDL_UnlockMutex(fx_lock);
}
static void fx0(Cpu *c) { fx_hook(c, 0); }
static void fx1(Cpu *c) { fx_hook(c, 1); }
static void fx2(Cpu *c) { fx_hook(c, 2); }
static void fx3(Cpu *c) { fx_hook(c, 3); }
static void fx_set(Cpu *c, int k) {
    uint64_t self = c->x[0];
    fx_set_orig[k](c);
    SDL_LockMutex(fx_lock);
    for (int i = 0; i < MAX_FX; i++)
        if (spk_fx[i].obj == self) spk_fx[i].dirty = 1;
    SDL_UnlockMutex(fx_lock);
}
static void fs0(Cpu *c) { fx_set(c, 0); }
static void fs1(Cpu *c) { fx_set(c, 1); }
static void fs2(Cpu *c) { fx_set(c, 2); }
static void fs3(Cpu *c) { fx_set(c, 3); }

// (audio.c) the speaker's aux bus through the copies: in and out, ch channels of n samples. 0: no effect to copy
// (none running, or more than one bus): the caller passes it dry.
int ct_speaker_fx(float *const *in, float *const *out, int ch, uint32_t n) {
    if (!fx_lock || ch < 1 || ch > 6 || n > 1024) return 0;
    static int32_t buf[6 * 1024];
    static Cpu cpu __attribute__((aligned(16)));
    static uint8_t *stack;
    if (!stack && !(stack = SDL_aligned_alloc(16, 256 << 10))) return 0;
    uint64_t now = SDL_GetTicksNS();
    SDL_LockMutex(fx_lock);
    SpkFx *live[MAX_FX];
    int nl = 0;
    for (int i = 0; i < MAX_FX; i++) {
        SpkFx *e = &spk_fx[i];
        if (e->obj && e->clone && e->wb && !e->dirty && now - e->last_ns < 500000000ull) {
            if (nl && e->buf != live[0]->buf) { SDL_UnlockMutex(fx_lock); return 0; }
            live[nl++] = e;
        }
    }
    if (!nl) { SDL_UnlockMutex(fx_lock); return 0; }
    for (int a = 1; a < nl; a++)
        for (int b = a; b > 0 && live[b]->order < live[b - 1]->order; b--) { SpkFx *t = live[b]; live[b] = live[b - 1], live[b - 1] = t; }
    for (int c = 0; c < ch; c++)
        for (uint32_t i = 0; i < n; i++) {
            float v = in[c][i];
            buf[c * n + i] = (int32_t)(v > 2e9f ? 2e9f : v < -2e9f ? -2e9f : v);
        }
    for (int a = 0; a < nl; a++) {
        SpkFx *e = live[a];
        uint32_t arg[6];
        memcpy(arg, e->arg, sizeof arg);
        arg[0] = n, arg[3] = (uint32_t)ch, arg[4] = n * (uint32_t)ch;
        memset(&cpu, 0, offsetof(Cpu, v));
        cpu.x[0] = (uint64_t)(uintptr_t)e->clone, cpu.x[1] = (uint64_t)(uintptr_t)buf, cpu.x[2] = (uint64_t)(uintptr_t)arg;
        cpu.sp = ((uint64_t)(uintptr_t)stack + (256 << 10)) & ~(uint64_t)15;
        cpu.tpidr = fx_tpidr;
        fx_orig[e->type](&cpu);
    }
    SDL_UnlockMutex(fx_lock);
    static int said;
    if (!said && ct_speaker_test()) said = 1, LOG("[speaker] the speaker's bus through the copy of %s\n", fx_names[live[0]->type]);
    for (int c = 0; c < ch; c++)
        for (uint32_t i = 0; i < n; i++) out[c][i] = (float)buf[c * n + i];
    return 1;
}

void ct_sounds_boot(void) {
    const char *e = getenv("CTOAD_SOUND_LOG");
    log_on = e && *e == '1';
    static const struct { const char *sym; HostFn fn; GuestFn *orig; } hooks[] = {
        {"_ZN2nn3atk18SoundArchivePlayer17detail_SetupSoundEPNS0_11SoundHandleEjbPKcPKNS0_14SoundStartable9StartInfoE",
         player_setup, &original_player_setup},
        {"_ZN2nn3atk10SoundActor17detail_SetupSoundEPNS0_11SoundHandleEjbPKcPKNS0_14SoundStartable9StartInfoE",
         actor_setup, &original_actor_setup},
        {"_ZN2nn3atk10SoundActor32detail_SetupSoundWithAmbientInfoEPNS0_11SoundHandleEjPKcPKNS0_14SoundStartable9StartInfoEPNS0_6detail10BasicSound11AmbientInfoEPv",
         actor_setup_ambient, &original_actor_setup_ambient},
        {"_ZN4sead14AudioPlayerNin17detail_SetupSoundEPN2nn3atk11SoundHandleEjbPKcPKNS2_14SoundStartable9StartInfoE",
         sead_setup, &original_sead_setup},
        {"_ZThn8_N4sead14AudioPlayerNin17detail_SetupSoundEPN2nn3atk11SoundHandleEjbPKcPKNS2_14SoundStartable9StartInfoE",
         sead_setup_thunk, &original_sead_setup_thunk},
    };
    fn_label = loader_find_symbol("_ZNK2nn3atk12SoundArchive12GetItemLabelEj");
    static const struct { uint64_t *fn; const char *sym; } helpers[] = {
        {&fn_item_id, "_ZNK2nn3atk12SoundArchive9GetItemIdEPKc"},
        {&fn_sound_type, "_ZNK2nn3atk12SoundArchive12GetSoundTypeEj"},
        {&fn_file_id, "_ZNK2nn3atk12SoundArchive13GetItemFileIdEj"},
        {&fn_file_addr, "_ZNK2nn3atk18SoundArchivePlayer21detail_GetFileAddressEj"},
        {&fn_wsd_info, "_ZNK2nn3atk12SoundArchive24detail_ReadWaveSoundInfoEjPNS1_13WaveSoundInfoE"},
        {&fn_wsd_reader, "_ZN2nn3atk6detail19WaveSoundFileReaderC1EPKv"},
        {&fn_note_count, "_ZNK2nn3atk6detail19WaveSoundFileReader16GetNoteInfoCountEj"},
        {&fn_note_info, "_ZNK2nn3atk6detail19WaveSoundFileReader12ReadNoteInfoEPNS1_17WaveSoundNoteInfoEjj"},
        {&fn_wave_file, "_ZN2nn3atk6detail4Util11GetWaveFileEjjRKNS0_12SoundArchiveERKNS0_18SoundArchivePlayerE"},
    };
    bool all = true;
    for (size_t i = 0; i < sizeof helpers / sizeof helpers[0]; i++) all &= (*helpers[i].fn = loader_find_symbol(helpers[i].sym)) != 0;
    if (!all) fn_wave_file = 0;  // (the speaker's sounds can't be found: none)
    uint64_t vt = loader_find_symbol("_ZTVN2nn3atk6detail13SequenceSoundE");
    seq_vtable = vt ? vt + 0x10 : 0;
    uint64_t on = loader_find_symbol(
        "_ZN2nn3atk6detail20SequenceSoundRuntime22SequenceNoteOnCallback6NoteOnEPNS1_6driver19SequenceSoundPlayerEhRKNS4_10NoteOnInfoE");
    {   // (the game's effects: the speaker's copies)
        static const char *upd[4] = {"_ZN4sead15AudioFxDelayNin13UpdateSamplesEPiRKN2nn3atk9EffectAux16UpdateSamplesArgE",
                                     "_ZN4sead18AudioFxReverbHiNin13UpdateSamplesEPiRKN2nn3atk9EffectAux16UpdateSamplesArgE",
                                     "_ZN4sead19AudioFxReverbStdNin13UpdateSamplesEPiRKN2nn3atk9EffectAux16UpdateSamplesArgE",
                                     "_ZN4sead21AudioFxI3DL2ReverbNin13UpdateSamplesEPiRKN2nn3atk9EffectAux16UpdateSamplesArgE"};
        static const char *set[4] = {"_ZN4sead15AudioFxDelayNin8SetParamERKNS_20AudioFxDelayParamNinE",
                                     "_ZN4sead18AudioFxReverbHiNin8SetParamERKNS_23AudioFxReverbHiParamNinE",
                                     "_ZN4sead19AudioFxReverbStdNin8SetParamERKNS_24AudioFxReverbStdParamNinE",
                                     "_ZN4sead21AudioFxI3DL2ReverbNin8SetParamERKNS_26AudioFxI3DL2ReverbParamNinE"};
        static const char *size[4] = {"_ZNK4sead15AudioFxDelayNin18GetRequiredMemSizeEv",
                                      "_ZNK4sead18AudioFxReverbHiNin18GetRequiredMemSizeEv",
                                      "_ZNK4sead19AudioFxReverbStdNin18GetRequiredMemSizeEv",
                                      "_ZNK4sead21AudioFxI3DL2ReverbNin18GetRequiredMemSizeEv"};
        HostFn fu[4] = {fx0, fx1, fx2, fx3}, fs[4] = {fs0, fs1, fs2, fs3};
        fx_lock = SDL_CreateMutex();
        int n = 0;
        for (int k = 0; k < 4 && fx_lock; k++) {
            uint64_t u = loader_find_symbol(upd[k]), st = loader_find_symbol(set[k]);
            fx_size_fn[k] = loader_find_symbol(size[k]);
            if (!u || !st || !fx_size_fn[k] || !(fx_orig[k] = dispatch_lookup(u)) || !(fx_set_orig[k] = dispatch_lookup(st))) continue;
            hle_override(u, fu[k], "Captain Toad: the speaker's copies of the game's effects");
            hle_override(st, fs[k], "Captain Toad: the speaker's copies of the game's effects");
            n++;
        }
        LOG("[ct] hooks: the speaker's effects %d of 4\n", n);
    }
    if (on && seq_vtable && (original_note_on = dispatch_lookup(on))) hle_override(on, seq_note_on, "Captain Toad: the speaker's sequence notes");
    else LOG("[ct] hooks: the speaker's sequence notes not found (%llx %llx)\n", (unsigned long long)on, (unsigned long long)seq_vtable);
    int n = 0;
    for (size_t i = 0; fn_label && i < sizeof hooks / sizeof hooks[0]; i++) {
        uint64_t a = loader_find_symbol(hooks[i].sym);
        if (a && (*hooks[i].orig = dispatch_lookup(a))) hle_override(a, hooks[i].fn, "Captain Toad: the game's sounds by name"), n++;
    }
    hooks_on = n > 0;
    if (!hooks_on) log_on = false;
    LOG("[ct] hooks: sounds by name %d of 5 (speaker's sounds %s; CTOAD_SOUND_LOG %s)\n", n, fn_wave_file ? "found" : "not found",
        log_on ? "on" : "off");
}

// The sounds heard, the most recent first, for the overlay; returns how many were copied
int ct_sounds_recent(char (*names)[64], int *numbers, int *counts, bool *holds, double *ago, int max) {
    uint64_t now = SDL_GetTicksNS();
    while (atomic_flag_test_and_set_explicit(&lock, memory_order_acquire)) {}
    int idx[64], k = 0;
    if (max > 64) max = 64;
    for (int i = 0; i < n_sounds; i++) {  // (kept sorted, newest first: the max most recent)
        int j;
        if (k < max) j = k++;
        else if (sounds[i].last_ns > sounds[idx[max - 1]].last_ns) j = max - 1;
        else continue;
        idx[j] = i;
        for (; j > 0 && sounds[idx[j]].last_ns > sounds[idx[j - 1]].last_ns; j--) {
            int t = idx[j]; idx[j] = idx[j - 1]; idx[j - 1] = t;
        }
    }
    for (int i = 0; i < k; i++) {
        CtSound *s = &sounds[idx[i]];
        memcpy(names[i], s->name, 64);
        numbers[i] = s->number, counts[i] = s->count, holds[i] = s->hold;
        ago[i] = (now - s->last_ns) * 1e-9;
    }
    atomic_flag_clear_explicit(&lock, memory_order_release);
    return k;
}
