// More than 60 FPS (menu, Display > Frame rate; CTOAD_FPS=<hz> for tests): the game's logic stays at its own 60 ticks a
// second - movement, physics, enemies, timers, sound, the controllers' reading - and the picture is drawn as often as
// the setting says, each image with the camera and the models part of the way between the last two ticks.
//
// The method (which functions to hold back, the camera's and the skeletons' places, the light index to keep) is
// SuperTreasure's, games/supertreasure/game.cpp: Copyright (c) 2026 BelmanteGu, MIT License (LICENSE). Here the pace is
// the runtime's vsync timer (hle/vi.c vsync_period_ns, at ct_fps_hz), every hook is of a virtual function (hle_override:
// the game code library needs no change) and they are found by their symbols, so 1.4 and 1.4.2 are the same.
//
//   sead's frame: GameFrameworkNx::procFrame_ -> the tasks' calc (ControllerMgr::calc, GameSystem::movement) -> draw ->
//   wait for the vsync event. A frame between ticks runs all of it but those two; instead of the movement the scene's
//   LiveActorKit::preDrawGraphics (the last step of a tick) prepares the drawing for the camera in between.
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../rt.h"
#include "../settings.h"
#include "../nvn/rqueue.h"

uint64_t vi_vsync_count(void);
uint64_t vi_vsync_time(uint64_t count);

#define TICK_NS (1000000000.0 / 60)
#define FAR_SQ (500.0f * 500.0f)  // moved further than this in a tick: placed there, not gliding
#define CUT_DOT 0.8660254f        // the camera turned more than 30 degrees in a tick: a cut

static bool hooks_ok;
static bool ptr_ok(uint64_t p, uint64_t size) { return p >= GUEST_LO && p < GUEST_HI - size && !(p & 3); }
#define G64(a) (*(uint64_t *)(uintptr_t)(a))
#define G32(a) (*(uint32_t *)(uintptr_t)(a))
#define GF(a) ((float *)(uintptr_t)(a))

// The images a second the game draws now: the timer's rate (vi.c)
int ct_fps_hz(void) {
    static int env = -1;
    if (env < 0) { const char *e = getenv("CTOAD_FPS"); env = e ? atoi(e) : 0; }
    int hz = !hooks_ok ? 60 : env > 0 ? env : settings_game_hz();
    return hz < 60 ? 60 : hz;
}

static bool active;        // this frame: above 60
static bool tick = true;   // this frame runs the game's logic
static float alpha = 1;    // how far this image is from the tick before the last (0) to the last (1)
static uint32_t tick_no = 1, frame_no = 1;
static double due;         // the time since the last tick (ns)
static uint64_t last_ns, last_scene, last_kit;

// ---- the camera: sead::LookAtCamera, +0x08 the view matrix (3x4), +0x38 its place, +0x44 the target, +0x50 up
typedef struct { uint64_t cam; bool valid, applied; float prev[9], curr[9]; uint8_t saved[0x54]; } CamSlot;
#define CAMS 8
static CamSlot cams[CAMS];

