// The picture's shape (menu, Display > Aspect ratio; CTOAD_WIDE=<aspect / 16:9>[@frame] for tests). Wider than 16:9 the
// game shows more of its scene at the sides; narrower (16:10) it keeps the whole width and shows more above and below.
// The layouts keep their shape in the middle of it. The renderer allocates the screen's targets in the shape
// (nvn/output_scale.c, ct_wide_shape); here the game draws for it:
//
//   - its camera: sead::PerspectiveProjection::set (al::CameraPoseUpdater::update, every tick) gets the shape's aspect -
//     and, narrower, a taller field of view - so lights, shadows and what is culled follow;
//   - its layouts: al::initDrawInfo's projection, made once each, shows more than their 1280 x 720 (rescaled in place
//     when the shape changes), and the 2D effects' the same;
//   - what it places between the two. The game has two spaces of 1280 x 720. The screen's (al::calcScreenPos*, the
//     cursor, the touches): still the whole picture, whatever its shape, so the mouse, the gyro and what they hit need
//     nothing. The layouts' (al::calcLayoutPos*, calcTouchLayoutPos): now larger than 1280 x 720 - a position in it is
//     multiplied by the same factor (the number over a coin, the balloons, the cursor's own picture).
//
// The functions called directly are wrapped in the generated code (tools/gen.py ORIGINAL_WRAPPERS_BY_BUILD).
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../rt.h"
#include "../settings.h"

static bool ptr_ok(uint64_t p, uint64_t size) { return p >= GUEST_LO && p < GUEST_HI - size && !(p & 3); }
#define GF(a) ((float *)(uintptr_t)(a))

static _Atomic float want = 1.0f;  // (render thread) the shape the window and the setting ask for, / 16:9
static _Atomic float now = 1.0f;   // (game thread, between frames) the one in effect
void ct_wide_want(float k) { want = k >= 0.5f && k < 4.0f ? k : 1.0f; }
float ct_wide_shape(void) { return now; }
// the layouts' space over 1280 and over 720
static float lay_x(float k) { return k > 1 ? k : 1; }
static float lay_y(float k) { return k < 1 ? 1 / k : 1; }

// ---- the camera
// The game has two views, each with its projection: the picture's and the cursor's (al::calcWorldPosFromScreenPosSub,
// what it points at). The second, with no camera of its own, takes the first one's field of view as it is now
// (al::CameraPoseUpdater::exeDeactive): the taller one already. Made taller again, the cursor touched things further from
// the middle than it was drawn (16:10, owner 2026-12-10): so a field of view just given to another projection stays.
static struct { uint64_t of; float fovy; } taller[4];
static float taller_fovy(uint64_t of, float fovy, float k) {
    int at = -1;
    bool copied = false;
    for (int i = 0; i < 4; i++) {
        if (taller[i].of == of) at = i;
        else if (taller[i].of && fabsf(taller[i].fovy - fovy) < 1e-5f) copied = true;
    }
    if (copied) return fovy;
    if (at < 0) { static int next; at = next++ % 4; }
    taller[at].of = of;
    return taller[at].fovy = 2 * atanf(tanf(fovy / 2) / k);
}
void ct_wide_projection(Cpu *c, GuestFn original) {  // PerspectiveProjection::set(near, far, fovy, aspect)
    float k = now, *fovy = (float *)&c->v[2], *aspect = (float *)&c->v[3];
    if (k != 1 && fabsf(*aspect - 16.0f / 9) < 0.08f && *fovy > 0.01f && *fovy < 3.0f) {
        *aspect *= k;
        if (k < 1) *fovy = taller_fovy(c->x[0], *fovy, k);
    }
    original(c);
}