static float dot3(const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static void sub3(float *o, const float *a, const float *b) { for (int i = 0; i < 3; i++) o[i] = a[i] - b[i]; }
static void norm3(float *v) {
    float l = sqrtf(dot3(v, v));
    if (l > 1e-6f) v[0] /= l, v[1] /= l, v[2] /= l;
}
static void cross3(float *o, const float *a, const float *b) {
    o[0] = a[1] * b[2] - a[2] * b[1], o[1] = a[2] * b[0] - a[0] * b[2], o[2] = a[0] * b[1] - a[1] * b[0];
}

static void camera_restore(void) {
    for (int i = 0; i < CAMS; i++)
        if (cams[i].applied) memcpy((void *)(uintptr_t)(cams[i].cam + 8), cams[i].saved, sizeof cams[i].saved), cams[i].applied = false;
}
// LiveActorKit +0x28 -> +0 SceneCameraInfo: +0 the number of views, +8 their array; a view: +4 in use, +8 its camera
static uint64_t view_camera(uint64_t kit, int i) {
    uint64_t dir = G64(kit + 0x28), info = ptr_ok(dir, 8) ? G64(dir) : 0;
    if (!ptr_ok(info, 0x10) || i >= (int32_t)G32(info)) return 0;
    uint64_t arr = G64(info + 8), view = ptr_ok(arr, 8 * CAMS) ? G64(arr + 8 * (uint64_t)i) : 0;
    if (!ptr_ok(view, 0x10) || !*(uint8_t *)(uintptr_t)(view + 4)) return 0;
    uint64_t cam = G64(view + 8);
    return ptr_ok(cam, 0x5c) ? cam : 0;
}
static void camera_tick(uint64_t kit) {
    for (int i = 0; i < CAMS; i++) {
        CamSlot *s = &cams[i];
        uint64_t cam = view_camera(kit, i);
        if (!cam) { s->valid = false, s->cam = 0; continue; }
        bool same = s->valid && s->cam == cam;
        if (same) memcpy(s->prev, s->curr, sizeof s->prev);
        memcpy(s->curr, GF(cam + 0x38), sizeof s->curr);
        if (!same) memcpy(s->prev, s->curr, sizeof s->prev);
        s->cam = cam, s->valid = true;
    }
}
static void camera_between(uint64_t kit) {
    if (alpha >= 0.999f) return;
    for (int i = 0; i < CAMS; i++) {
        CamSlot *s = &cams[i];
        uint64_t cam = view_camera(kit, i);
        if (!cam || !s->valid || s->cam != cam || !memcmp(s->prev, s->curr, sizeof s->prev)) continue;
        float d[3], a[3], b[3];
        sub3(d, s->curr, s->prev);
        if (dot3(d, d) > FAR_SQ) continue;
        sub3(a, s->prev + 3, s->prev), sub3(b, s->curr + 3, s->curr);
        norm3(a), norm3(b);
        if (dot3(a, b) < CUT_DOT) continue;
        if (!s->applied) memcpy(s->saved, (void *)(uintptr_t)(cam + 8), sizeof s->saved), s->applied = true;
        float v[9], x[3], y[3], z[3];
        for (int k = 0; k < 9; k++) v[k] = s->prev[k] + (s->curr[k] - s->prev[k]) * alpha;
        norm3(v + 6);
        sub3(z, v, v + 3), norm3(z), cross3(x, v + 6, z), norm3(x), cross3(y, z, x);
        float m[12] = {x[0], x[1], x[2], -dot3(x, v), y[0], y[1], y[2], -dot3(y, v), z[0], z[1], z[2], -dot3(z, v)};
        memcpy(GF(cam + 8), m, sizeof m);
        memcpy(GF(cam + 0x38), v, sizeof v);
    }
}

// ---- the models: each skeleton's world matrices (64 bytes a bone) at the last two ticks
typedef struct {
    uint64_t skel, world;
    uint32_t tick, frame, bones;  // the last tick it was seen in, the last image it was placed for
    bool moving, applied;
    float *prev, *curr, *saved;   // (one block, prev's: 3 x bones x 16)
    float *block;
} Skel;
#define SKELS 8192  // (a power of two; never more than 3/4 full)
static Skel skels[SKELS];
static int nskels;
static Skel *placed[SKELS];
static int nplaced;

static void models_restore(void) {
    for (int i = 0; i < nplaced; i++) {
        Skel *h = placed[i];
        if (h->applied) memcpy(GF(h->world), h->saved, h->bones * 64ull), h->applied = false;
    }
    nplaced = 0;
}
static void models_forget(void) {
    models_restore();
    for (int i = 0; i < SKELS; i++) free(skels[i].block);
    memset(skels, 0, sizeof skels);
    nskels = 0;
}
static Skel *skel_slot(uint64_t skel) {
    unsigned h = (unsigned)((skel >> 4) * 2654435761u) >> 19;
    for (;; h = (h + 1) & (SKELS - 1)) {
        if (skels[h].skel == skel) return &skels[h];
        if (!skels[h].skel) break;
    }
    if (nskels >= SKELS * 3 / 4) return NULL;  // (drawn at its tick's place)
    nskels++;
    skels[h].skel = skel;
    return &skels[h];
}

static uint64_t fn_pre_draw, fn_skeleton, fn_shape;

// alModelCafe +0x18 SimpleModelG3D: +0x08 nn::g3d::ModelObj, +0x38 -> the buffer it draws from; ModelObj +0x38 its
// SkeletonObj: +0x20 the world matrices, +0x50 how many bones
static void model_between(Cpu *c, uint64_t model) {
    uint64_t g3d = ptr_ok(model, 0x20) ? G64(model + 0x18) : 0;
    if (!ptr_ok(g3d, 0x48)) return;
    uint64_t obj = G64(g3d + 8), idx = G64(g3d + 0x38), skel = ptr_ok(obj, 0x40) ? G64(obj + 0x38) : 0;
    if (!ptr_ok(idx, 4) || !ptr_ok(skel, 0x58)) return;
    uint64_t world = G64(skel + 0x20);
    uint32_t bones = *(uint16_t *)(uintptr_t)(skel + 0x50), n = bones * 16;
    if (!bones || bones > 512 || !ptr_ok(world, bones * 64ull)) return;
    Skel *h = skel_slot(skel);
    if (!h || h->frame == frame_no) return;
    h->frame = frame_no;
    if (h->tick != tick_no) {  // the first time since the tick: what it was and what it is
        bool next = h->tick + 1 == tick_no && h->bones == bones && h->world == world;
        if (h->bones != bones) {
            free(h->block);
            h->block = malloc(3ull * n * 4), h->bones = h->block ? bones : 0;
            if (!h->block) { h->tick = 0; return; }
            h->prev = h->block, h->curr = h->block + n, h->saved = h->block + 2 * n;
        }
        float *t = h->prev;
        h->prev = h->curr, h->curr = t;
        memcpy(h->curr, GF(world), n * 4ull);
        h->world = world, h->tick = tick_no;
        h->moving = next && memcmp(h->prev, h->curr, n * 4ull) != 0;
        if (h->moving) {
            float d[3];
            sub3(d, h->curr + 12, h->prev + 12);
            if (!(dot3(d, d) <= FAR_SQ)) h->moving = false;
        }
    }
    if (!h->moving) return;
    float *dst = GF(world);
    if (alpha < 0.999f) {
        memcpy(h->saved, dst, n * 4ull);
        h->applied = true, placed[nplaced++] = h;
        for (uint32_t k = 0; k < n; k++) dst[k] = h->prev[k] + (h->curr[k] - h->prev[k]) * alpha;
    }
    c->x[0] = obj, c->x[1] = G32(idx), guest_call(c, fn_skeleton);
    c->x[0] = obj, c->x[1] = G32(idx), guest_call(c, fn_shape);
}

static const char *const drawer_names[] = {
    "_ZNK2al18ModelDrawerCubeMap4drawEv", "_ZNK2al19ModelDrawerDeferred4drawEv", "_ZNK2al28ModelDrawerDeferredFootPrint4drawEv",
    "_ZNK2al29ModelDrawerDeferredSilhouette4drawEv", "_ZNK2al22ModelDrawerDeferredSky4drawEv", "_ZNK2al20ModelDrawerDepthOnly4drawEv",
    "_ZNK2al22ModelDrawerDepthShadow4drawEv", "_ZNK2al18ModelDrawerForward4drawEv", "_ZNK2al21ModelDrawerInvincible4drawEv"};
#define DRAWERS 9
static GuestFn original_drawer[DRAWERS];
static void drawer(Cpu *c, int i) {
    uint64_t self = c->x[0];
    if (active && last_kit && ptr_ok(self, 0x30)) {
        int32_t n = (int32_t)G32(self + 0x24);
        uint64_t items = G64(self + 0x28);
        if (n > 0 && n <= 4096 && ptr_ok(items, 8ull * (uint32_t)n))
            for (int32_t m = 0; m < n; m++) model_between(c, G64(items + 8ull * (uint32_t)m));
        c->x[0] = self;
    }
    original_drawer[i](c);
}
#define D(i) static void drawer_##i(Cpu *c) { drawer(c, i); }
D(0) D(1) D(2) D(3) D(4) D(5) D(6) D(7) D(8)
static const HostFn drawer_hooks[DRAWERS] = {drawer_0, drawer_1, drawer_2, drawer_3, drawer_4, drawer_5, drawer_6, drawer_7, drawer_8};

// ---- the transitions' masks (the circle, crown and star a level opens and closes with): 2D windows drawn 3 times their
// size (the game over's 2 x 1) whose size the animation changes at each tick, by up to 7% of the picture's width at the
// end - steps, next to a camera that moves at every image (owner 2026-12-09). Each image gets the size in between; the
// other layouts stay at the ticks. nn::ui2d::Window::Calculate(window, ...), for every image: +0x48 scale, +0x50 size.
#define MASK_JUMP 250.0f  // changed by more than this in a tick: another animation began (theirs: up to ~150)
static struct { uint64_t pane; uint32_t tick; float prev[2], curr[2]; } masks[32];
static GuestFn original_window;
static void window_between(Cpu *c) {
    extern float ct_wide_shape(void);
    uint64_t self = c->x[0];
    // the red / blue frame of who moves the camera (ScreenEdgeGlowParts' BorderWindow, 1280 x 720): the picture's
    // height in a narrower one, its J1 / J2 tab at the corner - text_calculate (owner 2026-12-13)
    if (ptr_ok(self, 0xC8) && !strcmp((const char *)(uintptr_t)(self + 0xB0), "BorderWindow")) {
        float k = ct_wide_shape(), *size = GF(self + 0x50), h = size[1];
        if (k >= 1 || fabsf(h - 720) > 0.5f) { original_window(c); return; }
        size[1] = 720 / k;
        *(uint8_t *)(uintptr_t)(self + 0x58) |= 0x10;
        original_window(c);
        size[1] = h;
        return;
    }
    if (!active || !ptr_ok(self, 0x58)) { original_window(c); return; }
    float *scale = GF(self + 0x48), *size = GF(self + 0x50);
    if (!(scale[0] >= 2.5f && scale[1] >= 2.5f) && !(scale[0] == 2 && scale[1] == 1)) { original_window(c); return; }
    int i = 0, old = 0;
    for (; i < 32 && masks[i].pane != self; i++)
        if (masks[i].tick < masks[old].tick) old = i;
    if (i == 32) i = old, masks[i].pane = self, masks[i].tick = 0;
    if (masks[i].tick != tick_no) {  // the first image since the tick
        bool next = masks[i].tick && masks[i].tick + 1 == tick_no && fabsf(size[0] - masks[i].curr[0]) < MASK_JUMP &&
                    fabsf(size[1] - masks[i].curr[1]) < 2 * MASK_JUMP;
        for (int k = 0; k < 2; k++) masks[i].prev[k] = next ? masks[i].curr[k] : size[k], masks[i].curr[k] = size[k];
        masks[i].tick = tick_no;
    }
    float keep[2] = {size[0], size[1]};
    for (int k = 0; k < 2; k++) size[k] = masks[i].prev[k] + (masks[i].curr[k] - masks[i].prev[k]) * alpha;
    original_window(c);
    size[0] = keep[0], size[1] = keep[1];
}

// ---- the title's book: the layout SeasonSelect's pane "Book", parked at x 1080 - just out of a 16:9 picture - until the
// animation AppearBoot slides it to 0 in 12 ticks. In a wider picture it stood in plain sight, still, all through the
// logo: its place is moved out with the picture's edge, and it slides in from there, at every image (owner 2026-12-09).
// nn::ui2d::Pane::Calculate(pane, ...): +0x30 translation, +0x58 flags (0x10: its matrix to be made again), +0xB0 name.
static GuestFn original_pane;

// The other layouts that slide in or out go as far as a 16:9 picture's edges too (owner 2026-12-10):
//   - WipeOpening, from the title to the level book: its pane Curtain (the yellow with teeth, 1280 wide, hung from its
//     left edge) goes from x 680 to -640. In a wider picture it came in the middle and its right end was in sight, until
//     the renderer stretched it whole at the end. Its way and its width are the picture's now (narrower: its height);
//   - the level book closed (End): CourseBook's "Book" (its shadow; at y -18) and CourseBookCover's "BookCover", to -560;
//   - the title's books as another part is chosen: CourseBookParts' "Book", to 800 and back.
// Both ways at every image. A pane's size: +0x50; the pictures' have no animation, so they are set and stay.
static struct { uint64_t pane; uint32_t tick; float prev, curr; } slides[8];
static float slide_between(uint64_t self, float x) {
    int i = 0, old = 0;
    if (!active) return x;
    for (; i < 8 && slides[i].pane != self; i++)
        if (slides[i].tick < slides[old].tick) old = i;
    if (i == 8) i = old, slides[i].pane = self, slides[i].tick = 0;
    if (slides[i].tick != tick_no) {
        bool next = slides[i].tick && slides[i].tick + 1 == tick_no && fabsf(x - slides[i].curr) < 300;
        slides[i].prev = next ? slides[i].curr : x, slides[i].curr = x, slides[i].tick = tick_no;
    }
    return slides[i].prev + (slides[i].curr - slides[i].prev) * alpha;
}
// The HUD in a picture narrower than 16:9 (16:10): its layouts' space is taller than their 720, and what stood at the
// top and the bottom was left a strip away from them. It goes to the edges (owner 2026-12-10; in a wider picture it stays
// in the middle). How much a pane goes up (+) or down, told by its name and height: names are shared between layouts.
static float hud_shift(const char *name, float x, float y) {
    extern float ct_wide_shape(void);
    static const struct { const char *name; float from, to; } rows[] = {
        {"CountrerPlayer", 100, 999}, {"CounterCoin", 100, 999}, {"CounterItem", 100, 999}, {"CheckpointCounterItem", 100, 999},
        {"CounterTime", 100, 999}, {"CounterFloor", 100, 999}, {"GuideMenu", -999, -290},  // (a level: StageSceneLayout)
        {"Counter", 200, 999},                              // (CounterWarpCube)
        {"Timer", 100, 999},                                // (CounterBonus: from the middle, 100, to the top, 280)
        {"Window", -999, -460},                             // (the tutorials' panel: GuideMessage)
        {"GuideT00", 300, 999}, {"GuideT01", 300, 999},     // (the title's and the book's counters)
        {"Button", -999, -300},                             // (the book's corners: ButtonBack, ButtonPixelToad)
        {"2PShareInfo", 300, 999},                          // (one / two players, the title's and the book's: owner 2026-12-13)
    };
    if (name[0] != 'C' && name[0] != 'G' && name[0] != 'T' && name[0] != 'W' && name[0] != 'B' && name[0] != '2') return 0;
    for (unsigned i = 0; i < sizeof rows / sizeof *rows; i++) {
        if (strcmp(name, rows[i].name) || y < rows[i].from || y > rows[i].to) continue;
        if (name[0] == 'B' && x != 686 && (x != -640 || y == -360)) return 0;  // (-360: the part inside ButtonBack's)
        float k = ct_wide_shape(), d = k < 1 ? 360 / k - 360 : 1e-4f;  // (never 0: back in 16:9 the matrix is made again)
        if (name[0] == 'T') d *= fminf((y - 100) / 180, 1);
        return y > 0 ? d : -d;
    }
    return 0;
}
static bool slide_calculate(Cpu *c) {  // true: done
    extern float ct_wide_shape(void);
    uint64_t self = c->x[0];
    if (!ptr_ok(self, 0xC8)) return false;
    const char *name = (const char *)(uintptr_t)(self + 0xB0);
    float *at = GF(self + 0x30), up = hud_shift(name, at[0], at[1]);
    if (up != 0) {
        float y = at[1];
        at[1] = y + up;
        *(uint8_t *)(uintptr_t)(self + 0x58) |= 0x10;
        original_pane(c);
        at[1] = y;
        return true;
    }
    if (name[0] != 'B' && name[0] != 'C') return false;
    float k = ct_wide_shape(), wide = k > 1 ? k : 1;
    float x = at[0], keep = x;
    if (!strcmp(name, "Curtain")) x = slide_between(self, x) * wide;
    else if (x < 0 && (!strcmp(name, "BookCover") || (!strcmp(name, "Book") && fabsf(at[1] + 18) < 0.01f)))
        x = slide_between(self, x) * (1 + 640 * (wide - 1) / 560);
    else if (x > 0 && x != 204 && !strcmp(name, "Book")) x = slide_between(self, x) * (1 + 640 * (wide - 1) / 800);  // (204: WipeOpening's, still)
    else return false;
    *(uint8_t *)(uintptr_t)(self + 0x58) |= 0x10;
    at[0] = x;
    original_pane(c);
    at[0] = keep;
    return true;
}
static GuestFn original_picture;
static void picture_calculate(Cpu *c) {  // nn::ui2d::Picture::Calculate: the curtain's own pictures
    extern float ct_wide_shape(void);
    uint64_t self = c->x[0];
    if (!ptr_ok(self, 0xC8) || memcmp((void *)(uintptr_t)(self + 0xB0), "Pic", 3)) { original_picture(c); return; }
    const char *name = (const char *)(uintptr_t)(self + 0xB3);
    float *at = GF(self + 0x30), *size = GF(self + 0x50), k = ct_wide_shape(), wide = k > 1 ? k : 1, tall = k < 1 ? 1 / k : 1;
    if (!strcmp(name, "CurtainBase") || !strcmp(name, "CurtainBaseGold")) size[0] = 1280 * wide, size[1] = 720 * tall;
    else if (!strcmp(name, "Curtain") || !strcmp(name, "CurtainGold")) size[1] = 720 * tall;
    else if (!strcmp(name, "Perforations") && at[1] == 283) {  // (the dashed line under the counters: WipeOpening's at 648,
        float x = at[0];                                       // CourseSelect's in the middle - the renderer widens that one)
        if (x == 648) size[0] = 1296 * wide, at[0] = 648 * wide;
        at[1] = 283 + 360 * (tall - 1);
        *(uint8_t *)(uintptr_t)(self + 0x58) |= 0x10;
        original_picture(c);
        at[0] = x, at[1] = 283;
        return;
    }
    original_picture(c);
}
// The title's version ("Ver. 1.4.2": TitleLogo's TxtVer., a text box): as high as the counters beside it (hud_shift),
// and the copyright line (TxtNintendo) down to the bottom (owner 2026-12-10). The text boxes have two Calculates, the second for the fonts that scale.
static GuestFn original_text[2];
static void text_calculate(Cpu *c, int which) {
    extern float ct_wide_shape(void);
    uint64_t self = c->x[0];
    static _Thread_local bool moved;  // (the second runs the first)
    const char *name = ptr_ok(self, 0xC8) ? (const char *)(uintptr_t)(self + 0xB0) : "";
    // (Txt1P / Txt2P: the frame's J1 / J2 in its top right corner, at 342 - BorderWindow above)
    const bool version = !strcmp(name, "TxtVer.") ||
                         ((!strcmp(name, "Txt1P") || !strcmp(name, "Txt2P")) && fabsf(GF(self + 0x30)[1] - 342) < 0.5f);
    // (TxtNintendo: the staff roll has one too, in the middle)
    if (moved || (!version && (strcmp(name, "TxtNintendo") || GF(self + 0x30)[1] > -300))) { original_text[which](c); return; }
    float *at = GF(self + 0x30), y = at[1], k = ct_wide_shape();
    if (k < 1) at[1] = version ? y + (360 / k - 360) : y - (360 / k - 360);
    *(uint8_t *)(uintptr_t)(self + 0x58) |= 0x10;
    moved = true;
    original_text[which](c);
    moved = false;
    at[1] = y;
}
static void text_calculate_0(Cpu *c) { text_calculate(c, 0); }
static void text_calculate_1(Cpu *c) { text_calculate(c, 1); }
static void book_calculate(Cpu *c) {
    extern float ct_wide_shape(void);
    static struct { uint64_t pane; uint32_t tick; float prev, curr; } book;  // (pane: 0 until one is seen parked)
    uint64_t self = c->x[0];
    if (!ptr_ok(self, 0xC8) || memcmp((void *)(uintptr_t)(self + 0xB0), "Book", 5)) {
        if (!slide_calculate(c)) original_pane(c);
        return;
    }
    float *x = GF(self + 0x30), keep = *x, at = keep, k = ct_wide_shape();
    // (only this one is ever at 1080: other layouts have a "Book" too, WipeOpening's at 204. Let go of once it is in place)
    if (fabsf(keep - 1080) < 0.5f && book.pane != self) book.pane = self, book.tick = tick_no, book.prev = book.curr = keep;
    if (book.pane != self) { if (!slide_calculate(c)) original_pane(c); return; }
    if (active) {
        if (book.tick != tick_no) {
            bool next = book.tick + 1 == tick_no && fabsf(keep - book.curr) < 300;
            book.prev = next ? book.curr : keep, book.curr = keep, book.tick = tick_no;
        }
        at = book.prev + (book.curr - book.prev) * alpha;
    }
    if (k > 1 && at > 0) at *= 1 + 640 * (k - 1) / 1080;
    *(uint8_t *)(uintptr_t)(self + 0x58) |= 0x10;
    *x = at;
    original_pane(c);
    *x = keep;
    if (keep == 0 && at == 0) book.pane = 0;
}

// ---- the frame
static GuestFn original_frame, original_movement, original_controllers;
static uint64_t st_ns, st_frames, st_ticks, st_wait;

static void forget_all(void) { camera_restore(), models_forget(), memset(cams, 0, sizeof cams), last_scene = last_kit = 0; }

void ct_wide_frame(void);  // (ct_wide.c: the picture's shape changes between frames)
static void proc_frame(Cpu *c) {
    ct_wide_frame();
    int hz = ct_fps_hz();
    frame_no++;
    if (hz <= 60) {
        if (active) forget_all();
        active = false, tick = true, alpha = 1, last_ns = 0;
        original_frame(c);
        return;
    }
    // (the timer's own times, evenly apart, not when this thread woke up)
    uint64_t now = vi_vsync_time(vi_vsync_count());
    if (!active || !last_ns) due = TICK_NS;
    else if (now > last_ns) due += (double)(now - last_ns);
    last_ns = now, active = true;
    tick = due >= TICK_NS - 1000;
    if (tick) {
        due -= TICK_NS;
        if (due > TICK_NS) due = TICK_NS;  // (under 60 FPS the game slows down, as at 60)
        if (due < 0) due = 0;
        tick_no++;
    }
    alpha = due >= TICK_NS ? 1 : (float)(due / TICK_NS);
    original_frame(c);
    static int log = -1;
    if (log < 0) log = getenv("CTOAD_LOG_FPS") != NULL;
    if (!log) return;
    uint64_t t = plat_now_ns();
    st_frames++, st_ticks += tick;
    if (!st_ns) st_ns = t;
    if (t - st_ns >= 5000000000ull) {
        double s = (double)(t - st_ns) / 1e9;
        LOG("[fps] %.1f images, %.2f ticks a second (asked %d); %d models known; waits for the render thread %.2f ms an image\n",
            (double)st_frames / s, (double)st_ticks / s, hz, nskels, (double)st_wait / 1e6 / (double)st_frames);
        st_ns = t, st_frames = st_ticks = st_wait = 0;
    }
}

static void controllers(Cpu *c) { if (tick) original_controllers(c); }

// The scene drawn again for this image's camera. (The lights' index is one a tick: LightPrePass::calc moves it on.)
static void pre_draw(Cpu *c, uint64_t kit) {
    uint64_t gfx = G64(kit + 0x20), keeper = ptr_ok(gfx, 0x90) ? G64(gfx + 0x88) : 0;
    uint64_t lights = ptr_ok(keeper, 0x28) ? G64(keeper + 0x20) : 0;
    uint32_t idx = ptr_ok(lights, 0x8d8) ? G32(lights + 0x8d4) : 0;
    c->x[0] = kit;
    guest_call(c, fn_pre_draw);
    if (ptr_ok(lights, 0x8d8)) G32(lights + 0x8d4) = idx;
}

static void movement(Cpu *c) {
    if (!active) { original_movement(c); return; }
    uint64_t self = c->x[0];
    // (a model's matrices go in the buffer its last image was drawn from: the render thread is done with it first)
    uint64_t t0 = plat_now_ns();
    rq_drain();
    st_wait += plat_now_ns() - t0;
    camera_restore(), models_restore();
    // GameSystem +0x10 the sequence, +0x78 its scene: +0x80 alive, +0x90 its LiveActorKit
    uint64_t seq = ptr_ok(self, 0x18) ? G64(self + 0x10) : 0, scene = ptr_ok(seq, 0x80) ? G64(seq + 0x78) : 0;
    uint64_t kit = ptr_ok(scene, 0x98) && *(uint8_t *)(uintptr_t)(scene + 0x80) ? G64(scene + 0x90) : 0;
    if (!ptr_ok(kit, 0x30)) kit = 0;
    if (scene != last_scene) forget_all(), last_scene = scene;
    if (!tick && kit != last_kit) tick = true, tick_no++, due = 0, alpha = 1;  // (a new scene: its first tick before its first image)
    if (tick) {
        c->x[0] = self;
        original_movement(c);
        // (the tick may have left the scene)
        seq = G64(self + 0x10), scene = ptr_ok(seq, 0x80) ? G64(seq + 0x78) : 0;
        if (scene != last_scene) { forget_all(), last_scene = scene; return; }
        kit = ptr_ok(scene, 0x98) && *(uint8_t *)(uintptr_t)(scene + 0x80) ? G64(scene + 0x90) : 0;
        last_kit = kit = ptr_ok(kit, 0x30) ? kit : 0;
        if (!kit) return;
        camera_tick(kit);
        if (alpha >= 0.999f) return;
    } else if (!kit) return;
    camera_between(kit);
    pre_draw(c, kit);
}

void ct_fps_boot(void) {
    active = false, tick = true, last_ns = last_scene = last_kit = 0, nplaced = 0;
    memset(cams, 0, sizeof cams);
    memset(masks, 0, sizeof masks);
    models_forget();
    fn_pre_draw = loader_find_symbol("_ZN2al12LiveActorKit15preDrawGraphicsEv");
    fn_skeleton = loader_find_symbol("_ZN2nn3g3d8ModelObj17CalculateSkeletonEi");
    fn_shape = loader_find_symbol("_ZN2nn3g3d8ModelObj14CalculateShapeEi");
    uint64_t f = loader_find_symbol("_ZN2al15GameFrameworkNx10procFrame_Ev"), m = loader_find_symbol("_ZN10GameSystem8movementEv"),
             k = loader_find_symbol("_ZN4sead13ControllerMgr4calcEv"), d[DRAWERS];
    bool ok = fn_pre_draw && fn_skeleton && fn_shape && f && m && k && (original_frame = dispatch_lookup(f)) &&
              (original_movement = dispatch_lookup(m)) && (original_controllers = dispatch_lookup(k));
    for (int i = 0; i < DRAWERS; i++)
        ok = ok && (d[i] = loader_find_symbol(drawer_names[i])) && (original_drawer[i] = dispatch_lookup(d[i]));
    if (ok) {
        hle_override(f, proc_frame, "Captain Toad frame rate: a frame"), hle_override(m, movement, "Captain Toad frame rate: the game's tick");
        hle_override(k, controllers, "Captain Toad frame rate: the controllers once a tick");
        for (int i = 0; i < DRAWERS; i++) hle_override(d[i], drawer_hooks[i], "Captain Toad frame rate: models between ticks");
    }
    uint64_t w = loader_find_symbol("_ZN2nn4ui2d6Window9CalculateERNS0_8DrawInfoERNS0_4Pane16CalculateContextEb");
    if (ok && w && (original_window = dispatch_lookup(w)))
        hle_override(w, window_between, "Captain Toad frame rate: the transitions' masks between ticks");
    else LOG("[ct] frame rate: the transitions' masks stay at 60 a second\n");
    uint64_t pic = loader_find_symbol("_ZN2nn4ui2d7Picture9CalculateERNS0_8DrawInfoERNS0_4Pane16CalculateContextEb");
    if (pic && (original_picture = dispatch_lookup(pic))) hle_override(pic, picture_calculate, "Captain Toad picture shape: the curtain's pictures");
    uint64_t t0 = loader_find_symbol("_ZN2nn4ui2d7TextBox9CalculateERNS0_8DrawInfoERNS0_4Pane16CalculateContextEb");
    uint64_t t1 = loader_find_symbol("_ZN3eui21ScalableFontTextBoxEx9CalculateERN2nn4ui2d8DrawInfoERNS2_4Pane16CalculateContextEb");
    if (t0 && (original_text[0] = dispatch_lookup(t0))) hle_override(t0, text_calculate_0, "Captain Toad picture shape: the title's version and copyright");
    if (t1 && (original_text[1] = dispatch_lookup(t1))) hle_override(t1, text_calculate_1, "Captain Toad picture shape: the title's version and copyright");
    uint64_t b = loader_find_symbol("_ZN2nn4ui2d4Pane9CalculateERNS0_8DrawInfoERNS1_16CalculateContextEb");
    if (b && (original_pane = dispatch_lookup(b))) hle_override(b, book_calculate, "Captain Toad picture shape: the layouts that slide");
    hooks_ok = ok;
    LOG("[ct] hooks: frame rates above 60 %s\n", ok ? "on" : "off (a function is missing)");
}