// ---- the layouts' projections (nn::ui2d::DrawInfo +0x10, 4x4: by rows, or by columns)
static struct { uint64_t di; float m[16], k; } infos[64];
static int ninfos;
static void info_scale(float *m, float x, float y) {
    bool rows = m[14] == -1;  // (a perspective one: -1 in the last row's third)
    for (int i = 0; i < 4; i++) m[rows ? i : 4 * i] *= x, m[rows ? 4 + i : 4 * i + 1] *= y;
}
void ct_wide_drawinfo(Cpu *c, GuestFn original) {  // al::initDrawInfo(info, resource, rect)
    uint64_t di = c->x[0], rect = c->x[2];
    float w = 0, h = 0;
    if (ptr_ok(rect, 16)) w = fabsf(GF(rect)[2] - GF(rect)[0]), h = fabsf(GF(rect)[3] - GF(rect)[1]);
    original(c);
    if (fabsf(w - 1280) > 1 || fabsf(h - 720) > 1 || !ptr_ok(di, 0x50)) return;
    float *m = GF(di + 0x10), k = now;
    if (k != 1) info_scale(m, 1 / lay_x(k), 1 / lay_y(k));
    int i = 0;
    while (i < ninfos && infos[i].di != di) i++;
    if (i == 64) memmove(infos, infos + 1, 63 * sizeof infos[0]), i = 63;
    if (i == ninfos) ninfos++;
    infos[i].di = di, infos[i].k = k;
    memcpy(infos[i].m, m, sizeof infos[i].m);
}

// Between frames (ct_fps.c): the shape asked for takes effect, so all of a frame agrees
void ct_wide_frame(void) {
    float k = want, old = now;
    if (k == old) return;
    LOG("[ct] picture shape %.3f -> %.3f (of 16:9)\n", old, k);
    for (int i = 0; i < ninfos; i++) {
        float *m = GF(infos[i].di + 0x10);
        if (memcmp(m, infos[i].m, sizeof infos[i].m)) { infos[i--] = infos[--ninfos]; continue; }  // (its scene gone)
        info_scale(m, lay_x(old) / lay_x(k), lay_y(old) / lay_y(k));
        memcpy(infos[i].m, m, sizeof infos[i].m), infos[i].k = k;
    }
    now = k;
}

// ---- the 2D effects' projections
static _Thread_local int effects_2d;
void ct_wide_effect_2d(Cpu *c, GuestFn original) { effects_2d++; original(c); effects_2d--; }  // drawEffect2D
void ct_wide_effect_draw(Cpu *c, GuestFn original) {  // EffectSystem::drawEffectWithRenderPath(projection, ...)
    float k = now;
    uint64_t p = c->x[1];
    if (!effects_2d || k == 1 || !ptr_ok(p, 64)) { original(c); return; }
    float keep[16], *m = GF(p);
    memcpy(keep, m, sizeof keep);
    for (int i = 0; i < 4; i++) m[i] /= lay_x(k), m[4 + i] /= lay_y(k);
    original(c);
    memcpy(m, keep, sizeof keep);
}
static GuestFn original_layout_effects, original_ortho;
static void layout_effects(Cpu *c) { effects_2d++; original_layout_effects(c); effects_2d--; }  // al::EffectLayoutDrawer::draw
static void ortho_matrix(Cpu *c) {  // sead::OrthoProjection::doUpdateMatrix(out)
    uint64_t out = c->x[1];
    original_ortho(c);
    float k = now;
    if (!effects_2d || k == 1 || !ptr_ok(out, 64)) return;
    for (int i = 0; i < 4; i++) GF(out)[i] /= lay_x(k), GF(out)[4 + i] /= lay_y(k);
}

// ---- positions in the layouts' space
static _Thread_local bool edge_icon;  // (in edge_control: positions stay in the screen's space)
static void to_layouts(uint64_t p) {
    float k = now;
    if (k != 1 && !edge_icon && ptr_ok(p, 8)) GF(p)[0] *= lay_x(k), GF(p)[1] *= lay_y(k);
}
void ct_wide_layout_pos(Cpu *c, GuestFn original) {  // al::calcLayoutPosFromWorldPos..., calcTouchLayoutPos (out, ...)
    uint64_t out = c->x[0];
    original(c);
    to_layouts(out);
}
// The cursor's picture (TouchEffect::tryShowEffect(its place on the screen, ...), captain_toad.c ct_touch_effect_show)
void ct_wide_cursor(Cpu *c, GuestFn original) {
    float k = now;
    uint64_t p = c->x[1];
    if (k == 1 || !ptr_ok(p, 8)) { original(c); return; }
    float keep[2] = {GF(p)[0], GF(p)[1]};
    GF(p)[0] = 640 + (keep[0] - 640) * lay_x(k), GF(p)[1] = 360 + (keep[1] - 360) * lay_y(k);
    original(c);
    GF(p)[0] = keep[0], GF(p)[1] = keep[1];
}

// ---- two players: the arrow to a player out of the picture, the name over each one (GuideFrameOut, PlayerIDIcon ::control)
// They find out who is out of the picture, and stop at its edges, with 1280 x 720 as the layouts' size: in a wider picture
// the arrow came with the player still in sight, and both stayed at the 16:9 edges. The screen's space is 1280 x 720 in
// any shape: they work in it, and the place they choose for their layout (its root pane's, +0x30; nn::ui2d::Pane) goes to
// the layouts' at the end. UNSET: they don't place it in every tick.
#define UNSET 1e9f
static GuestFn original_edge[2];
static void edge_control(Cpu *c, int which) {
    uint64_t keeper = ptr_ok(c->x[0], 0x140) ? c->x[0] + 8 : 0;
    float k = now;
    if (k == 1 || !keeper) { original_edge[which](c); return; }
    uint64_t self = c->x[0], lr = c->x[30];
    c->x[0] = keeper;
    guest_call(c, *(uint64_t *)(uintptr_t)(*(uint64_t *)(uintptr_t)keeper + 8));  // IUseLayout::getLayoutKeeper
    uint64_t lk = c->x[0], lay = ptr_ok(lk, 0x18) ? *(uint64_t *)(uintptr_t)(lk + 0x10) : 0;
    uint64_t root = ptr_ok(lay, 0x20) ? *(uint64_t *)(uintptr_t)(lay + 0x18) : 0;
    c->x[0] = self, c->x[30] = lr;
    if (!ptr_ok(root, 0x60)) { original_edge[which](c); return; }
    float *at = GF(root + 0x30), keep[2] = {at[0], at[1]};
    at[0] = UNSET;
    edge_icon = true;
    original_edge[which](c);
    edge_icon = false;
    if (at[0] == UNSET) at[0] = keep[0];
    else at[0] *= lay_x(k), at[1] *= lay_y(k);
}
static void guide_frame_out(Cpu *c) { edge_control(c, 0); }
static void player_id_icon(Cpu *c) { edge_control(c, 1); }

void ct_wide_boot(void) {
    ninfos = 0;
    memset(taller, 0, sizeof taller);
    static const char *const en[2] = {"_ZN13GuideFrameOut7controlEv", "_ZN12PlayerIDIcon7controlEv"};
    static const HostFn ef[2] = {guide_frame_out, player_id_icon};
    for (int i = 0; i < 2; i++) {
        uint64_t a = loader_find_symbol(en[i]);
        if (a && (original_edge[i] = dispatch_lookup(a))) hle_override(a, ef[i], "Captain Toad picture shape: the players' icons at its edges");
        else LOG("[ct] picture shape: %s not found\n", en[i]);
    }
    uint64_t e = loader_find_symbol("_ZNK2al18EffectLayoutDrawer4drawEv"), o = loader_find_symbol("_ZNK4sead15OrthoProjection14doUpdateMatrixEPNS_8Matrix44IfEE");
    if (e && o && (original_layout_effects = dispatch_lookup(e)) && (original_ortho = dispatch_lookup(o))) {
        hle_override(e, layout_effects, "Captain Toad picture shape: the layouts' effects");
        hle_override(o, ortho_matrix, "Captain Toad picture shape: their projection");
    } else LOG("[ct] picture shape: the layouts' effects not found\n");
}
