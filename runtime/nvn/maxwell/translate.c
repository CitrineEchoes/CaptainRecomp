// Maxwell (SM 5.x) shader binary -> Metal Shading Language, or Vulkan GLSL (key->glsl; contract in shader.h).
//
// The binary is an NVN header (0x30), the shader program header (SPH, 0x50; graphics stages), then
// instructions in groups of four 64-bit words (one scheduling word + three instructions).
// Registers are emitted as `uint` variables; float ops use as_type<> conversions. Shaders with
// branches become a `switch (pc)` state machine with explicit SSY/PBK/PCNT stacks.
//
// GLSL: the instruction body is generated in the MSL spelling and converted by glsl_rewrite() (a token-aware
// pass: as_type<T>() -> as_u/as_f overloads, float4 -> vec4, ulong -> uint64_t, char()/short() casts -> sx8/sx16,
// in.x / out.x stage I/O -> GLSL globals and built-ins), helpers with MSL names (saturate, fmin, clz, mulhi, ...)
// are defined in the GLSL prelude, and the structurally different constructs (texture lookups, global memory,
// half-float packing, subgroup shuffles, barriers, discard, declarations and entry point) are emitted per dialect.
// The MSL text is byte-identical to the MSL-only translator (tools/test_translate.c checks it).
#if defined(_WIN32)
#include <malloc.h>  // alloca
#endif
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "shader.h"

uint64_t maxwell_gmem_base, maxwell_gmem_size;
const uint8_t *maxwell_dbg_code;
uint32_t maxwell_dbg_pc;
int maxwell_dbg_reg;
const uint8_t *maxwell_dbg_vs;

#define RZ 255
#define LMEM_WORDS 256  // local memory per invocation (1 KB)
#define SMEM_WORDS 12288  // shared memory per work group (48 KB, the most a Maxwell kernel gets; GLSL only)
#define PT 7

typedef struct {
    char *buf;
    size_t len, cap;
} Str;

static void comp_main(Str *s, uint32_t omap);  // (the HDR composite's main: below)

static void sp(Str *s, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (s->len + n + 1 > s->cap) {
        s->cap = (s->len + n + 1) * 2;
        s->buf = realloc(s->buf, s->cap);
    }
    vsnprintf(s->buf + s->len, n + 1, fmt, ap2);
    va_end(ap2);
    s->len += n;
}

typedef struct {
    const uint8_t *code;   // first instruction group
    size_t ninsts;         // number of 8-byte words to scan
    int stage;
    const ShaderKey *key;
    ShaderInfo *info;
    Str body;
    uint8_t reg_used[256];
    uint8_t pred_used[8];
    uint32_t in_attr_mask, out_attr_mask;
    uint32_t vs_in_comp[32];
    bool uses_branches, uses_cc, uses_local, uses_shared, uses_vid, uses_iid, uses_frag_coord, uses_front_facing, uses_lane;
    bool uses_point_coord;
    bool uses_vote, uses_indexed_ipa, uses_workgroup_barrier;
    bool uses_rscale;  // resolution-scale table (fragment/compute only)
    uint32_t flat_mask;           // fragment inputs using constant (flat) interpolation
    uint32_t noperspective_mask;  // fragment inputs using pass (linear) interpolation
    uint32_t omap_target, omap_depth;
    int tex_slot[8192];           // texture index -> Metal slot + 1
    bool tex_weak[64];            // slot type only guessed (from a size query): the next sample decides
    bool fail;
    bool branchy;  // program uses the pc state machine
    int ipa_mode;  // interpolation mode of the IPA being translated (-1 for plain loads)
    int ipa_mul;   // its multiplier register (mode 1: the result is the "pass" value attr/w times this register)
    // GLSL (fields kept last: the MSL path's layout, including its out-of-range reg_used writes, is unchanged)
    bool bloom_prefilter;
    bool soft_shadow;   // (key->soft_shadow: 2D (array) shadow compares through softShadow)
    uint8_t shadow_sharp;  // (key->shadow_sharp: Shadow quality High / Ultra's light pass - cbuf_ref, sharpShadow)
    bool wipe_mask;     // (key->wipe_mask with the alpha test: 2D reads through wipeSample)
    bool glow_chain;    // (key->glow_chain: the glow chain drawn larger - its 2D reads through glowTap, #102)
    bool bloom_smooth;  // (the HDR composite, key->glow_comp: its 2D inputs read through bloomUp, steered per input)
    bool comp_hdr;      // (the same composite: its body a function, comp_, run by an HDR / grading main - see comp_main)
    bool far_smooth;    // (the distant-view panorama: RGBM texels decoded before a B-spline enlargement, farSample)
    bool hud_smooth;    // (a layout's draw, key->hud_filter: enlarged textures through hudSample)
    bool glsl;               // emit Vulkan GLSL: dialect-specific constructs here, the rest via glsl_rewrite()
    bool uses_gmem_store;    // STG present: the gmem buffer is not readonly
    uint32_t cbuf_need[18];  // highest constant vec4 index + 1 per cbuf (array size of the GLSL block)
    const uint16_t *blk;     // GLSL: flow-control number of each instruction's block (see blk()); NULL: byte offsets
    size_t nblk;
    const uint8_t *label;    // per instruction: a branch target (block start), during the translation loop
    bool ordered;            // GLSL, many blocks: `if (pc == n)` blocks in code order instead of the switch (see there)
    uint32_t nblocks;        // (ordered) the number of blocks
    const uint32_t *pop_to;  // GLSL, static stacks (resolve_stacks): each SYNC / BRK / CONT's one target; NULL: the stacks
    const struct BrxTab *brx_tab;  // GLSL: the bounded BRX whose targets the compiler constants give (brx_table)
    int nbrx;
} Ctx;

static uint64_t bits(uint64_t w, int lo, int n) { return (w >> lo) & ((n == 64) ? ~0ull : ((1ull << n) - 1)); }
static int64_t sbits(uint64_t w, int lo, int n) {
    int64_t v = (int64_t)bits(w, lo, n);
    return (v & (1ll << (n - 1))) ? v - (1ll << n) : v;
}

static void fail(Ctx *c, const char *fmt, ...) {
    if (c->fail) return;
    c->fail = true;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->info->error, sizeof c->info->error, fmt, ap);
    va_end(ap);
}

// Branch targets may point at a scheduling word; execution continues at the next instruction.
static uint32_t norm_target(int64_t t) {
    if (t >= 0 && ((t / 8) % 4) == 0) t += 8;
    return (uint32_t)t;
}

// The value the pc state machine uses for the block starting at byte offset pc (case labels, branches, SSY/PBK/PCNT
// entries). GLSL: labels numbered 0, 1, 2, ... in code order, a dense switch instead of a sparse one (case 8u ...
// case 9224u). Byte offsets stay for MSL and for programs with BRX (computed targets). Not a label: a value no case
// matches (the default exits).
static uint32_t blk(Ctx *c, uint32_t pc) {
    if (!c->blk) return pc;
    return pc / 8 < c->nblk && c->blk[pc / 8] != 0xFFFF ? c->blk[pc / 8] : 0xFFFFFFFFu;
}

// ------------------------------------------------------------------ operands
static const char *reg(Ctx *c, int r, char *buf) {
    if (r == RZ) return "0u";
    c->reg_used[r] = 1;
    sprintf(buf, "r%d", r);
    return buf;
}

#define R(r) reg(c, (r), alloca(16))
#define F(expr) fmt_f(alloca(512), (expr))
static char *fmt_f(char *b, const char *e) { sprintf(b, "as_type<float>(%s)", e); return b; }

static const char *pred(Ctx *c, int p, bool neg, char *buf) {
    if (p == PT) return neg ? "false" : "true";
    c->pred_used[p] = 1;
    sprintf(buf, "%sp%d", neg ? "!" : "", p);
    return buf;
}
#define P(p, n) pred(c, (p), (n), alloca(16))

static const char *cbuf_ref(Ctx *c, int idx, int64_t off, const char *dyn, char *buf) {
    c->info->cbuf_mask |= 1u << idx;
    if (off + 16 > (int64_t)c->info->cbuf_size[idx]) c->info->cbuf_size[idx] = (uint32_t)((off + 16 + 255) & ~255);
    if (dyn) c->info->cbuf_dynamic |= 1u << idx;
    if (!dyn && idx < 18 && off >= 0 && (uint32_t)(off >> 4) + 1 > c->cbuf_need[idx]) c->cbuf_need[idx] = (uint32_t)(off >> 4) + 1;
    if (dyn) sprintf(buf, "cbr(cb%d, (%s) + %lldu)", idx, dyn, (long long)off);
    // Captain Toad's light pass with Shadow quality High / Ultra (key->shadow_sharp; its 18 programs with a shadow-map
    // compare, owner 2026-12-14): the point looked up is moved along the surface's normal by c13[0x110] - the
    // G-buffer's normal, with the textures' bumps, so the shadow's edge wavered with the ground's relief - and four
    // compares around it, c12[0x1c] apart in a square, are averaged - which repeated the map's texel steps. Both are
    // zero here: the shadow map is drawn with a depth bias instead of the offset (exec.c), and each compare is a disc
    // (sharpShadow).
    else if (c->shadow_sharp && ((idx == 13 && off == 0x110) || (idx == 12 && off == 0x1c)))
        sprintf(buf, "0u");
    else sprintf(buf, "cb%d[%lld][%lld]", idx, (long long)(off >> 4), (long long)((off >> 2) & 3));
    return buf;
}

// Operand B in its register / constant buffer / immediate forms, selected by the opcode class.
typedef enum { B_REG, B_CBUF, B_IMM } BForm;

static BForm b_form(uint64_t w) {
    uint64_t top = w >> 60;
    if (top == 0x5) return B_REG;
    if (top == 0x4) return B_CBUF;
    return B_IMM;
}

static const char *operand_b(Ctx *c, uint64_t w, bool float_imm, char *buf) {
    switch (b_form(w)) {
    case B_REG: return reg(c, (int)bits(w, 20, 8), buf);
    case B_CBUF: return cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, buf);
    default: {
        uint32_t v = (uint32_t)bits(w, 20, 19) | ((uint32_t)bits(w, 56, 1) << 19);
        if (float_imm) v <<= 12;
        else if (v & 0x80000u) v |= 0xFFF00000u;  // sign-extend 20 bits
        sprintf(buf, "0x%08xu", v);
        return buf;
    }
    }
}
#define B(fi) operand_b(c, w, (fi), alloca(128))

// The "C" operand of three-source ops: REG_39, or the cbuf/reg swap form (0x51/0x53/... classes).
static const char *operand_c_for_ffma(Ctx *c, uint64_t w, char *buf, const char **b_out, char *bbuf) {
    uint64_t op8 = w >> 56;
    if ((op8 & 0xF8) == 0x50 && (op8 & 7) != 0) {  // e.g. 0x51: B = REG_39, C = cbuf
        *b_out = reg(c, (int)bits(w, 39, 8), bbuf);
        return cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, buf);
    }
    *b_out = operand_b(c, w, true, bbuf);
    return reg(c, (int)bits(w, 39, 8), buf);
}

static void set_reg(Ctx *c, int r, const char *expr) {
    if (r == RZ) return;
    c->reg_used[r] = 1;
    sp(&c->body, "    r%d = %s;\n", r, expr);
}

static const char *fneg_abs(const char *e, bool neg, bool abs_, char *buf) {
    if (abs_ && neg) sprintf(buf, "(-abs(%s))", e);
    else if (abs_) sprintf(buf, "abs(%s)", e);
    else if (neg) sprintf(buf, "(-%s)", e);
    else return e;
    return buf;
}
#define NA(e, n, a) fneg_abs((e), (n), (a), alloca(600))

static const char *fresult(const char *e, bool sat, char *buf) {
    if (sat) sprintf(buf, "as_type<uint>(saturate(%s))", e);
    else sprintf(buf, "as_type<uint>(%s)", e);
    return buf;
}
#define FRES(e, sat) fresult((e), (sat), alloca(700))

static const char *cmp_op(int op) {
    static const char *const ops[] = {"false", "<", "==", "<=", ">", "!=", ">=", "num", "nan",
                                      "<", "==", "<=", ">", "!=", ">=", "true"};
    return ops[op & 15];
}

// float comparison including unordered variants
static void fcmp_expr(char *out, int op, const char *a, const char *b) {
    switch (op) {
    case 0: strcpy(out, "false"); break;
    case 15: strcpy(out, "true"); break;
    case 7: sprintf(out, "(!isnan(%s) && !isnan(%s))", a, b); break;
    case 8: sprintf(out, "(isnan(%s) || isnan(%s))", a, b); break;
    default:
        if (op < 7) sprintf(out, "(%s %s %s)", a, cmp_op(op), b);
        else sprintf(out, "((%s %s %s) || isnan(%s) || isnan(%s))", a, cmp_op(op), b, a, b);
    }
}

static const char *bool_op(int op) { return op == 0 ? "&&" : op == 1 ? "||" : "!="; }

static void icmp_expr(char *out, int op, const char *a, const char *b, bool is_signed) {
    static const char *const ops[] = {"false", "<", "==", "<=", ">", "!=", ">=", "true"};
    if (op == 0) strcpy(out, "false");
    else if (op == 7) strcpy(out, "true");
    else if (is_signed) sprintf(out, "(int(%s) %s int(%s))", a, ops[op], b);
    else sprintf(out, "(%s %s %s)", a, ops[op], b);
}

// ------------------------------------------------------------------ attributes
// Maxwell attribute space: 0x70 position, 0x80 + 16*i generic attribute i, 0x2F8 instance id,
// 0x2FC vertex id, 0x3FC front facing, 0x6C point size.
static void attr_load(Ctx *c, int dst, uint32_t addr, const char *idx) {
    char e[256];
    if (idx) { fail(c, "indexed attribute load"); return; }
    if (c->stage == STAGE_VERTEX) {
        if (addr >= 0x80 && addr < 0x280) {
            int a = (addr - 0x80) >> 4, comp = (addr >> 2) & 3;
            c->in_attr_mask |= 1u << a;
            c->vs_in_comp[a] |= 1u << comp;
            int kind = c->key ? c->key->attr_kind[a] : 0;
            if (c->glsl) sprintf(e, "vattr(in.a%d[%d], %du)", a, comp, a);  // (the kind at run time: GLSL contract)
            else if (kind == 3 || kind == 4) sprintf(e, "as_type<uint>(float(in.a%d[%d]))", a, comp);  // 32-bit int to float
            else sprintf(e, "as_type<uint>(in.a%d[%d])", a, comp);
            {   // CTOAD_VS_ATTR_HACK=<program hex>:<attribute>:<max> (debug): that attribute's value capped (0: zero)
                static long long hack_prog = -1;
                static int hack_attr, hack_max;
                if (hack_prog < 0) {
                    const char *h = getenv("CTOAD_VS_ATTR_HACK");
                    hack_prog = 0;
                    if (h) sscanf(h, "%llx:%d:%d", &hack_prog, &hack_attr, &hack_max);
                }
                if (hack_prog && (uintptr_t)(c->code - 0x80) == (uintptr_t)hack_prog && a == hack_attr) {
                    char inner[256];
                    strcpy(inner, e);
                    if (hack_max) sprintf(e, "min(%s, %du)", inner, hack_max);
                    else strcpy(e, "0u");
                }
            }
        } else if (addr == 0x2F8) { c->uses_iid = true; strcpy(e, "iid"); }
        else if (addr == 0x2FC) { c->uses_vid = true; strcpy(e, "vid"); }
        else { sprintf(e, "0u /* attr %#x */", addr); }
    } else if (c->stage == STAGE_FRAGMENT) {
        if (addr >= 0x70 && addr < 0x80) {
            c->uses_frag_coord = true;
            int comp = (addr >> 2) & 3;
            if (comp == 0 && c->key && c->key->flip_x) {  // mirror mode's composite: x mirrored (rscale[65].x = width)
                c->uses_rscale = true;
                strcpy(e, "as_type<uint>(rscale[65][0] - (in.pos[0] - rscale[0][2]) / rscale[0][0])");
            } else if (comp < 2) {  // guest pixel units: the render target may be allocated larger
                c->uses_rscale = true;
                sprintf(e, "as_type<uint>((in.pos[%d] - rscale[0][%d]) / rscale[0][%d])", comp, comp + 2, comp);
            } else {
                sprintf(e, "as_type<uint>(in.pos[%d])", comp);
            }
        } else if (addr >= 0x80 && addr < 0x280) {
            int a = (addr - 0x80) >> 4, comp = (addr >> 2) & 3;
            // (MSL: a mask of 0 means unknown. GLSL: the renderer always passes the vertex shader's outputs, and
            // Vulkan requires every fragment input to be a vertex output, so 0 means none.)
            if (c->key && (c->key->vs_out_mask || c->key->glsl) && !(c->key->vs_out_mask & (1u << a))) {
                strcpy(e, comp == 3 ? "0x3f800000u" : "0u");  // not provided by the vertex shader
            } else {
                c->in_attr_mask |= 1u << a;
                // IPA "pass" yields attr/w (the shader multiplies by w itself); Metal gives attr. "multiply" is the
                // pass value times a register - usually w (from the pass of position w: Metal's attr again), but a
                // shader may pass its own (the Mysterious Woods mist: 1/(v4.w * pos.w), a projective screen lookup)
                // (a screen-linear input - noperspective_mask, from the SPH - is attr itself in both modes)
                const char *pw = (c->noperspective_mask & (1u << a)) ? "" : " * in.pos.w";
                if (c->ipa_mode == 0) sprintf(e, "as_type<uint>(in.v%d[%d]%s)", a, comp, pw);
                else if (c->ipa_mode == 1 && c->ipa_mul != RZ) {
                    char mb[16];
                    sprintf(e, "as_type<uint>(in.v%d[%d]%s * as_type<float>(%s))", a, comp, pw, reg(c, c->ipa_mul, mb));
                } else sprintf(e, "as_type<uint>(in.v%d[%d])", a, comp);
            }
        } else if (addr == 0x3FC) { c->uses_front_facing = true; strcpy(e, "(front_facing ? 0xFFFFFFFFu : 0u)"); }
        else if (addr == 0x2E0 || addr == 0x2E4) {  // (GLSL: point_coord becomes gl_PointCoord; MSL: the input struct's field)
            c->uses_point_coord = true;
            sprintf(e, c->glsl ? "as_type<uint>(point_coord[%d])" : "as_type<uint>(in.point_coord[%d])", (addr >> 2) & 1);
        }
        else { sprintf(e, "0u /* attr %#x */", addr); }
    } else {
        sprintf(e, "0u /* attr %#x */", addr);
    }
    set_reg(c, dst, e);
}

static void attr_store(Ctx *c, int src, uint32_t addr) {
    char b[16];
    const char *v = reg(c, src, b);
    if (c->glsl && c->stage != STAGE_VERTEX) {  // no vertex outputs in this stage (MSL: undeclared `out`)
        if (addr >= 0x80 && addr < 0x280) c->out_attr_mask |= 1u << ((addr - 0x80) >> 4);
        if (addr == 0x6C) c->info->writes_point_size = true;
        sp(&c->body, "    /* store attr %#x */\n", addr);
        return;
    }
    if (addr >= 0x70 && addr < 0x80) {
        sp(&c->body, "    out.pos[%d] = as_type<float>(%s);\n", (addr >> 2) & 3, v);
    } else if (addr >= 0x80 && addr < 0x280) {
        int a = (addr - 0x80) >> 4;
        c->out_attr_mask |= 1u << a;
        sp(&c->body, "    out.v%d[%d] = as_type<float>(%s);\n", a, (addr >> 2) & 3, v);
    } else if (addr == 0x6C) {
        c->info->writes_point_size = true;
        sp(&c->body, "    out.psize = as_type<float>(%s);\n", v);
    } else {
        sp(&c->body, "    /* store attr %#x */\n", addr);
    }
}


// ------------------------------------------------------------------ half precision (SM53)
// Swizzle: 0 H1_H0 (both halves), 1 F32 (one f32 used for both lanes), 2 H0_H0, 3 H1_H1.
// Merge: 0 H1_H0 (pack both), 1 F32 (lane 0 as f32), 2 MRG_H0 (replace low half), 3 MRG_H1 (replace high half).
static const char *hsrc(Ctx *c, const char *v, int swz, bool neg, bool abs_, char *buf) {
    (void)c;
    char t[300];
    sprintf(t, "hx(%s, %du)", v, swz);
    if (abs_ && neg) sprintf(buf, "(-abs(%s))", t);
    else if (abs_) sprintf(buf, "abs(%s)", t);
    else if (neg) sprintf(buf, "(-%s)", t);
    else strcpy(buf, t);
    return buf;
}
#define HS(v, sw, n, ab) hsrc(c, (v), (sw), (n), (ab), alloca(400))

static void hstore(Ctx *c, int d, const char *expr, int merge, bool sat) {
    char t[2048], e[1700];
    if (sat) sprintf(e, "saturate(%s)", expr); else strcpy(e, expr);
    if (d == RZ) return;
    c->reg_used[d] = 1;
    sprintf(t, "hpack(%s, %du, r%d)", e, merge, d);
    set_reg(c, d, t);
}

// immediate halves: 9 bits of each half's top (the low 6 mantissa bits are zero) plus separate signs
static uint32_t himm(uint64_t w) {
    uint32_t lo = ((uint32_t)bits(w, 20, 9) << 6) | ((uint32_t)bits(w, 29, 1) << 15);
    uint32_t hi = ((uint32_t)bits(w, 30, 9) << 6) | ((uint32_t)bits(w, 56, 1) << 15);
    return lo | (hi << 16);
}

static bool emit_half(Ctx *c, uint64_t w) {
    int d = (int)bits(w, 0, 8), a = (int)bits(w, 8, 8);
    char t[1800], ib[32], cb[256];
    uint16_t op = (uint16_t)(w >> 48);
    // ---- HADD2 / HMUL2 (reg 5d10/5d08, cbuf 7a8x/788x, imm 7a0x/780x, 32I 2c/2a)
    int kind = -1;  // 0 add, 1 mul
    int form = -1;  // 0 reg, 1 cbuf, 2 imm, 3 32i
    if ((op & 0xfff8) == 0x5d10) { kind = 0; form = 0; }
    else if ((op & 0xfff8) == 0x5d08) { kind = 1; form = 0; }
    else if ((op & 0xfe80) == 0x7a80) { kind = 0; form = 1; }
    else if ((op & 0xfe80) == 0x7a00) { kind = 0; form = 2; }
    else if ((op & 0xfe80) == 0x7880) { kind = 1; form = 1; }
    else if ((op & 0xfe80) == 0x7800) { kind = 1; form = 2; }
    else if ((op & 0xfe00) == 0x2c00) { kind = 0; form = 3; }
    else if ((op & 0xfe00) == 0x2a00) { kind = 1; form = 3; }
    if (kind >= 0) {
        int merge, swa, swb = 0;
        bool sat, nega, absa = false, negb = false, absb = false;
        const char *bv;
        if (form == 3) {
            merge = 0; sat = bits(w, 52, 1); swa = (int)bits(w, 53, 2); nega = kind == 0 ? bits(w, 56, 1) : false;
            sprintf(ib, "0x%08xu", (uint32_t)bits(w, 20, 32)); bv = ib;
        } else {
            // field layout per Ryujinx's InstDecoders (InstHadd2*/InstHmul2*)
            merge = (int)bits(w, 49, 2); swa = (int)bits(w, 47, 2); nega = bits(w, 43, 1); absa = bits(w, 44, 1);
            if (form == 0) {
                sat = bits(w, 32, 1); absb = bits(w, 30, 1); swb = (int)bits(w, 28, 2);
                if (kind == 0) negb = bits(w, 31, 1);
                else { nega = bits(w, 31, 1); negb = false; }  // HMUL2 reg: the negate bit is A's at 31
                bv = R((int)bits(w, 20, 8));
            } else if (form == 1) {
                sat = bits(w, 52, 1); negb = kind == 0 ? bits(w, 56, 1) : false; absb = bits(w, 54, 1); swb = 1;
                bv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb);
            } else {
                sat = bits(w, 52, 1); swb = 0;
                sprintf(ib, "0x%08xu", himm(w)); bv = ib;
            }
        }
        sprintf(t, kind == 0 ? "(%s + %s)" : "(%s * %s)", HS(R(a), swa, nega, absa), HS(bv, swb, negb, absb));
        hstore(c, d, t, merge, sat);
        return true;
    }
    // ---- HFMA2 (reg 5d00, cr 70xx|0x80, rc 60xx|0x80, imm 70xx, 32I 28)
    form = -1;
    if ((op & 0xfff8) == 0x5d00) form = 0;
    else if ((op & 0xf880) == 0x7080) form = 1;  // b = cbuf, c = reg
    else if ((op & 0xf880) == 0x6080) form = 2;  // b = reg, c = cbuf
    else if ((op & 0xf880) == 0x7000) form = 3;  // b = imm, c = reg
    else if ((op & 0xfe00) == 0x2800) form = 4;  // 32I: c = d
    if (form >= 0) {
        int merge, swa = (int)bits(w, 47, 2), swb = 0, swc = 0;
        bool sat, negb, negc;
        const char *bv, *cv;
        char cb2[256];
        switch (form) {  // field layout per Ryujinx's InstDecoders (InstHfma2*); NegA is applied to B (same product)
        case 0:
            merge = (int)bits(w, 49, 2); sat = bits(w, 32, 1); negb = bits(w, 31, 1); negc = bits(w, 30, 1);
            swb = (int)bits(w, 28, 2); swc = (int)bits(w, 35, 2);
            bv = R((int)bits(w, 20, 8)); cv = R((int)bits(w, 39, 8));
            break;
        case 1:  // b = cbuf, c = reg
            merge = (int)bits(w, 49, 2); sat = bits(w, 52, 1); negb = bits(w, 56, 1); negc = bits(w, 51, 1);
            swb = 1; swc = (int)bits(w, 53, 2);
            bv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb); cv = R((int)bits(w, 39, 8));
            break;
        case 2:  // b = reg (field at 39), c = cbuf
            merge = (int)bits(w, 49, 2); sat = bits(w, 52, 1); negb = bits(w, 56, 1); negc = bits(w, 51, 1);
            swb = (int)bits(w, 53, 2); swc = 1;
            bv = R((int)bits(w, 39, 8)); cv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb2);
            break;
        case 3:  // b = imm, c = reg
            merge = (int)bits(w, 49, 2); sat = bits(w, 52, 1); negb = false; negc = bits(w, 51, 1);
            swb = 0; swc = (int)bits(w, 53, 2);
            sprintf(ib, "0x%08xu", himm(w)); bv = ib; cv = R((int)bits(w, 39, 8));
            break;
        default:  // 32I: c = d
            merge = 0; sat = false; negb = false; negc = bits(w, 51, 1);
            swa = (int)bits(w, 47, 2); swb = 0; swc = 0;
            sprintf(ib, "0x%08xu", (uint32_t)bits(w, 20, 32)); bv = ib; cv = R(d);
            break;
        }
        sprintf(t, "fma(%s, %s, %s)", HS(R(a), swa, false, false), HS(bv, swb, negb, false), HS(cv, swc, negc, false));
        hstore(c, d, t, merge, sat);
        return true;
    }
    // ---- HSETP2 / HSET2 (reg forms)
    if ((op & 0xfff8) == 0x5d20 || (op & 0xfff8) == 0x5d18) {
        bool setp = (op & 0xfff8) == 0x5d20;
        const char *x = HS(R(a), (int)bits(w, 47, 2), bits(w, 43, 1), bits(w, 44, 1));
        const char *y = HS(R((int)bits(w, 20, 8)), (int)bits(w, 28, 2), bits(w, 31, 1), bits(w, 30, 1));
        int cop = (int)bits(w, 35, 4), bop = (int)bits(w, 45, 2);
        const char *pp = P((int)bits(w, 39, 3), bits(w, 42, 1));
        char lx[512], ly[512];
        sp(&c->body, "    { float2 hx_ = %s, hy_ = %s; bool pp = %s;\n", x, y, pp);
        fcmp_expr(lx, cop, "hx_.x", "hy_.x");
        fcmp_expr(ly, cop, "hx_.y", "hy_.y");
        sp(&c->body, "      bool l = %s, h = %s;\n", lx, ly);
        if (setp) {
            int pa = (int)bits(w, 3, 3), pb = (int)bits(w, 0, 3);
            bool hand = bits(w, 49, 1);
            if (hand) sp(&c->body, "      l = l && h; h = !l;\n");
            if (pa != PT) { c->pred_used[pa] = 1; sp(&c->body, "      p%d = l %s pp;\n", pa, bool_op(bop)); }
            if (pb != PT) { c->pred_used[pb] = 1; sp(&c->body, "      p%d = h %s pp;\n", pb, bool_op(bop)); }
        } else {
            bool bf = bits(w, 49, 1);
            if (d != RZ) {
                c->reg_used[d] = 1;
                sp(&c->body, "      l = l %s pp; h = h %s pp;\n", bool_op(bop), bool_op(bop));
                sp(&c->body, bf ? "      r%d = (l ? 0x3c00u : 0u) | (h ? 0x3c000000u : 0u);\n"
                                : "      r%d = (l ? 0xFFFFu : 0u) | (h ? 0xFFFF0000u : 0u);\n", d);
            }
        }
        sp(&c->body, "    }\n");
        return true;
    }
    return false;
}

// ------------------------------------------------------------------ textures
static int tex_slot(Ctx *c, uint32_t index, int type, bool shadow, bool array) {
    if (index >= 8192) return 0;
    if (c->tex_slot[index]) {
        int s = c->tex_slot[index] - 1;
        if (type >= 0 && c->tex_weak[s]) {
            ShaderTexture *t = &c->info->tex[s];
            t->type = (uint8_t)type;
            t->shadow = shadow;
            t->is_array = array;
            c->tex_weak[s] = false;
        } else if (c->glsl && type >= 0 && (c->info->tex[s].type != type || c->info->tex[s].shadow != shadow)) {
            fail(c, "texture %u used as two types", index);  // one GLSL sampler type per binding
        }
        return s;
    }
    bool weak = type < 0;
    if (weak) type = TEXTYPE_2D;
    int s = c->info->ntex++;
    if (s >= 31) { fail(c, "too many textures"); return 0; }
    c->tex_slot[index] = s + 1;
    c->tex_weak[s] = weak;
    ShaderTexture *t = &c->info->tex[s];
    t->handle_offset = index * 4;
    t->type = (uint8_t)type;
    t->shadow = shadow;
    t->is_array = array;
    return s;
}

static const char *tex_type_name(int t) {
    switch (t) {
    case TEXTYPE_1D: return "1d";
    case TEXTYPE_3D: return "3d";
    case TEXTYPE_CUBE: return "cube";
    case TEXTYPE_2D_ARRAY: return "2d_array";
    case TEXTYPE_CUBE_ARRAY: return "cube_array";
    case TEXTYPE_1D_ARRAY: return "1d_array";
    default: return "2d";
    }
}

static void emit_surface(Ctx *c, uint64_t w, int access) {
    int index = (int)bits(w, 36, 13);
    int dim = (int)bits(w, 33, 3);
    int mode = access == SHADER_IMAGE_ATOMIC ? (int)bits(w, 51, 3)
             : (int)bits(w, 20, access == SHADER_IMAGE_WRITE ? 4 : 3);
    int expected = access == SHADER_IMAGE_READ ? 4 : access == SHADER_IMAGE_WRITE ? 15 : 1;
    int type = dim == 0 ? TEXTYPE_1D : dim == 3 ? TEXTYPE_2D : dim == 5 ? TEXTYPE_3D : -1;
    if (index < 72 || index >= 88 || (index & 1) || type < 0 || bits(w, 49, 2) ||
        mode != expected || (access == SHADER_IMAGE_ATOMIC && bits(w, 29, 4))) {
        fail(c, "unsupported surface access %d (handle %d, dim %d, mode %d)", access, index, dim, mode);
        return;
    }
    int slot = (index - 72) / 2, i = 0;
    ShaderInfo *si = c->info;
    for (; i < si->nimages; i++) {
        const ShaderImage *img = &si->images[i];
        if (img->slot == slot && img->type == type && img->access == access) break;
    }
    if (i == si->nimages) {
        if (i >= SHADER_IMAGE_LIMIT) { fail(c, "too many storage image bindings"); return; }
        si->images[si->nimages++] = (ShaderImage){slot, type, access};
    }
    int a = (int)bits(w, 8, 8), d = (int)bits(w, 0, 8);
    int coords = dim == 0 ? 1 : dim == 3 ? 2 : 3;
    char x[64], pos[200], result[300];
    bool byte_address = access == SHADER_IMAGE_READ ? bits(w, 23, 1) : access == SHADER_IMAGE_ATOMIC && bits(w, 28, 1);
    snprintf(x, sizeof x, byte_address ? "(int(%s) >> 2)" : "int(%s)", R(a));
    if (coords == 1) snprintf(pos, sizeof pos, "%s", x);
    else if (coords == 2) snprintf(pos, sizeof pos, "ivec2(%s, int(%s))", x, R(a == RZ ? RZ : a + 1));
    else snprintf(pos, sizeof pos, "ivec3(%s, int(%s), int(%s))", x, R(a == RZ ? RZ : a + 1), R(a == RZ ? RZ : a + 2));
    const char *coord_type = coords == 1 ? "int" : coords == 2 ? "ivec2" : "ivec3";
    sp(&c->body, "    { %s coord = %s;\n", coord_type, pos);
    if (coords == 1) sp(&c->body, "      bool valid = coord >= 0 && coord < imageSize(img%d);\n", i);
    else sp(&c->body, "      bool valid = all(greaterThanEqual(coord, %s(0))) && all(lessThan(coord, imageSize(img%d)));\n",
            coord_type, i);
    if (access == SHADER_IMAGE_WRITE) {
        sp(&c->body, "      if (valid) imageStore(img%d, coord, vec4(%s, %s, %s, %s));\n", i,
           F(R(d)), F(R(d == RZ ? RZ : d + 1)), F(R(d == RZ ? RZ : d + 2)), F(R(d == RZ ? RZ : d + 3)));
    } else if (access == SHADER_IMAGE_ATOMIC) {
        const char *value = R((int)bits(w, 20, 8));
        if (d == RZ) sp(&c->body, "      if (valid) imageAtomicAdd(img%d, coord, %s);\n", i, value);
        else {
            snprintf(result, sizeof result, "valid ? imageAtomicAdd(img%d, coord, %s) : 0u", i, value);
            set_reg(c, d, result);
        }
    } else {
        snprintf(result, sizeof result, "valid ? imageLoad(img%d, coord).x : 0u", i);
        set_reg(c, d, result);
    }
    sp(&c->body, "    }\n");
}

// Write texture results: component mask selects which of r,g,b,a go to consecutive registers.
static void write_tex_result(Ctx *c, int slot, const char *call, uint32_t mask, int d0, int d1, bool texs, bool f16) {
    sp(&c->body, "    { float4 t = %s;\n", call);
    (void)slot;
    if (f16) {
        // TEXS/TLDS .F16: components (in mask order) packed as half pairs into d0 (lo, hi) and d1 (lo, hi)
        int comps[4], n = 0;
        for (int comp = 0; comp < 4; comp++) if (mask & (1u << comp)) comps[n++] = comp;
        char v[4][16];
        for (int i = 0; i < 4; i++) { if (i < n) sprintf(v[i], "t[%d]", comps[i]); else strcpy(v[i], "0.0f"); }
        const char *pk = c->glsl ? "      r%d = packHalf2x16(vec2(%s, %s));\n" : "      r%d = as_type<uint>(half2(half(%s), half(%s)));\n";
        if (d0 != RZ) { c->reg_used[d0] = 1; sp(&c->body, pk, d0, v[0], v[1]); }
        if (d1 != RZ) { c->reg_used[d1] = 1; sp(&c->body, pk, d1, v[2], v[3]); }
        sp(&c->body, "    }\n");
        return;
    }
    int regs[4], n = 0;
    if (texs) {
        // TEXS: up to two components in d0/d0+1, two more in d1/d1+1
        int out[4] = {d0, d0 == RZ ? RZ : d0 + 1, d1, d1 == RZ ? RZ : d1 + 1};
        for (int i = 0; i < 4; i++) regs[i] = out[i];
    } else {
        for (int i = 0; i < 4; i++) regs[i] = d0 == RZ ? RZ : d0 + i;
    }
    for (int comp = 0; comp < 4; comp++) {
        if (!(mask & (1u << comp))) continue;
        int r = regs[n++];
        if (r != RZ) { c->reg_used[r] = 1; sp(&c->body, "      r%d = as_type<uint>(t[%d]);\n", r, comp); }
    }
    sp(&c->body, "    }\n");
}

// Integer texel coordinates in guest units -> the (possibly larger) allocation of texture slot `slot`.
static const char *RSC2(Ctx *c, int slot, const char *fmt, ...) {
    static __thread char bufs[4][1024];  // (per thread: the shader precompile translates on several at once)
    static __thread int bi;
    char *o = bufs[bi++ & 3];
    char inner[700];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(inner, sizeof inner, fmt, ap);
    va_end(ap);
    if (c->stage == STAGE_VERTEX) { snprintf(o, 1024, "%s", inner); return o; }
    c->uses_rscale = true;
    snprintf(o, 1024, "rsc(%s, rscale[%d])", inner, slot + 1);
    return o;
}

// TEXS / TLDS: texture_info selects target and coordinate layout
static const char *alayer(Ctx *c, const char *r, int slot, char *buf) {
    if (c->glsl) sprintf(buf, "min(%s, uint(tsize%d(0).z) - 1u)", r, slot);
    else sprintf(buf, "min(%s, t%d.get_array_size() - 1u)", r, slot);
    return buf;
}
#define ALAYER(r, slot) alayer(c, (r), (slot), alloca(96))

// GLSL texture lookup on slot `slot` (its type is final here: a conflicting use fails in tex_slot).
// co: coordinate expressions (1 for 1D, 2 for 2D, 3 for 3D / cube), layer: uint expression or NULL, dref: depth
// reference or NULL, lod_kind 0 implicit / 1 level / 2 bias (lod), off: ivec2 texel offset or NULL.
// GLSL offsets must be constants, so register offsets move the coordinates by offset / size of the level
// (level 0 for implicit-LOD lookups). Non-fragment stages have no implicit LOD: level 0 (+ bias).
static void glsl_sample(Ctx *c, char *out, int slot, const char *const *co, const char *layer, const char *dref,
                        int lod_kind, const char *lod, const char *off) {
    if (c->fail) { strcpy(out, "vec4(0.0f)"); return; }  // e.g. a type conflict: tex[slot] is not this lookup's type
    const ShaderTexture *t = &c->info->tex[slot];
    int type = t->type;
    bool cube = type == TEXTYPE_CUBE || type == TEXTYPE_CUBE_ARRAY;
    int n = (type == TEXTYPE_1D || type == TEXTYPE_1D_ARRAY) ? 1 : (type == TEXTYPE_2D || type == TEXTYPE_2D_ARRAY) ? 2 : 3;
    if (c->stage != STAGE_FRAGMENT && lod_kind != 1) {
        if (lod_kind == 0) lod = "0.0f";
        lod_kind = 1;
    }
    if (t->shadow && type == TEXTYPE_3D) { fail(c, "3d shadow texture"); strcpy(out, "vec4(0.0f)"); return; }
    if (layer && type != TEXTYPE_1D_ARRAY && type != TEXTYPE_2D_ARRAY && type != TEXTYPE_CUBE_ARRAY) {
        fail(c, "array lookup on a 3d texture");  // TEX .3D with the array bit
        strcpy(out, "vec4(0.0f)");
        return;
    }
    char L[600], xs[1600], P[2000];
    if (lod_kind == 1) snprintf(L, sizeof L, "int(%s)", lod); else strcpy(L, "0");
    if (n == 1) {
        if (off) snprintf(xs, sizeof xs, "(%s + float((%s).x) / float(tsize%d(%s).x))", co[0], off, slot, L);
        else snprintf(xs, sizeof xs, "%s", co[0]);
    } else if (n == 2) {
        if (off) snprintf(xs, sizeof xs, "(vec2(%s, %s) + vec2(%s) / vec2(tsize%d(%s).xy))", co[0], co[1], off, slot, L);
        else snprintf(xs, sizeof xs, "vec2(%s, %s)", co[0], co[1]);
    } else {
        if (off && !cube) snprintf(xs, sizeof xs, "vec3(vec2(%s, %s) + vec2(%s) / vec2(tsize%d(%s).xy), %s)", co[0], co[1], off, slot, L, co[2]);
        else snprintf(xs, sizeof xs, "vec3(%s, %s, %s)", co[0], co[1], co[2]);  // cube lookups take no offset
    }
    const char *extra = NULL;  // separate compare argument (cube array shadow)
    if (!t->shadow) {
        if (layer) snprintf(P, sizeof P, "vec%d(%s, float(%s))", n + 1, xs, layer);
        else snprintf(P, sizeof P, "%s", xs);
    } else if (type == TEXTYPE_CUBE_ARRAY) {
        snprintf(P, sizeof P, "vec4(%s, float(%s))", xs, layer ? layer : "0u");
        extra = dref;
    } else if (type == TEXTYPE_1D) {
        snprintf(P, sizeof P, "vec3(%s, 0.0f, %s)", xs, dref);
    } else if (layer) {
        snprintf(P, sizeof P, "vec%d(%s, float(%s), %s)", n + 2, xs, layer, dref);
    } else {
        snprintf(P, sizeof P, "vec%d(%s, %s)", n + 1, xs, dref);
    }
    char e[2000], ex[300] = "";
    if (extra) snprintf(ex, sizeof ex, ", %s", extra);
    if (c->wipe_mask && c->stage == STAGE_FRAGMENT && !t->shadow && !off && lod_kind == 0 && type == TEXTYPE_2D && !layer) {
        snprintf(e, sizeof e, "wipeSample(t%d, %s)", slot, P);
    } else if (c->hud_smooth && !t->shadow && !off && lod_kind == 0 && ((type == TEXTYPE_2D && !layer) || (type == TEXTYPE_2D_ARRAY && layer))) {
        c->uses_rscale = true;
        snprintf(e, sizeof e, "hudSample%s(t%d, %s, rscale[%d])", layer ? "A" : "", slot, P, slot + 1);
    } else if (c->far_smooth && slot == 0 && type == TEXTYPE_2D && !t->shadow && !off && lod_kind == 0 && !layer &&
        c->stage == STAGE_FRAGMENT) {
        c->uses_rscale = true;
        snprintf(e, sizeof e, "farSample(t0, %s, rscale[1])", P);
    } else if (c->shadow_sharp && t->shadow && c->stage == STAGE_FRAGMENT && lod_kind == 0 && type == TEXTYPE_2D &&
               !layer) {
        c->uses_rscale = true;
        snprintf(e, sizeof e, "sharpShadow(t%d, %s, rscale[%d])", slot, P, slot + 1);
    } else if (c->soft_shadow && t->shadow && c->stage == STAGE_FRAGMENT && lod_kind == 0 &&
               ((type == TEXTYPE_2D && !layer) || (type == TEXTYPE_2D_ARRAY && layer))) {
        c->uses_rscale = true;
        snprintf(e, sizeof e, "softShadow%s(t%d, %s, rscale[%d])", layer ? "A" : "", slot, P, slot + 1);
    } else if (c->glow_chain && type == TEXTYPE_2D && !t->shadow && !off && lod_kind <= 1 && !layer) {
        c->uses_rscale = true;
        snprintf(e, sizeof e, "glowTap(t%d, %s, %s, rscale[%d])", slot, P, lod_kind == 1 ? lod : "0.0f", slot + 1);
    } else if (c->bloom_smooth && type == TEXTYPE_2D && !t->shadow && !off && lod_kind <= 1) {
        c->uses_rscale = true;
        if (c->comp_hdr && slot < 8)  // (comp_main: the scene's light at another exposure - hk_ per input)
            snprintf(e, sizeof e, "(bloomUp(t%d, %s, %s, rscale[%d]) * vec4(vec3(hk_[%d]), 1.0f))", slot, P,
                     lod_kind == 1 ? lod : "0.0f", slot + 1, slot);
        else
            snprintf(e, sizeof e, "bloomUp(t%d, %s, %s, rscale[%d])", slot, P, lod_kind == 1 ? lod : "0.0f", slot + 1);
    } else if (c->bloom_prefilter && slot == 1 && type == TEXTYPE_2D && !t->shadow && lod_kind <= 1) {
        c->uses_rscale = true;
        snprintf(e, sizeof e, "bloomSample(t%d, %s, %s, rscale[%d].xy)", slot, P,
                 lod_kind == 1 ? lod : "0.0f", slot + 1);
    } else if (lod_kind == 0) snprintf(e, sizeof e, "texture(t%d, %s%s)", slot, P, ex);
    else if (lod_kind == 1) snprintf(e, sizeof e, "textureLod(t%d, %s%s, %s)", slot, P, ex, lod);
    else snprintf(e, sizeof e, "texture(t%d, %s%s, %s)", slot, P, ex, lod);
    if (t->shadow) sprintf(out, "vec4(%s)", e);
    else strcpy(out, e);
}

// TEXS / TLDS in GLSL (same slot allocation order and result layout as the MSL switch in emit_texs)
static bool glsl_texs(Ctx *c, uint64_t w, bool fetch, int *slot_out, char *call, const char *A, const char *A1,
                      const char *Bv, const char *B1) {
    uint32_t index = (uint32_t)bits(w, 36, 13);
    int info = (int)bits(w, 53, 4);
    int slot;
    const char *co[3];
    char fa[64], fa1[64], fb[64], fb1[64];
    sprintf(fa, "as_type<float>(%s)", A); sprintf(fa1, "as_type<float>(%s)", A1);
    sprintf(fb, "as_type<float>(%s)", Bv); sprintf(fb1, "as_type<float>(%s)", B1);
    if (!fetch) {
        switch (info) {
        case 0: slot = tex_slot(c, index, TEXTYPE_1D, false, false); co[0] = fa;
            glsl_sample(c, call, slot, co, NULL, NULL, 0, NULL, NULL); break;
        case 1: slot = tex_slot(c, index, TEXTYPE_2D, false, false); co[0] = fa; co[1] = fb;
            glsl_sample(c, call, slot, co, NULL, NULL, 0, NULL, NULL); break;
        case 2: slot = tex_slot(c, index, TEXTYPE_2D, false, false); co[0] = fa; co[1] = fb;
            glsl_sample(c, call, slot, co, NULL, NULL, 1, "0.0f", NULL); break;
        case 3: slot = tex_slot(c, index, TEXTYPE_2D, false, false); co[0] = fa; co[1] = fa1;
            glsl_sample(c, call, slot, co, NULL, NULL, 1, fb, NULL); break;
        case 4: slot = tex_slot(c, index, TEXTYPE_2D, true, false); co[0] = fa; co[1] = fa1;
            glsl_sample(c, call, slot, co, NULL, fb, 0, NULL, NULL); break;
        case 5: slot = tex_slot(c, index, TEXTYPE_2D, true, false); co[0] = fa; co[1] = fa1;
            glsl_sample(c, call, slot, co, NULL, fb1, 1, fb, NULL); break;
        case 6: slot = tex_slot(c, index, TEXTYPE_2D, true, false); co[0] = fa; co[1] = fa1;
            glsl_sample(c, call, slot, co, NULL, fb, 1, "0.0f", NULL); break;
        case 7: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, false, true); co[0] = fa1; co[1] = fb;
            glsl_sample(c, call, slot, co, ALAYER(A, slot), NULL, 0, NULL, NULL); break;
        case 8: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, false, true); co[0] = fa1; co[1] = fb;
            glsl_sample(c, call, slot, co, ALAYER(A, slot), NULL, 1, "0.0f", NULL); break;
        case 9: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, true, true); co[0] = fa1; co[1] = fb;
            glsl_sample(c, call, slot, co, A, fb1, 1, "0.0f", NULL); break;
        case 10: slot = tex_slot(c, index, TEXTYPE_3D, false, false); co[0] = fa; co[1] = fa1; co[2] = fb;
            glsl_sample(c, call, slot, co, NULL, NULL, 0, NULL, NULL); break;
        case 11: slot = tex_slot(c, index, TEXTYPE_3D, false, false); co[0] = fa; co[1] = fa1; co[2] = fb;
            glsl_sample(c, call, slot, co, NULL, NULL, 1, "0.0f", NULL); break;
        case 12: slot = tex_slot(c, index, TEXTYPE_CUBE, false, false); co[0] = fa; co[1] = fa1; co[2] = fb;
            glsl_sample(c, call, slot, co, NULL, NULL, 0, NULL, NULL); break;
        case 13: slot = tex_slot(c, index, TEXTYPE_CUBE, false, false); co[0] = fa; co[1] = fa1; co[2] = fb;
            glsl_sample(c, call, slot, co, NULL, NULL, 1, fb1, NULL); break;
        default: fail(c, "texs info %d", info); return false;
        }
    } else {
        switch (info) {
        case 0: slot = tex_slot(c, index, TEXTYPE_1D, false, false);
            sprintf(call, "texelFetch(t%d, int(%s), 0)", slot, A); break;
        case 1: slot = tex_slot(c, index, TEXTYPE_1D, false, false);
            sprintf(call, "texelFetch(t%d, int(%s), int(%s))", slot, A, Bv); break;
        case 2: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "texelFetch(t%d, ivec2(%s), 0)", slot, RSC2(c, slot, "uint2(%s, %s)", A, Bv)); break;
        case 4: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "texelFetch(t%d, ivec2(%s), 0)", slot, RSC2(c, slot, "uint2(int2(%s, %s) + int2(int(%s << 28) >> 28, int(%s << 24) >> 28))", A, A1, Bv, Bv)); break;
        case 5: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "texelFetch(t%d, ivec2(%s), int(%s))", slot, RSC2(c, slot, "uint2(%s, %s)", A, A1), Bv); break;
        case 6: slot = tex_slot(c, index, TEXTYPE_2D_MS, false, false);
            sprintf(call, "texelFetch(t%d, ivec2(%s), int(%s))", slot, RSC2(c, slot, "uint2(%s, %s)", A, A1), Bv); break;
        case 7: slot = tex_slot(c, index, TEXTYPE_3D, false, false);
            sprintf(call, "texelFetch(t%d, ivec3(%s, %s, %s), 0)", slot, A, A1, Bv); break;
        case 8: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, false, true);
            sprintf(call, "texelFetch(t%d, ivec3(ivec2(%s), int(%s)), 0)", slot, RSC2(c, slot, "uint2(%s, %s)", A1, Bv), A); break;
        case 12: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "texelFetch(t%d, ivec2(%s), int(%s))", slot, RSC2(c, slot, "uint2(int2(%s, %s) + int2(int(%s << 28) >> 28, int(%s << 24) >> 28))", A, A1, B1, B1), Bv); break;
        default: fail(c, "tlds info %d", info); return false;
        }
    }
    *slot_out = slot;
    return true;
}

static void emit_texs(Ctx *c, uint64_t w, bool fetch) {
    int d0 = (int)bits(w, 0, 8), d1 = (int)bits(w, 28, 8), a = (int)bits(w, 8, 8), b = (int)bits(w, 20, 8);
    uint32_t index = (uint32_t)bits(w, 36, 13);
    int info = (int)bits(w, 53, 4);
    int msel = (int)bits(w, 50, 3);
    uint32_t mask;
    if (d1 == RZ) {
        static const uint32_t m2[] = {1, 2, 4, 8, 3, 9, 10, 12};
        mask = m2[msel];
    } else {
        static const uint32_t m4[] = {7, 11, 13, 14, 15, 15, 15, 15};
        mask = m4[msel];
    }
    char ra[16], ra1[16], rb[16], rb1[16];
    const char *A = reg(c, a, ra), *A1 = reg(c, a == RZ ? RZ : a + 1, ra1), *Bv = reg(c, b, rb),
               *B1 = reg(c, b == RZ ? RZ : b + 1, rb1);
    char call[1024];
    int slot;
    if (c->glsl) {
        char gcall[4096];
        if (!glsl_texs(c, w, fetch, &slot, gcall, A, A1, Bv, B1)) return;
        write_tex_result(c, slot, gcall, mask, d0, d1, true, !bits(w, 59, 1));
        return;
    }
    if (!fetch) {
        switch (info) {
        case 0: slot = tex_slot(c, index, TEXTYPE_1D, false, false);
            sprintf(call, "t%d.sample(s%d, %s)", slot, slot, F(A)); break;
        case 1: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.sample(s%d, float2(%s, %s))", slot, slot, F(A), F(Bv)); break;
        case 2: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.sample(s%d, float2(%s, %s), level(0))", slot, slot, F(A), F(Bv)); break;
        case 3: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.sample(s%d, float2(%s, %s), level(%s))", slot, slot, F(A), F(A1), F(Bv)); break;
        case 4: slot = tex_slot(c, index, TEXTYPE_2D, true, false);
            sprintf(call, "float4(t%d.sample_compare(s%d, float2(%s, %s), %s))", slot, slot, F(A), F(A1), F(Bv)); break;
        case 5: slot = tex_slot(c, index, TEXTYPE_2D, true, false);
            sprintf(call, "float4(t%d.sample_compare(s%d, float2(%s, %s), %s, level(%s)))", slot, slot, F(A), F(A1), F(B1), F(Bv)); break;
        case 6: slot = tex_slot(c, index, TEXTYPE_2D, true, false);
            sprintf(call, "float4(t%d.sample_compare(s%d, float2(%s, %s), %s, level(0)))", slot, slot, F(A), F(A1), F(Bv)); break;
        case 7: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, false, true);
            sprintf(call, "t%d.sample(s%d, float2(%s, %s), %s)", slot, slot, F(A1), F(Bv), ALAYER(A, slot)); break;
        case 8: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, false, true);
            sprintf(call, "t%d.sample(s%d, float2(%s, %s), %s, level(0))", slot, slot, F(A1), F(Bv), ALAYER(A, slot)); break;
        case 9: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, true, true);
            sprintf(call, "float4(t%d.sample_compare(s%d, float2(%s, %s), %s, %s, level(0)))", slot, slot, F(A1), F(Bv), A, F(B1)); break;
        case 10: slot = tex_slot(c, index, TEXTYPE_3D, false, false);
            sprintf(call, "t%d.sample(s%d, float3(%s, %s, %s))", slot, slot, F(A), F(A1), F(Bv)); break;
        case 11: slot = tex_slot(c, index, TEXTYPE_3D, false, false);
            sprintf(call, "t%d.sample(s%d, float3(%s, %s, %s), level(0))", slot, slot, F(A), F(A1), F(Bv)); break;
        case 12: slot = tex_slot(c, index, TEXTYPE_CUBE, false, false);
            sprintf(call, "t%d.sample(s%d, float3(%s, %s, %s))", slot, slot, F(A), F(A1), F(Bv)); break;
        case 13: slot = tex_slot(c, index, TEXTYPE_CUBE, false, false);
            sprintf(call, "t%d.sample(s%d, float3(%s, %s, %s), level(%s))", slot, slot, F(A), F(A1), F(Bv), F(B1)); break;
        default: fail(c, "texs info %d", info); return;
        }
    } else {
        switch (info) {
        case 0: slot = tex_slot(c, index, TEXTYPE_1D, false, false);
            sprintf(call, "t%d.read(uint(%s))", slot, A); break;
        case 1: slot = tex_slot(c, index, TEXTYPE_1D, false, false);
            sprintf(call, "t%d.read(uint(%s), uint(%s))", slot, A, Bv); break;
        case 2: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.read(%s)", slot, RSC2(c, slot, "uint2(%s, %s)", A, Bv)); break;
        case 4: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.read(%s)", slot, RSC2(c, slot, "uint2(int2(%s, %s) + int2(int(%s << 28) >> 28, int(%s << 24) >> 28))", A, A1, Bv, Bv)); break;
        case 5: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.read(%s, uint(%s))", slot, RSC2(c, slot, "uint2(%s, %s)", A, A1), Bv); break;
        case 7: slot = tex_slot(c, index, TEXTYPE_3D, false, false);
            sprintf(call, "t%d.read(uint3(%s, %s, %s))", slot, A, A1, Bv); break;
        case 8: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, false, true);
            sprintf(call, "t%d.read(%s, uint(%s))", slot, RSC2(c, slot, "uint2(%s, %s)", A1, Bv), A); break;
        case 12: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.read(%s, uint(%s))", slot, RSC2(c, slot, "uint2(int2(%s, %s) + int2(int(%s << 28) >> 28, int(%s << 24) >> 28))", A, A1, B1, B1), Bv); break;
        default: fail(c, "tlds info %d", info); return;
        }
    }
    write_tex_result(c, slot, call, mask, d0, d1, true, !bits(w, 59, 1));  // 0xd0/0xd2: .F16 results
}

// TEX (full form): coordinates from consecutive registers at gpr8, extra parameters at gpr20.
static void emit_tex(Ctx *c, uint64_t w, bool bindless) {
    int d = (int)bits(w, 0, 8), a = (int)bits(w, 8, 8), b = (int)bits(w, 20, 8);
    uint32_t index = bindless ? 0 : (uint32_t)bits(w, 36, 13);
    int target = (int)bits(w, 29, 2);
    bool array = bits(w, 28, 1), dc = bits(w, 50, 1), aoffi = bindless ? bits(w, 36, 1) : bits(w, 54, 1);
    uint32_t mask = (uint32_t)bits(w, 31, 4);
    int lod_mode = bindless ? (int)bits(w, 37, 3) : (int)bits(w, 55, 3);  // 0 none, 1 lz, 2 lb, 3 ll, 6 lba, 7 lla
    if (bindless) { fail(c, "bindless tex"); return; }
    int type = target == 0 ? (array ? TEXTYPE_1D_ARRAY : TEXTYPE_1D)
             : target == 1 ? (array ? TEXTYPE_2D_ARRAY : TEXTYPE_2D)
             : target == 2 ? TEXTYPE_3D
                           : (array ? TEXTYPE_CUBE_ARRAY : TEXTYPE_CUBE);
    int ncoord = target == 0 ? 1 : target == 1 ? 2 : 3;
    int slot = tex_slot(c, index, type, dc, array);
    if (c->glsl) {  // same register layout as below
        char cs[3][40], lay[96], lodv[48], offv[96], drv[48], gcall[4096];
        const char *co[3], *layp = NULL, *lodp = NULL, *offp = NULL, *drp = NULL;
        int ar2 = a, p2 = b, lk = 0;
        if (array) { sprintf(lay, "min(uint(r%d), uint(tsize%d(0).z) - 1u)", a, slot); c->reg_used[a] = 1; ar2 = a + 1; layp = lay; }
        for (int i = 0; i < ncoord; i++) { sprintf(cs[i], "as_type<float>(r%d)", ar2 + i); c->reg_used[ar2 + i] = 1; co[i] = cs[i]; }
        if (lod_mode == 2 || lod_mode == 3 || lod_mode == 6 || lod_mode == 7) {
            c->reg_used[p2] = 1;
            sprintf(lodv, "as_type<float>(r%d)", p2);
            lodp = lodv;
            lk = lod_mode == 2 || lod_mode == 6 ? 2 : 1;
            p2++;
        } else if (lod_mode == 1) {
            lk = 1;
            lodp = "0.0f";
        }
        if (aoffi) { c->reg_used[p2] = 1; sprintf(offv, "int2(int(r%d << 28) >> 28, int(r%d << 24) >> 28)", p2, p2); offp = offv; p2++; }
        if (dc) { c->reg_used[p2] = 1; sprintf(drv, "as_type<float>(r%d)", p2); drp = drv; p2++; }
        glsl_sample(c, gcall, slot, co, layp, drp, lk, lodp, offp);
        write_tex_result(c, slot, gcall, mask, d, RZ, false, false);
        return;
    }
    char coords[256] = "", layer[64] = "", tmp[64];
    int ar = a;
    // the hardware clamps the array index to the layer count
    if (array) { sprintf(layer, "min(uint(r%d), t%d.get_array_size() - 1u)", a, slot); c->reg_used[a] = 1; ar = a + 1; }
    for (int i = 0; i < ncoord; i++) {
        sprintf(tmp, "%sas_type<float>(r%d)", i ? ", " : "", ar + i);
        c->reg_used[ar + i] = 1;
        strcat(coords, tmp);
    }
    int pr = b;
    char lod[96] = "", dref[64] = "", off[128] = "";
    if (lod_mode == 2 || lod_mode == 3 || lod_mode == 6 || lod_mode == 7) {
        c->reg_used[pr] = 1;
        sprintf(lod, lod_mode == 2 || lod_mode == 6 ? ", bias(as_type<float>(r%d))" : ", level(as_type<float>(r%d))", pr);
        pr++;
    } else if (lod_mode == 1) {
        strcpy(lod, ", level(0)");
    }
    if (aoffi) {
        c->reg_used[pr] = 1;
        sprintf(off, ", int2(int(r%d << 28) >> 28, int(r%d << 24) >> 28)", pr, pr);
        pr++;
    }
    if (dc) { c->reg_used[pr] = 1; sprintf(dref, "as_type<float>(r%d)", pr); pr++; }
    const char *vec = ncoord == 1 ? "" : ncoord == 2 ? "float2" : "float3";
    char call[1024];
    if (dc)
        sprintf(call, "float4(t%d.sample_compare(s%d, %s(%s)%s%s, %s%s%s))", slot, slot, vec, coords, array ? ", " : "",
                layer, dref, lod, off);
    else
        sprintf(call, "t%d.sample(s%d, %s(%s)%s%s%s%s)", slot, slot, vec, coords, array ? ", " : "", layer, lod, off);
    write_tex_result(c, slot, call, mask, d, RZ, false, false);
}

// Gather (TLD4 / TLD4S) on slot `slot`: the 2x2 footprint of component `comp`, or for a shadow texture the
// depth compares against dref. Register offsets move the coordinates by whole texels of level 0 (gather reads the
// base level), as glsl_sample does: non-constant gather offsets would need shaderImageGatherExtended.
static void gather_call(Ctx *c, char *out, int slot, const char *const *co, const char *layer, const char *dref,
                        int comp, const char *off) {
    if (c->fail) { strcpy(out, "float4(0.0f)"); return; }
    const ShaderTexture *t = &c->info->tex[slot];
    int type = t->type;
    bool cube = type == TEXTYPE_CUBE || type == TEXTYPE_CUBE_ARRAY;
    if (type != TEXTYPE_2D && type != TEXTYPE_2D_ARRAY && !cube) {
        fail(c, "gather on texture type %d", type);
        strcpy(out, "float4(0.0f)");
        return;
    }
    char xs[1600], P[2000];
    if (cube) snprintf(xs, sizeof xs, "float3(%s, %s, %s)", co[0], co[1], co[2]);
    else if (!off) snprintf(xs, sizeof xs, "float2(%s, %s)", co[0], co[1]);
    else if (c->glsl) snprintf(xs, sizeof xs, "(vec2(%s, %s) + vec2(%s) / vec2(tsize%d(0).xy))", co[0], co[1], off, slot);
    else snprintf(xs, sizeof xs, "(float2(%s, %s) + float2(%s) / float2(t%d.get_width(0), t%d.get_height(0)))", co[0], co[1],
                  off, slot, slot);
    if (c->glsl) {
        if (layer) snprintf(P, sizeof P, "vec%d(%s, float(%s))", cube ? 4 : 3, xs, layer);
        else snprintf(P, sizeof P, "%s", xs);
        if (t->shadow) sprintf(out, "textureGather(t%d, %s, %s)", slot, P, dref);
        else sprintf(out, "textureGather(t%d, %s, %d)", slot, P, comp);
        return;
    }
    static const char *const cn[] = {"x", "y", "z", "w"};
    char lay[200] = "";
    if (layer) snprintf(lay, sizeof lay, ", %s", layer);
    if (t->shadow) sprintf(out, "t%d.gather_compare(s%d, %s%s, %s)", slot, slot, xs, lay, dref);
    else sprintf(out, "t%d.gather(s%d, %s%s%s, component::%s)", slot, slot, xs, lay, cube ? "" : ", int2(0)", cn[comp]);
}

// TLD4: coordinates as TEX (array index first), then at gpr20 [offset] [dref]. Gather offsets are 6 bits each.
static void emit_tld4(Ctx *c, uint64_t w) {
    int d = (int)bits(w, 0, 8), a = (int)bits(w, 8, 8), b = (int)bits(w, 20, 8);
    uint32_t index = (uint32_t)bits(w, 36, 13);
    int target = (int)bits(w, 29, 2), comp = (int)bits(w, 56, 2), toff = (int)bits(w, 54, 2);
    bool array = bits(w, 28, 1), dc = bits(w, 50, 1);
    uint32_t mask = (uint32_t)bits(w, 31, 4);
    if (toff == 2 && (!c->glsl || target != 1)) { fail(c, "tld4 per-texel offsets"); return; }
    if (target != 1 && target != 3) { fail(c, "tld4 target %d", target); return; }
    int type = target == 1 ? (array ? TEXTYPE_2D_ARRAY : TEXTYPE_2D) : (array ? TEXTYPE_CUBE_ARRAY : TEXTYPE_CUBE);
    int slot = tex_slot(c, index, type, dc, array);
    char cs[3][48], offv[128], drv[48], call[4096];
    const char *co[3], *layp = NULL, *offp = NULL, *drp = NULL;
    int ar = a, p = b;
    if (array) { layp = ALAYER(R(a), slot); ar = a == RZ ? RZ : a + 1; }
    for (int i = 0; i < (target == 1 ? 2 : 3); i++) {
        sprintf(cs[i], "as_type<float>(%s)", R(ar == RZ ? RZ : ar + i));
        co[i] = cs[i];
    }
    if (toff == 1) {
        const char *o = R(p);
        sprintf(offv, "int2(int(%s << 26) >> 26, int(%s << 18) >> 26)", o, o);
        offp = offv;
        if (p != RZ) p++;
    }
    if (dc) { sprintf(drv, "as_type<float>(%s)", R(toff == 2 && p != RZ ? p + 2 : p)); drp = drv; }
    if (toff == 2) {
        // Two registers hold four signed XY offsets. Gather each lane with its own offset.
        sp(&c->body, "    { vec4 gathered;\n");
        for (int lane = 0; lane < 4; lane++) {
            const char *packed = R(p == RZ ? RZ : p + lane / 2);
            int shift = (lane % 2) * 16;
            snprintf(offv, sizeof offv, "ivec2(bitfieldExtract(int(%s), %d, 6), bitfieldExtract(int(%s), %d, 6))",
                     packed, shift, packed, shift + 8);
            gather_call(c, call, slot, co, layp, drp, comp, offv);
            sp(&c->body, "      gathered[%d] = (%s)[%d];\n", lane, call, lane);
        }
        write_tex_result(c, slot, "gathered", mask, d, RZ, false, false);
        sp(&c->body, "    }\n");
        return;
    }
    gather_call(c, call, slot, co, layp, drp, comp, offp);
    write_tex_result(c, slot, call, mask, d, RZ, false, false);
}

// TLD4S: 2D gather with TEXS-style results (d0, d0+1 = texels 0, 1; d1, d1+1 = texels 2, 3).
// Coordinates are (gpr8, gpr20) without offset / compare, else (gpr8, gpr8+1) with [offset] [dref] at gpr20.
static void emit_tld4s(Ctx *c, uint64_t w) {
    int d0 = (int)bits(w, 0, 8), d1 = (int)bits(w, 28, 8), a = (int)bits(w, 8, 8), b = (int)bits(w, 20, 8);
    uint32_t index = (uint32_t)bits(w, 36, 13);
    bool dc = bits(w, 50, 1), aoffi = bits(w, 51, 1);  // (no .F16 form: bits 54-55 are opcode)
    int comp = (int)bits(w, 52, 2);
    int slot = tex_slot(c, index, TEXTYPE_2D, dc, false);
    char cs[2][48], offv[128], drv[48], call[4096];
    const char *co[2] = {cs[0], cs[1]}, *offp = NULL, *drp = NULL;
    sprintf(cs[0], "as_type<float>(%s)", R(a));
    if (!dc && !aoffi) {
        sprintf(cs[1], "as_type<float>(%s)", R(b));
    } else {
        sprintf(cs[1], "as_type<float>(%s)", R(a == RZ ? RZ : a + 1));
        int p = b;
        if (aoffi) {
            const char *o = R(p);
            sprintf(offv, "int2(int(%s << 26) >> 26, int(%s << 18) >> 26)", o, o);
            offp = offv;
            if (p != RZ) p++;
        }
        if (dc) { sprintf(drv, "as_type<float>(%s)", R(p)); drp = drv; }
    }
    gather_call(c, call, slot, co, NULL, drp, comp, offp);
    write_tex_result(c, slot, call, 0xF, d0, d1, true, false);
}

// The bound texture index a bindless instruction's handle register holds, when the block loaded it straight from
// the texture handle bank: MOV Rh, c[2][off] (NVN's compiler does that for textureQueryLod, then TMML.B).
// -1 when it cannot tell: another block may reach the instruction, or something else may have written Rh.
static int bindless_index(Ctx *c, uint32_t pc, int hreg) {
    for (int64_t i = (int64_t)pc / 8 - 1; i >= 1; i--) {
        if (!c->label || c->label[i + 1]) return -1;  // (i + 1 starts a block)
        if (i % 4 == 0) continue;
        uint64_t w = ((const uint64_t *)c->code)[i];
        int d = (int)bits(w, 0, 8);
        if ((w & 0xfff8000000000000ull) == 0x4c98000000000000ull && d == hreg) {  // MOV Rd, c[bank][off]
            if (bits(w, 16, 4) != PT || bits(w, 34, 5) != 2) return -1;  // (predicated, or not the handle bank)
            return (int)bits(w, 20, 14);
        }
        // may it write Rh? Texture instructions and loads write up to 4 registers from Rd (TEXS-like ones 2 more
        // from bits 28-35), the rest one
        uint32_t op13 = (uint32_t)(w >> 51);
        bool tex = (w >> 61) == 6, wide = tex || (w >> 61) == 4 || op13 == 0x1dda || op13 == 0x1de8 || op13 == 0x1de9 ||
                                          op13 == 0x1df2 || op13 == 0x1dfb;  // (texture, LD, LDG LDL LDS LDC ALD)
        if (op13 == 0x1beb || op13 == 0x1bec) {  // TMML(.B): one register per result (x, y)
            int nres = (int)bits(w, 31, 1) + (int)bits(w, 32, 1);
            if (d <= hreg && d + nres > hreg) return -1;
            continue;
        }
        if (wide ? (d <= hreg && d + 3 >= hreg) : d == hreg) return -1;
        if (tex && (int)bits(w, 28, 8) <= hreg && (int)bits(w, 28, 8) + 1 >= hreg) return -1;
    }
    return -1;
}

// TMML / TMML.B: the level of detail a sample at the coordinates would use, in fixed point with 8 fractional bits:
// x = the level accessed (clamped), y = the computed one (signed). GLSL only (textureQueryLod; fragment shaders):
// Odyssey's sparkle / dust effects. MSL keeps failing on it as an unknown instruction.
static void emit_tmml(Ctx *c, uint64_t w, uint32_t pc, bool bindless) {
    int d = (int)bits(w, 0, 8), a = (int)bits(w, 8, 8), ttype = (int)bits(w, 28, 3);
    uint32_t mask = (uint32_t)bits(w, 31, 4);
    if (c->stage != STAGE_FRAGMENT) { fail(c, "tmml outside a fragment shader"); return; }
    if (mask & 0xC) { fail(c, "tmml mask %x", mask); return; }
    int index = bindless ? bindless_index(c, pc, (int)bits(w, 20, 8)) : (int)bits(w, 36, 13);
    if (index < 0) { fail(c, "bindless tmml: handle not traced"); return; }
    // coordinates (an array layer comes first and does not matter for the level)
    static const int type_of[8] = {TEXTYPE_1D, TEXTYPE_1D_ARRAY, TEXTYPE_2D, TEXTYPE_2D_ARRAY, TEXTYPE_3D, -1, TEXTYPE_CUBE,
                                   TEXTYPE_CUBE_ARRAY};
    static const int ncoord[8] = {1, 1, 2, 2, 3, 0, 3, 3};
    if (type_of[ttype] < 0) { fail(c, "tmml 3d array"); return; }
    int first = (ttype == 1 || ttype == 3 || ttype == 7) ? 1 : 0;
    int slot = tex_slot(c, (uint32_t)index, type_of[ttype], false, ttype == 1 || ttype == 3 || ttype == 7);
    char co[256] = "";
    int n = 0;
    const char *cast = c->glsl ? "as_f" : "as_type<float>";
    for (int i = 0; i < ncoord[ttype]; i++)
        n += sprintf(co + n, "%s%s(%s)", i ? ", " : "", cast, R(a == RZ ? RZ : a + first + i));
    if (c->glsl) {
        const char *vt = ncoord[ttype] == 1 ? "" : ncoord[ttype] == 2 ? "vec2" : "vec3";
        sp(&c->body, "    { vec2 lod_ = textureQueryLod(t%d, %s(%s));\n", slot, vt, co);
    } else {
        const char *mt = ncoord[ttype] == 1 ? "" : ncoord[ttype] == 2 ? "float2" : "float3";
        char lay[64] = "";
        if (ttype == 1 || ttype == 3 || ttype == 7) {  // array layer: MSL takes it after the coords
            c->reg_used[a] = 1;
            sprintf(lay, ", uint(r%d)", a);
        }
        sp(&c->body, "    { float2 lod_ = t%d.calculate_unclamped_lod(s%d, %s(%s)%s);\n", slot, slot, mt, co, lay);
    }
    int r = d;
    if ((mask & 1) && r != RZ) { c->reg_used[r] = 1; sp(&c->body, "      r%d = uint(max(lod_.x, 0.0f) * 256.0f);\n", r); }
    if (mask & 1) r = r == RZ ? RZ : r + 1;
    // y: never negative either. NVN's compiler converts it with an unsigned I2F (Odyssey's smoke: lod = min(y, 2));
    // a magnified texture's negative level read as unsigned came out huge, the sample took mip 2, whose blurred edge
    // texels clamp-to-edge spread over the whole quad - a dark box behind the Cap Kingdom smoke.
    if ((mask & 2) && r != RZ) { c->reg_used[r] = 1; sp(&c->body, "      r%d = uint(max(lod_.y, 0.0f) * 256.0f);\n", r); }
    sp(&c->body, "    }\n");
}

// ------------------------------------------------------------------ static SSY / PBK / PCNT stacks
// The divergence stacks are modelled as they run: SSY / PBK / PCNT push a target, SYNC / BRK pop one and jump there,
// CONT jumps to PCNT's top - arrays indexed at run time, which GPUs keep in local memory (each push and pop a memory
// access, every loop iteration). Compiled shaders nest them statically: following every path from the entry with the
// three stacks' contents, each instruction is reached with one set of contents only, and each SYNC / BRK / CONT has one
// target, a plain jump. Then no stack is emitted. Anything else - an instruction reached with different contents, a
// pop of an empty stack, computed or call / return branches, more than 16 entries - keeps the stacks (false).
// CTOAD_STATIC_STACKS=0: always the stacks. (The Cap Kingdom noise shader of 1.4.1: 238 passes of a 7x7x7 cell loop
// at the stage's first frame, ~1.2 ms each on an RTX 4090 with a push and a pop in every iteration.)
// ------------------------------------------------------------------ bounded BRX (computed jump through a table)
// The compiler's jump tables: `IMNMX.U32 r, r, N` (min), `SHL r, r, 2`, `LDC r, c[0x1][r + off]`, `BRX r - x`, right
// before it: one of N + 1 targets, their offsets in the compiler constants (c1, after the code). Without them every
// instruction is a possible target: a case per instruction (~700 in a light pass), no static stacks, no if blocks, and
// the drivers' register pressure the worst of the game (RADV Van Gogh: 128-256 VGPR, 1,300-3,750 SGPR spilled each, 122
// of its 130 costliest pixel shaders). With the table the targets are labels like any branch's, and the jump picks one.
// The constants come with the code: maxwell_consts (setup's archives); without them, every instruction as before.
// On by default (device.c vk_translation_mode); CTOAD_BRX_TABLE=0: off. Part of the translator's stamp.
typedef struct BrxTab { uint32_t at; int n; uint32_t t[33]; } BrxTab;
__thread const uint8_t *maxwell_consts_ptr;
__thread size_t maxwell_consts_len;
void maxwell_consts(const uint8_t *p, size_t n) { maxwell_consts_ptr = p; maxwell_consts_len = p ? n : 0; }
bool maxwell_brx_table = true;
static bool brx_tab_find(const uint64_t *code, size_t i, size_t end, BrxTab *out) {
    if (!maxwell_brx_table || !maxwell_consts_ptr) return false;
    uint64_t w = code[i];
    if (((w >> 16) & 15) != PT) return false;  // (unguarded)
    int r = (int)bits(w, 8, 8);
    size_t k[3], j = i;
    for (int m = 0; m < 3; m++) {  // the three instructions before it (scheduling words skipped)
        do { if (!j) return false; j--; } while (j % 4 == 0);
        k[m] = j;
    }
    uint64_t ldc = code[k[0]], shl = code[k[1]], mn = code[k[2]];
    if ((ldc & 0xfff8000000000000ull) != 0xef90000000000000ull || bits(ldc, 0, 8) != (uint64_t)r || bits(ldc, 36, 5) != 1 ||
        bits(ldc, 48, 3) != 4 || bits(ldc, 44, 2) || bits(ldc, 16, 4) != PT) return false;
    int r1 = (int)bits(ldc, 8, 8);
    if ((shl & 0xfef8000000000000ull) != 0x3848000000000000ull || bits(shl, 0, 8) != (uint64_t)r1 || bits(shl, 16, 4) != PT ||
        (bits(shl, 20, 19) | bits(shl, 56, 1) << 19) != 2) return false;
    int r2 = (int)bits(shl, 8, 8);
    if ((mn & 0xfef8000000000000ull) != 0x3820000000000000ull || bits(mn, 0, 8) != (uint64_t)r2 || bits(mn, 48, 1) ||
        bits(mn, 39, 4) != PT || bits(mn, 16, 4) != PT) return false;
    uint32_t nmax = (uint32_t)(bits(mn, 20, 19) | bits(mn, 56, 1) << 19);
    uint64_t off = bits(ldc, 20, 16);
    if (nmax > 31 || off + 4 * (nmax + 1) > maxwell_consts_len) return false;
    out->at = (uint32_t)i;
    out->n = (int)nmax + 1;
    for (uint32_t e = 0; e <= nmax; e++) {
        uint32_t v;
        memcpy(&v, maxwell_consts_ptr + off + 4 * e, 4);
        uint32_t t = (uint32_t)(i * 8 + 8) + v + (uint32_t)sbits(w, 20, 24);
        if (((t >> 3) & 3u) == 0u) t += 8u;
        if (t % 8 || t / 8 >= end) return false;
        out->t[e] = t;
    }
    return true;
}

typedef struct { uint8_t n[3]; uint32_t v[3][16]; } Stacks;
static bool stacks_eq(const Stacks *a, const Stacks *b) {
    for (int k = 0; k < 3; k++)
        if (a->n[k] != b->n[k] || memcmp(a->v[k], b->v[k], a->n[k] * sizeof a->v[k][0])) return false;
    return true;
}
static bool resolve_stacks(const uint64_t *code, size_t end, uint32_t *pop_to, const BrxTab *tabs, int ntabs) {
    Stacks *at = calloc(end + 1, sizeof *at);
    uint8_t *seen = calloc(end + 1, 1);
    size_t *work = malloc((end + 1) * sizeof *work), nwork = 0;
    bool ok = at && seen && work;
    for (size_t i = 0; i < end; i++) pop_to[i] = 0xFFFFFFFFu;
#define REACH(idx, st) do { size_t j_ = (idx); if (j_ % 4 == 0) j_++; \
        if (j_ >= end) break; \
        if (!seen[j_]) { seen[j_] = 1; at[j_] = (st); work[nwork++] = j_; } \
        else if (!stacks_eq(&at[j_], &(st))) ok = false; } while (0)
    if (ok) { Stacks e; memset(&e, 0, sizeof e); REACH(1, e); }
    while (ok && nwork) {
        size_t i = work[--nwork];
        uint64_t w = code[i];
        Stacks st = at[i];
        uint64_t top12 = w & 0xfff0000000000000ull;
        int pr = (int)((w >> 16) & 7);
        bool prn = (w >> 19) & 1;
        if (top12 == 0xe290000000000000ull || top12 == 0xe2a0000000000000ull || top12 == 0xe2b0000000000000ull ||
            top12 == 0xe270000000000000ull) pr = PT, prn = false;
        if (pr == PT && prn) { REACH(i + 1, st); continue; }  // (@!pt: never runs)
        bool guarded = !(pr == PT && !prn);
        uint32_t target = (uint32_t)norm_target((int64_t)(i * 8) + 8 + sbits(w, 20, 24));
        int push = top12 == 0xe290000000000000ull ? 0 : top12 == 0xe2a0000000000000ull ? 1 : top12 == 0xe2b0000000000000ull ? 2 : -1;
        bool sync = (w & 0xfff8000000000000ull) == 0xf0f8000000000000ull;
        if (top12 == 0xe300000000000000ull) {  // EXIT
            if (guarded) REACH(i + 1, st);
        } else if ((w & 0xfff0000000000020ull) == 0xe240000000000000ull) {  // BRA
            REACH(target / 8, st);
            if (guarded) REACH(i + 1, st);
        } else if (push >= 0) {
            if ((w & 0x20) || st.n[push] >= 16) { ok = false; break; }
            st.v[push][st.n[push]++] = target;
            REACH(i + 1, st);
        } else if (sync || top12 == 0xe340000000000000ull || top12 == 0xe350000000000000ull) {  // SYNC, BRK, CONT
            int k = sync ? 0 : top12 == 0xe340000000000000ull ? 1 : 2;
            if (!st.n[k]) { ok = false; break; }
            Stacks taken = st;
            uint32_t to = st.v[k][st.n[k] - 1];
            if (k != 2) taken.n[k]--;
            pop_to[i] = to;
            REACH(to / 8, taken);
            if (guarded) REACH(i + 1, st);
        } else if ((w >> 56) == 0xe2 || (w >> 56) == 0xe3) {
            // other flow control (BRX, JMX, CAL, PRET, RET, JMP, JCAL, ...); KIL goes on
            const BrxTab *tb = NULL;
            for (int b = 0; b < ntabs; b++) if (tabs[b].at == i) tb = &tabs[b];
            if (top12 == 0xe330000000000000ull) REACH(i + 1, st);
            else if (tb) { for (int e = 0; e < tb->n; e++) REACH(tb->t[e] / 8, st); }
            else { ok = false; break; }
        } else REACH(i + 1, st);
    }
#undef REACH
    free(at);
    free(seen);
    free(work);
    return ok;
}

// ------------------------------------------------------------------ instruction translation
static void emit_insn(Ctx *c, uint64_t w, uint32_t pc) {
    char t[2048], u[2048];
    int d = (int)bits(w, 0, 8), a = (int)bits(w, 8, 8);
    int pr = (int)bits(w, 16, 3);
    bool prn = bits(w, 19, 1);
    uint16_t op13 = (uint16_t)(w >> 51);  // top 13 bits
    // predicate guard. SSY/PBK/PCNT/PRET take no predicate: those bits are zero in the encoding,
    // which would otherwise read as @P0.
    uint64_t top12 = w & 0xfff0000000000000ull;
    if (top12 == 0xe290000000000000ull || top12 == 0xe2a0000000000000ull || top12 == 0xe2b0000000000000ull ||
        top12 == 0xe270000000000000ull) {
        pr = PT;
        prn = false;
    }
    bool guarded = !(pr == PT && !prn);
    if (pr == PT && prn) return;  // @!pt: never executes
    if (guarded) sp(&c->body, "  if (%s) {\n", P(pr, prn));

#define OPM(val, mask) ((w & (uint64_t)(mask)) == (uint64_t)(val))
    // (ordered blocks: a jump leaves its block's `do { } while (false)` with break, the blocks after it check pc;
    // the switch, with maxwell_switch_break, too - see there)
    const char *jump_end = c->ordered || (c->glsl && maxwell_switch_break) ? "break;" : "continue;";
    if (OPM(0xe300000000000000ull, 0xfff0000000000000ull)) {  // EXIT
        sp(&c->body, c->ordered ? "    exit_now = true; pc = 0xFFFFFFFFu; break;\n"
                     : c->branchy ? "    exit_now = true; break;\n" : "    break;\n");
    } else if (OPM(0xe330000000000000ull, 0xfff0000000000000ull)) {  // KIL
        c->info->uses_discard = true;
        if (getenv("CTOAD_NO_DISCARD")) {
        } else if (!c->glsl) sp(&c->body, "    discard_fragment();\n");
        else if (c->stage == STAGE_FRAGMENT) sp(&c->body, "    discard;\n");
        else sp(&c->body, "    /* kil */\n");  // GLSL has discard in fragment shaders only
    } else if (OPM(0xe240000000000000ull, 0xfff0000000000020ull)) {  // BRA
        uint32_t target = norm_target((int64_t)pc + 8 + sbits(w, 20, 24));
        c->uses_branches = true;
        sp(&c->body, "    pc = %uu; %s\n", blk(c, target), jump_end);
    } else if (c->pop_to && (OPM(0xe290000000000000ull, 0xfff0000000000020ull) || OPM(0xe2a0000000000000ull, 0xfff0000000000020ull) ||
                             OPM(0xe2b0000000000000ull, 0xfff0000000000020ull))) {
        c->uses_branches = true;  // (static stacks: nothing to push)
    } else if (c->pop_to && (OPM(0xf0f8000000000000ull, 0xfff8000000000000ull) || OPM(0xe340000000000000ull, 0xfff0000000000000ull) ||
                             OPM(0xe350000000000000ull, 0xfff0000000000000ull))) {
        uint32_t to = c->pop_to[pc / 8];
        if (to == 0xFFFFFFFFu)  // (never reached)
            sp(&c->body, c->ordered ? "    exit_now = true; pc = 0xFFFFFFFFu; break;\n" : "    exit_now = true; break;\n");
        else sp(&c->body, "    pc = %uu; %s\n", blk(c, to), jump_end);
    } else if (OPM(0xe290000000000000ull, 0xfff0000000000020ull)) {  // SSY
        // (GLSL: stack indices masked to the array, an over/underflow must not index outside it)
        c->uses_branches = true;
        sp(&c->body, c->glsl ? "    ssy[ssy_n++ & 15u] = %uu;\n" : "    ssy[ssy_n++] = %uu;\n",
           blk(c, norm_target((int64_t)pc + 8 + sbits(w, 20, 24))));
    } else if (OPM(0xe2a0000000000000ull, 0xfff0000000000020ull)) {  // PBK
        c->uses_branches = true;
        sp(&c->body, c->glsl ? "    pbk[pbk_n++ & 15u] = %uu;\n" : "    pbk[pbk_n++] = %uu;\n",
           blk(c, norm_target((int64_t)pc + 8 + sbits(w, 20, 24))));
    } else if (OPM(0xe2b0000000000000ull, 0xfff0000000000020ull)) {  // PCNT
        c->uses_branches = true;
        sp(&c->body, c->glsl ? "    pcnt[pcnt_n++ & 15u] = %uu;\n" : "    pcnt[pcnt_n++] = %uu;\n",
           blk(c, norm_target((int64_t)pc + 8 + sbits(w, 20, 24))));
    } else if (OPM(0xf0f8000000000000ull, 0xfff8000000000000ull)) {  // SYNC
        sp(&c->body, c->glsl ? "    pc = ssy[--ssy_n & 15u]; %s\n" : "    pc = ssy[--ssy_n]; %s\n", jump_end);
    } else if (OPM(0xe340000000000000ull, 0xfff0000000000000ull)) {  // BRK
        sp(&c->body, c->glsl ? "    pc = pbk[--pbk_n & 15u]; %s\n" : "    pc = pbk[--pbk_n]; %s\n", jump_end);
    } else if (OPM(0xe350000000000000ull, 0xfff0000000000000ull)) {  // CONT
        sp(&c->body, c->glsl ? "    pc = pcnt[(pcnt_n - 1u) & 15u]; %s\n" : "    pc = pcnt[pcnt_n - 1]; %s\n", jump_end);
    } else if (OPM(0xf0f0000000000000ull, 0xfff8000000000000ull) || OPM(0x50b0000000000000ull, 0xfff8000000000000ull) ||
               OPM(0xef98000000000000ull, 0xfff8000000000000ull)) {
        // DEPBAR / NOP / MEMBAR
    } else if (OPM(0xe00000000000ff00ull, 0xff0000400000ff00ull) || OPM(0xe000004000000000ull, 0xff00004000000000ull)) {
        // IPA: interpolate fragment input
        bool idx = bits(w, 38, 1);
        uint32_t addr = (uint32_t)bits(w, 28, 10);
        int mode = (int)bits(w, 54, 2);  // 0 pass, 1 multiply, 2 constant, 3 sc
        if (!idx && addr >= 0x80 && addr < 0x280) {
            int at = (addr - 0x80) >> 4;
            if (mode == 2) c->flat_mask |= 1u << at;
        }
        c->ipa_mode = mode;
        c->ipa_mul = (int)bits(w, 20, 8);
        if (idx && c->glsl && c->stage == STAGE_FRAGMENT && (mode == 0 || mode == 1)) {
            c->uses_indexed_ipa = true;
            c->in_attr_mask |= c->key->vs_out_mask;
            const char *mul = mode == 1 ? F(R(c->ipa_mul)) : "1.0";
            snprintf(t, sizeof t, "as_type<uint>(indexed_ipa(%s) * in.pos.w * %s)", R(a), mul);
            set_reg(c, d, t);
        } else if (idx) {
            fail(c, "ipa idx");
        } else {
            attr_load(c, d, addr, NULL);
        }
        c->ipa_mode = -1;
        if (bits(w, 51, 1) && d != RZ) sp(&c->body, "    r%d = as_type<uint>(saturate(as_type<float>(r%d)));\n", d, d);
    } else if (c->glsl && OPM(0xefa0000000000000ull, 0xfff8000000000000ull)) {  // AL2P
        snprintf(t, sizeof t, "(%s + %uu)", R(a), (unsigned)bits(w, 20, 11));
        set_reg(c, d, t);
    } else if (OPM(0xefd8000000000000ull, 0xfff8000000000000ull)) {  // LD attribute
        int n = 1 + (int)bits(w, 47, 2);
        uint32_t addr = (uint32_t)bits(w, 20, 10);
        int ia = (int)bits(w, 8, 8);
        if (ia != RZ) { fail(c, "indexed ld a[]"); }
        for (int i = 0; i < n; i++) attr_load(c, d + i, addr + 4 * i, NULL);
    } else if (OPM(0xeff0000000000000ull, 0xfff8000000000000ull)) {  // ST attribute
        int n = 1 + (int)bits(w, 47, 2);
        uint32_t addr = (uint32_t)bits(w, 20, 10);
        for (int i = 0; i < n; i++) attr_store(c, d + i, addr + 4 * i);
    } else if (OPM(0xef90000000000000ull, 0xfff8000000000000ull)) {  // LD c[idx][reg + imm]
        int idx = (int)bits(w, 36, 5);
        int64_t off = (int64_t)bits(w, 20, 16);  // unsigned (Ryujinx InstLdc.CbufOffset)
        int sz = (int)bits(w, 48, 3);
        int n = sz == 5 ? 2 : 1;
        char rb[16];
        const char *dyn = a == RZ ? NULL : reg(c, a, rb);
        // LDC.64 Rd, c[i][Rd + x]: the hardware reads the address before writing Rd; loading the halves one by one,
        // the second would use the first's value as its address (Mario's face: one bone row's translation garbage,
        // the skin pulled into a long pole). So the address goes into a temporary first.
        bool alias = dyn && n > 1 && a >= d && a < d + n;
        if (alias) { sp(&c->body, "    { uint ldc_addr = %s;\n", dyn); dyn = "ldc_addr"; }
        for (int i = 0; i < n; i++) {
            char cb[256];
            cbuf_ref(c, idx, off + 4 * i, dyn, cb);
            if (dyn) c->info->cbuf_size[idx] = 0x10000;
            set_reg(c, d + i, cb);
        }
        if (alias) sp(&c->body, "    }\n");
    } else if (OPM(0xd000000000000000ull, 0xf600000000000000ull)) {  // TEXS
        emit_texs(c, w, false);
    } else if (OPM(0xd200000000000000ull, 0xf600000000000000ull)) {  // TLDS
        emit_texs(c, w, true);
    } else if (OPM(0xc038000000000000ull, 0xfc38000000000000ull)) {  // TEX
        emit_tex(c, w, false);
    } else if (OPM(0xdeb8000000000000ull, 0xfff8000000000000ull)) {  // TEX.B (bindless)
        emit_tex(c, w, true);
    } else if (OPM(0xc838000000000000ull, 0xfc38000000000000ull)) {  // TLD4
        emit_tld4(c, w);
    } else if (OPM(0xdf00000000000000ull, 0xffc0000000000000ull)) {  // TLD4S
        emit_tld4s(c, w);
    } else if (c->glsl && c->stage == STAGE_COMPUTE && OPM(0xeb18000000000000ull, 0xfff8000000000000ull)) {  // SULD.D
        emit_surface(c, w, SHADER_IMAGE_READ);
    } else if (c->glsl && c->stage == STAGE_COMPUTE && OPM(0xeb28000000000000ull, 0xfff8000000000000ull)) {  // SUST
        emit_surface(c, w, SHADER_IMAGE_WRITE);
    } else if (c->glsl && c->stage == STAGE_COMPUTE && OPM(0xea08000000000000ull, 0xfff8000000000000ull)) {  // SUATOM.S32 ADD
        emit_surface(c, w, SHADER_IMAGE_ATOMIC);
    } else if (OPM(0xdf58000000000000ull, 0xfff8000000000000ull)) {  // TMML
        emit_tmml(c, w, pc, false);
    } else if (OPM(0xdf60000000000000ull, 0xfff8000000000000ull)) {  // TMML.B (bindless)
        emit_tmml(c, w, pc, true);
    } else if (OPM(0xdf48000000000000ull, 0xfff8000000000000ull)) {  // TXQ
        uint32_t index = (uint32_t)bits(w, 36, 13);
        int qt = (int)bits(w, 22, 6);
        uint32_t mask = (uint32_t)bits(w, 31, 4);
        int slot = tex_slot(c, index, -1, false, false);  // the type comes from a sample, if any
        if (qt == 1 && c->glsl) {  // tsize<slot>() is emitted with the slot's final type
            if (c->stage != STAGE_VERTEX) {
                c->uses_rscale = true;
                sp(&c->body, "    { uint lv = %s; uvec4 q = uvec4(uint(floor(float(tsize%d(int(lv)).x) / rscale[%d].x + 0.5f)), "
                   "uint(floor(float(tsize%d(int(lv)).y) / rscale[%d].y + 0.5f)), 1u, uint(textureQueryLevels(t%d)));\n",
                   R(a), slot, slot + 1, slot, slot + 1, slot);
            } else {
                sp(&c->body, "    { uint lv = %s; uvec4 q = uvec4(uint(tsize%d(int(lv)).x), uint(tsize%d(int(lv)).y), 1u, uint(textureQueryLevels(t%d)));\n",
                   R(a), slot, slot, slot);
            }
            int n = 0;
            for (int i = 0; i < 4; i++)
                if (mask & (1u << i)) { c->reg_used[d + n] = 1; sp(&c->body, "      r%d = q[%d];\n", d + n, i); n++; }
            sp(&c->body, "    }\n");
        } else if (qt == 1) {  // dimension
            if (c->stage != STAGE_VERTEX) {  // report the guest size of scaled allocations
                c->uses_rscale = true;
                sp(&c->body, "    { uint lv = %s; uint4 q = uint4(uint(round(float(t%d.get_width(lv)) / rscale[%d].x)), "
                   "uint(round(float(t%d.get_height(lv)) / rscale[%d].y)), 1, t%d.get_num_mip_levels());\n",
                   R(a), slot, slot + 1, slot, slot + 1, slot);
            } else {
                sp(&c->body, "    { uint lv = %s; uint4 q = uint4(t%d.get_width(lv), t%d.get_height(lv), 1, t%d.get_num_mip_levels());\n",
                   R(a), slot, slot, slot);
            }
            int n = 0;
            for (int i = 0; i < 4; i++)
                if (mask & (1u << i)) { c->reg_used[d + n] = 1; sp(&c->body, "      r%d = q[%d];\n", d + n, i); n++; }
            sp(&c->body, "    }\n");
        } else {
            fail(c, "txq type %d", qt);
        }
    } else if (OPM(0x5080000000000000ull, 0xfff8000000000000ull)) {  // MUFU
        int fn = (int)bits(w, 20, 4);
        const char *x = NA(F(R(a)), bits(w, 48, 1), bits(w, 46, 1));
        switch (fn) {
        case 0: sprintf(t, "cos(%s)", x); break;
        case 1: sprintf(t, "sin(%s)", x); break;
        case 2: sprintf(t, "exp2(%s)", x); break;
        case 3: sprintf(t, "log2(%s)", x); break;
        case 4: sprintf(t, "(1.0f / %s)", x); break;
        case 5: sprintf(t, "rsqrt(%s)", x); break;
        case 8: sprintf(t, "sqrt(%s)", x); break;
        default: fail(c, "mufu %d", fn); return;
        }
        set_reg(c, d, FRES(t, bits(w, 50, 1)));
    } else if (OPM(0x5c90000000000000ull, 0xfff8000000000000ull) || OPM(0x4c90000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3890000000000000ull, 0xfef8000000000000ull)) {  // RRO: range reduction (no-op for us)
        const char *x = NA(F(B(true)), bits(w, 45, 1), bits(w, 49, 1));
        set_reg(c, d, FRES(x, false));
    } else if (OPM(0x5c58000000000000ull, 0xfff8000000000000ull) || OPM(0x4c58000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3858000000000000ull, 0xfef8000000000000ull)) {  // FADD
        sprintf(t, "(%s + %s)", NA(F(R(a)), bits(w, 48, 1), bits(w, 46, 1)), NA(F(B(true)), bits(w, 45, 1), bits(w, 49, 1)));
        set_reg(c, d, FRES(t, bits(w, 50, 1)));
    } else if (OPM(0x0800000000000000ull, 0xfc00000000000000ull)) {  // FADD32I
        sprintf(u, "as_type<float>(0x%08xu)", (uint32_t)bits(w, 20, 32));
        sprintf(t, "(%s + %s)", NA(F(R(a)), bits(w, 56, 1), bits(w, 54, 1)), NA(u, bits(w, 53, 1), bits(w, 57, 1)));
        set_reg(c, d, FRES(t, false));
    } else if (OPM(0x5c68000000000000ull, 0xfff8000000000000ull) || OPM(0x4c68000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3868000000000000ull, 0xfef8000000000000ull)) {  // FMUL
        static const char *const scale[] = {"", " * 0.5f", " * 0.25f", " * 0.125f", " * 8.0f", " * 4.0f", " * 2.0f", ""};
        sprintf(t, "(%s * %s%s)", F(R(a)), NA(F(B(true)), bits(w, 48, 1), false), scale[bits(w, 41, 3)]);
        set_reg(c, d, FRES(t, bits(w, 50, 1)));
    } else if (OPM(0x1e00000000000000ull, 0xff00000000000000ull)) {  // FMUL32I
        sprintf(t, "(%s * as_type<float>(0x%08xu))", F(R(a)), (uint32_t)bits(w, 20, 32));
        set_reg(c, d, FRES(t, bits(w, 55, 1)));
    } else if (OPM(0x5980000000000000ull, 0xff80000000000000ull) || OPM(0x4980000000000000ull, 0xff80000000000000ull) ||
               OPM(0x5180000000000000ull, 0xff80000000000000ull) || OPM(0x3280000000000000ull, 0xfe80000000000000ull)) {  // FFMA
        const char *bv;
        char cbuf_c[256], bbuf[256];
        const char *cv = operand_c_for_ffma(c, w, cbuf_c, &bv, bbuf);
        sprintf(t, "fma(%s, %s, %s)", F(R(a)), NA(F(bv), bits(w, 48, 1), false), NA(F(cv), bits(w, 49, 1), false));
        set_reg(c, d, FRES(t, bits(w, 50, 1)));
    } else if (OPM(0x0c00000000000000ull, 0xfc00000000000000ull)) {  // FFMA32I
        sprintf(u, "as_type<float>(0x%08xu)", (uint32_t)bits(w, 20, 32));
        sprintf(t, "fma(%s, %s, %s)", NA(F(R(a)), bits(w, 56, 1), false), u, NA(F(R(d)), bits(w, 57, 1), false));
        set_reg(c, d, FRES(t, bits(w, 55, 1)));
    } else if (OPM(0x5c60000000000000ull, 0xfff8000000000000ull) || OPM(0x4c60000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3860000000000000ull, 0xfef8000000000000ull)) {  // FMNMX
        const char *x = NA(F(R(a)), bits(w, 48, 1), bits(w, 46, 1)), *y = NA(F(B(true)), bits(w, 45, 1), bits(w, 49, 1));
        sprintf(t, "(%s ? fmin(%s, %s) : fmax(%s, %s))", P((int)bits(w, 39, 3), bits(w, 42, 1)), x, y, x, y);
        set_reg(c, d, FRES(t, false));
    } else if (OPM(0x5bb0000000000000ull, 0xfff0000000000000ull) || OPM(0x4bb0000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x36b0000000000000ull, 0xfef0000000000000ull)) {  // FSETP
        const char *x = NA(F(R(a)), bits(w, 43, 1), bits(w, 7, 1)), *y = NA(F(B(true)), bits(w, 6, 1), bits(w, 44, 1));
        char cmp[512];
        fcmp_expr(cmp, (int)bits(w, 48, 4), x, y);
        int p = (int)bits(w, 3, 3), q = (int)bits(w, 0, 3), bo = (int)bits(w, 45, 2);
        const char *pc_ = P((int)bits(w, 39, 3), bits(w, 42, 1));
        if (p != PT) { c->pred_used[p] = 1; sp(&c->body, "    { bool cmp = %s; bool pp = %s;\n      p%d = cmp %s pp;\n", cmp, pc_, p, bool_op(bo)); }
        else sp(&c->body, "    { bool cmp = %s; bool pp = %s;\n", cmp, pc_);
        if (q != PT) { c->pred_used[q] = 1; sp(&c->body, "      p%d = !cmp %s pp;\n", q, bool_op(bo)); }
        sp(&c->body, "    }\n");
    } else if (OPM(0x5800000000000000ull, 0xff00000000000000ull) || OPM(0x4800000000000000ull, 0xfe00000000000000ull) ||
               OPM(0x3000000000000000ull, 0xfe00000000000000ull)) {  // FSET
        const char *x = NA(F(R(a)), bits(w, 43, 1), bits(w, 54, 1)), *y = NA(F(B(true)), bits(w, 53, 1), bits(w, 44, 1));
        char cmp[512];
        fcmp_expr(cmp, (int)bits(w, 48, 4), x, y);
        sprintf(t, "((%s) %s %s)", cmp, bool_op((int)bits(w, 45, 2)), P((int)bits(w, 39, 3), bits(w, 42, 1)));
        sprintf(u, bits(w, 52, 1) ? "(%s ? 0x3f800000u : 0u)" : "(%s ? 0xFFFFFFFFu : 0u)", t);
        set_reg(c, d, u);
    } else if (OPM(0x5ba0000000000000ull, 0xfff0000000000000ull) || OPM(0x4ba0000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x36a0000000000000ull, 0xfef0000000000000ull) || OPM(0x53a0000000000000ull, 0xfff0000000000000ull)) {  // FCMP
        char cmp[512], cb[256], bb[256];
        const char *bv, *cv;
        if (OPM(0x53a0000000000000ull, 0xfff0000000000000ull)) {
            bv = R((int)bits(w, 39, 8));
            cv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb);
        } else {
            bv = operand_b(c, w, true, bb);
            cv = R((int)bits(w, 39, 8));
        }
        fcmp_expr(cmp, (int)bits(w, 48, 4), F(cv), "0.0f");
        sprintf(t, "(%s ? %s : %s)", cmp, R(a), bv);
        set_reg(c, d, t);
    } else if (OPM(0x5c98000000000000ull, 0xfff8000000000000ull) || OPM(0x4c98000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3898000000000000ull, 0xfef8000000000000ull)) {  // MOV
        set_reg(c, d, B(false));
    } else if (OPM(0x0100000000000000ull, 0xfff0000000000000ull)) {  // MOV32I
        sprintf(t, "0x%08xu", (uint32_t)bits(w, 20, 32));
        set_reg(c, d, t);
    } else if (OPM(0x5ca0000000000000ull, 0xfff8000000000000ull) || OPM(0x4ca0000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x38a0000000000000ull, 0xfef8000000000000ull)) {  // SEL
        sprintf(t, "(%s ? %s : %s)", P((int)bits(w, 39, 3), bits(w, 42, 1)), R(a), B(false));
        set_reg(c, d, t);
    } else if (OPM(0x5cb0000000000000ull, 0xfff8000000000000ull) || OPM(0x4cb0000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x38b0000000000000ull, 0xfef8000000000000ull)) {  // F2I (src fmt bits 10-11: 1 F16; dst size bits 8-9)
        char srcv[512];
        if (bits(w, 10, 2) == 1 && c->glsl) sprintf(srcv, "h2f((%s >> %du) & 0xFFFFu)", B(false), 16 * (int)bits(w, 41, 1));
        else if (bits(w, 10, 2) == 1) sprintf(srcv, "float(as_type<half2>(%s)[%d])", B(false), (int)bits(w, 41, 1));
        else strcpy(srcv, F(B(true)));
        const char *x = NA(srcv, bits(w, 45, 1), bits(w, 49, 1));
        int rnd = (int)bits(w, 39, 2);
        bool sgn = bits(w, 12, 1), i16 = bits(w, 8, 2) == 1;
        static const char *const rf[] = {"rint", "floor", "ceil", "trunc"};
        if (i16)
            sprintf(t, sgn ? "uint(int(clamp(%s(%s), -32768.0f, 32767.0f)))" : "uint(clamp(%s(%s), 0.0f, 65535.0f))", rf[rnd], x);
        else
            sprintf(t, sgn ? "uint(int(clamp(%s(%s), -2147483648.0f, 2147483520.0f)))" : "uint(clamp(%s(%s), 0.0f, 4294967040.0f))", rf[rnd], x);
        set_reg(c, d, t);
    } else if (OPM(0x5cb8000000000000ull, 0xfff8000000000000ull) || OPM(0x4cb8000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x38b8000000000000ull, 0xfef8000000000000ull)) {  // I2F
        bool sgn = bits(w, 13, 1);
        int sz = (int)bits(w, 10, 2), sel = (int)bits(w, 41, 2);
        char src[256];
        const char *bv = B(false);
        if (sz == 0) sprintf(src, sgn ? "int(char((%s >> %d) & 0xFF))" : "((%s >> %d) & 0xFFu)", bv, sel * 8);
        else if (sz == 1) sprintf(src, sgn ? "int(short((%s >> %d) & 0xFFFF))" : "((%s >> %d) & 0xFFFFu)", bv, sel * 8);
        else sprintf(src, sgn ? "int(%s)" : "%s", bv);
        sprintf(u, "float(%s)", src);
        if (bits(w, 8, 2) == 1) {  // F16 result in the low half
            char h[700];
            snprintf(h, sizeof h, c->glsl ? "(packHalf2x16(vec2(%s, 0.0f)))" : "(uint(as_type<ushort>(half(%s))))",
                     NA(u, bits(w, 45, 1), bits(w, 49, 1)));
            set_reg(c, d, h);
        } else {
            set_reg(c, d, FRES(NA(u, bits(w, 45, 1), bits(w, 49, 1)), false));
        }
    } else if (OPM(0x5ca8000000000000ull, 0xfff8000000000000ull) || OPM(0x4ca8000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x38a8000000000000ull, 0xfef8000000000000ull)) {  // F2F (formats: 1 F16, 2 F32; bit 41 = high half)
        int dfmt = (int)bits(w, 8, 2), sfmt = (int)bits(w, 10, 2);
        char srcv[512];
        if (sfmt == 1 && c->glsl) sprintf(srcv, "h2f((%s >> %du) & 0xFFFFu)", B(false), 16 * (int)bits(w, 41, 1));
        else if (sfmt == 1) sprintf(srcv, "float(as_type<half2>(%s)[%d])", B(false), (int)bits(w, 41, 1));
        else strcpy(srcv, F(B(true)));
        const char *x = NA(srcv, bits(w, 45, 1), bits(w, 49, 1));
        int mode = (int)((bits(w, 39, 2)) | (bits(w, 42, 1) << 2));
        switch (mode) {
        case 4: sprintf(t, "rint(%s)", x); break;
        case 5: sprintf(t, "floor(%s)", x); break;
        case 6: sprintf(t, "ceil(%s)", x); break;
        case 7: sprintf(t, "trunc(%s)", x); break;
        default: sprintf(t, "%s", x);
        }
        if (dfmt == 1) {  // F16 result in the low half, high half zero
            char h[1100];
            snprintf(h, sizeof h, c->glsl ? "(packHalf2x16(vec2(%s, 0.0f)))" : "(uint(as_type<ushort>(half(%s))))",
                     bits(w, 50, 1) ? (sprintf(u, "saturate(%s)", t), u) : t);
            set_reg(c, d, h);
        } else {
            set_reg(c, d, FRES(t, bits(w, 50, 1)));
        }
    } else if (OPM(0x5c10000000000000ull, 0xfff8000000000000ull) || OPM(0x4c10000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3810000000000000ull, 0xfef8000000000000ull)) {  // IADD
        if (bits(w, 43, 1) || bits(w, 47, 1)) c->uses_cc = true;
        sprintf(t, "(%s%s + %s%s%s)", bits(w, 49, 1) ? "-" : "", R(a), bits(w, 48, 1) ? "-" : "", B(false),
                bits(w, 43, 1) ? " + cc" : "");
        if (bits(w, 47, 1)) {
            sp(&c->body, "    { uint s = %s%s; uint t2 = %s%s; uint res = s + t2%s; cc = (res < s) ? 1u : 0u;\n", bits(w, 49, 1) ? "-" : "",
               R(a), bits(w, 48, 1) ? "-" : "", B(false), bits(w, 43, 1) ? " + cc" : "");
            if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = res;\n", d); }
            sp(&c->body, "    }\n");
        } else {
            set_reg(c, d, t);
        }
    } else if (OPM(0x1c00000000000000ull, 0xfe00000000000000ull)) {  // IADD32I (CC bit 52, X bit 53)
        bool wcc = bits(w, 52, 1), x = bits(w, 53, 1);
        if (wcc || x) c->uses_cc = true;
        sp(&c->body, "    { ulong sum = ulong(%s%s) + ulong(0x%08xu)%s;%s\n", bits(w, 56, 1) ? "-" : "", R(a), (uint32_t)bits(w, 20, 32),
           x ? " + ulong(cc)" : "", wcc ? " cc = uint(sum >> 32) & 1u;" : "");
        if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = uint(sum);\n", d); }
        sp(&c->body, "    }\n");
    } else if (OPM(0x5cc0000000000000ull, 0xfff0000000000000ull) || OPM(0x4cc0000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x38c0000000000000ull, 0xfef0000000000000ull)) {  // IADD3
        bool wcc3 = bits(w, 47, 1), x3 = bits(w, 48, 1);
        if (wcc3 || x3) {  // carry in/out (64-bit address math)
            c->uses_cc = true;
            sp(&c->body, "    { ulong sum = ulong(%s%s) + ulong(%s%s) + ulong(%s%s)%s;\n", bits(w, 51, 1) ? "-" : "", R(a),
               bits(w, 50, 1) ? "-" : "", B(false), bits(w, 49, 1) ? "-" : "", R((int)bits(w, 39, 8)), x3 ? " + ulong(cc)" : "");
            if (wcc3) sp(&c->body, "      cc = uint(sum >> 32) & 1u;\n");
            if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = uint(sum);\n", d); }
            sp(&c->body, "    }\n");
        } else {
            sprintf(t, "(%s%s + %s%s + %s%s)", bits(w, 51, 1) ? "-" : "", R(a), bits(w, 50, 1) ? "-" : "", B(false),
                    bits(w, 49, 1) ? "-" : "", R((int)bits(w, 39, 8)));
            set_reg(c, d, t);
        }
    } else if (OPM(0x5c18000000000000ull, 0xfff8000000000000ull) || OPM(0x4c18000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3818000000000000ull, 0xfef8000000000000ull)) {  // ISCADD
        sprintf(t, "((%s%s << %du) + %s%s)", bits(w, 49, 1) ? "-" : "", R(a), (int)bits(w, 39, 5), bits(w, 48, 1) ? "-" : "",
                B(false));
        if (bits(w, 47, 1)) {  // .CC: carry out for a following IADD.X (64-bit address math)
            c->uses_cc = true;
            sp(&c->body, "    { uint s = %s%s << %du; uint t2 = %s%s; uint res = s + t2; cc = (res < s) ? 1u : 0u;\n",
               bits(w, 49, 1) ? "-" : "", R(a), (int)bits(w, 39, 5), bits(w, 48, 1) ? "-" : "", B(false));
            if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = res;\n", d); }
            sp(&c->body, "    }\n");
        } else {
            set_reg(c, d, t);
        }
    } else if (OPM(0x1400000000000000ull, 0xfc00000000000000ull)) {  // ISCADD32I
        sprintf(t, "((%s << %du) + 0x%08xu)", R(a), (int)bits(w, 53, 5), (uint32_t)bits(w, 20, 32));
        set_reg(c, d, t);
    } else if (c->glsl && (OPM(0x5bd0000000000000ull, 0xfff8000000000000ull) || OPM(0x4bd0000000000000ull, 0xfff0000000000000ull) ||
                           OPM(0x36d0000000000000ull, 0xfef8000000000000ull))) {
        // LEA (lo): d = (a << scale) + b, .NEG negates a, .X adds the carry, .CC sets it (64-bit address math)
        bool neg = bits(w, 45, 1), x = bits(w, 46, 1), wcc = bits(w, 47, 1);
        if (x || wcc) c->uses_cc = true;
        sp(&c->body, "    { uint64_t sum = uint64_t(%s%s << %du) + uint64_t(%s)%s;\n", neg ? "-" : "", R(a), (int)bits(w, 39, 5),
           B(false), x ? " + uint64_t(cc)" : "");
        if (wcc) sp(&c->body, "      cc = uint(sum >> 32);\n");
        if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = uint(sum);\n", d); }
        sp(&c->body, "    }\n");
    } else if (c->glsl && (OPM(0x5bd8000000000000ull, 0xfff8000000000000ull) || OPM(0x1800000000000000ull, 0xfc00000000000000ull))) {
        // LEA.HI: d = b + bits [32 - scale, 64 - scale) of the 64-bit offset c:a (reg39 high, a low), .NEG / .X / .CC
        bool cb = (w >> 60) == 1;
        int scale = cb ? (int)bits(w, 51, 5) : (int)bits(w, 28, 5);
        bool neg = cb ? bits(w, 56, 1) : bits(w, 37, 1), x = cb ? bits(w, 57, 1) : bits(w, 38, 1), wcc = bits(w, 47, 1);
        char bb[128];
        const char *base = cb ? cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, bb) : R((int)bits(w, 20, 8));
        if (x || wcc) c->uses_cc = true;
        sp(&c->body, "    { uint64_t off = (uint64_t(%s) << 32) | uint64_t(%s);%s\n", R((int)bits(w, 39, 8)), R(a),
           neg ? " off = uint64_t(0) - off;" : "");
        sp(&c->body, "      uint64_t sum = uint64_t(%s) + uint64_t(uint(off >> %du))%s;\n", base, 32 - scale, x ? " + uint64_t(cc)" : "");
        if (wcc) sp(&c->body, "      cc = uint(sum >> 32);\n");
        if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = uint(sum);\n", d); }
        sp(&c->body, "    }\n");
    } else if (OPM(0x5b60000000000000ull, 0xfff0000000000000ull) || OPM(0x4b60000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x3660000000000000ull, 0xfef0000000000000ull)) {  // ISETP
        char cmp[512];
        icmp_expr(cmp, (int)bits(w, 49, 3), R(a), B(false), bits(w, 48, 1));
        int p = (int)bits(w, 3, 3), q = (int)bits(w, 0, 3), bo = (int)bits(w, 45, 2);
        const char *pp = P((int)bits(w, 39, 3), bits(w, 42, 1));
        sp(&c->body, "    { bool cmp = %s; bool pp = %s;\n", cmp, pp);
        if (p != PT) { c->pred_used[p] = 1; sp(&c->body, "      p%d = cmp %s pp;\n", p, bool_op(bo)); }
        if (q != PT) { c->pred_used[q] = 1; sp(&c->body, "      p%d = !cmp %s pp;\n", q, bool_op(bo)); }
        sp(&c->body, "    }\n");
    } else if (OPM(0x5b50000000000000ull, 0xfff0000000000000ull) || OPM(0x4b50000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x3650000000000000ull, 0xfef0000000000000ull)) {  // ISET
        char cmp[512];
        icmp_expr(cmp, (int)bits(w, 49, 3), R(a), B(false), bits(w, 48, 1));
        sprintf(t, "((%s) %s %s)", cmp, bool_op((int)bits(w, 45, 2)), P((int)bits(w, 39, 3), bits(w, 42, 1)));
        sprintf(u, bits(w, 44, 1) ? "(%s ? 0x3f800000u : 0u)" : "(%s ? 0xFFFFFFFFu : 0u)", t);
        set_reg(c, d, u);
    } else if (OPM(0x5c20000000000000ull, 0xfff8000000000000ull) || OPM(0x4c20000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3820000000000000ull, 0xfef8000000000000ull)) {  // IMNMX
        bool sgn = bits(w, 48, 1);
        const char *x = R(a), *y = B(false), *p = P((int)bits(w, 39, 3), bits(w, 42, 1));
        if (sgn) sprintf(t, "uint(%s ? min(int(%s), int(%s)) : max(int(%s), int(%s)))", p, x, y, x, y);
        else sprintf(t, "(%s ? min(%s, %s) : max(%s, %s))", p, x, y, x, y);
        set_reg(c, d, t);
    } else if (OPM(0x5c48000000000000ull, 0xfff8000000000000ull) || OPM(0x4c48000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3848000000000000ull, 0xfef8000000000000ull)) {  // SHL
        const char *bv = B(false);
        if (bits(w, 39, 1)) sprintf(t, "(%s << (%s & 31u))", R(a), bv);
        else sprintf(t, "((%s) >= 32u ? 0u : (%s << (%s)))", bv, R(a), bv);
        set_reg(c, d, t);
    } else if (OPM(0x5c28000000000000ull, 0xfff8000000000000ull) || OPM(0x4c28000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3828000000000000ull, 0xfef8000000000000ull)) {  // SHR
        const char *bv = B(false);
        bool sgn = bits(w, 48, 1);
        if (sgn) sprintf(t, "uint(int(%s) >> min(%s, 31u))", R(a), bv);
        else sprintf(t, "((%s) >= 32u ? 0u : (%s >> (%s)))", bv, R(a), bv);
        set_reg(c, d, t);
    } else if (OPM(0x5c40000000000000ull, 0xfff8000000000000ull) || OPM(0x4c40000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3840000000000000ull, 0xfef8000000000000ull)) {  // LOP
        char x[64], y[256];
        sprintf(x, bits(w, 39, 1) ? "(~%s)" : "%s", R(a));
        sprintf(y, bits(w, 40, 1) ? "(~%s)" : "%s", B(false));
        static const char *const ops[] = {"&", "|", "^", ""};
        int op = (int)bits(w, 41, 2);
        if (op == 3) sprintf(t, "%s", y);
        else sprintf(t, "(%s %s %s)", x, ops[op], y);
        int pd = (int)bits(w, 48, 3);
        if (pd != PT) {
            c->pred_used[pd] = 1;
            int pop = (int)bits(w, 44, 2);
            sp(&c->body, "    { uint res = %s;\n", t);
            if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = res;\n", d); }
            sp(&c->body, "      p%d = %s; }\n", pd, pop == 2 ? "(res == 0u)" : pop == 3 ? "(res != 0u)" : pop == 1 ? "true" : "false");
        } else {
            set_reg(c, d, t);
        }
    } else if (OPM(0x0400000000000000ull, 0xfc00000000000000ull)) {  // LOP32I
        char x[64], y[64];
        sprintf(x, bits(w, 55, 1) ? "(~%s)" : "%s", R(a));
        sprintf(y, bits(w, 56, 1) ? "(~0x%08xu)" : "0x%08xu", (uint32_t)bits(w, 20, 32));
        static const char *const ops[] = {"&", "|", "^", ""};
        int op = (int)bits(w, 53, 2);
        if (op == 3) sprintf(t, "%s", y);
        else sprintf(t, "(%s %s %s)", x, ops[op], y);
        set_reg(c, d, t);
    } else if (OPM(0x5be0000000000000ull, 0xfff8000000000000ull) || OPM(0x3c00000000000000ull, 0xfc00000000000000ull) ||
               OPM(0x0200000000000000ull, 0xfe00000000000000ull)) {  // LOP3
        uint32_t lut;
        const char *bv, *cv;
        char bb[256];
        if ((w >> 56) == 0x5b) { lut = (uint32_t)bits(w, 28, 8); bv = R((int)bits(w, 20, 8)); cv = R((int)bits(w, 39, 8)); }
        else if ((w >> 58) == 0xf) { lut = (uint32_t)bits(w, 48, 8); sprintf(bb, "0x%08xu", (uint32_t)((uint32_t)bits(w, 20, 19) | ((uint32_t)bits(w, 56, 1) << 19) | (bits(w, 56, 1) ? 0xFFF00000u : 0))); bv = bb; cv = R((int)bits(w, 39, 8)); }
        else { lut = (uint32_t)bits(w, 48, 8); bv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, bb); cv = R((int)bits(w, 39, 8)); }
        char e[1024] = "0u";
        // sum of minterms
        int first = 1;
        for (int i = 0; i < 8; i++) {
            if (!(lut & (1u << i))) continue;
            char term[256];
            sprintf(term, "(%s%s & %s%s & %s%s)", (i & 4) ? "" : "~", R(a), (i & 2) ? "" : "~", bv, (i & 1) ? "" : "~", cv);
            if (first) { strcpy(e, term); first = 0; }
            else { strcat(e, " | "); strcat(e, term); }
        }
        sprintf(t, "(%s)", e);
        set_reg(c, d, t);
    } else if (OPM(0x5c00000000000000ull, 0xfff8000000000000ull) || OPM(0x4c00000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3800000000000000ull, 0xfef8000000000000ull)) {  // BFE
        const char *bv = B(false);
        bool sgn = bits(w, 48, 1);
        if (bits(w, 40, 1)) fail(c, "bfe brev");
        sprintf(t, sgn ? "bfe_s(%s, %s)" : "bfe_u(%s, %s)", R(a), bv);
        set_reg(c, d, t);
    } else if (OPM(0x5bf0000000000000ull, 0xfff8000000000000ull) || OPM(0x4bf0000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x36f0000000000000ull, 0xfef8000000000000ull) || OPM(0x53f0000000000000ull, 0xfff8000000000000ull)) {  // BFI
        const char *bv, *cv;
        char cb[256];
        if (OPM(0x53f0000000000000ull, 0xfff8000000000000ull)) {
            bv = R((int)bits(w, 39, 8)); cv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb);
            sprintf(t, "bfi(%s, %s, %s)", R(a), cv, bv);  // insert a into base (cbuf) with b = position/length
            // bfi with cbuf form: B = REG_39 as position/length, C = cbuf as base
            sprintf(t, "bfi(%s, %s, %s)", R(a), bv, cv);
        } else {
            bv = B(false); cv = R((int)bits(w, 39, 8));
            sprintf(t, "bfi(%s, %s, %s)", R(a), bv, cv);
        }
        set_reg(c, d, t);
    } else if (OPM(0x5b00000000000000ull, 0xffc0000000000000ull) || OPM(0x4e00000000000000ull, 0xfe00000000000000ull) ||
               OPM(0x3600000000000000ull, 0xfec0000000000000ull) || OPM(0x5100000000000000ull, 0xff80000000000000ull)) {  // XMAD
        // per Ryujinx's InstXmad* decoders and EmitXmad
        const char *bv, *cv;
        char cb[256], bb[256];
        bool hb, psl, mrg, ext, ha = bits(w, 53, 1);
        int cmode;
        uint64_t top = w >> 56;
        if (top == 0x5b) {  // reg, reg
            bv = R((int)bits(w, 20, 8)); cv = R((int)bits(w, 39, 8));
            hb = bits(w, 35, 1); psl = bits(w, 36, 1); mrg = bits(w, 37, 1); ext = bits(w, 38, 1); cmode = (int)bits(w, 50, 3);
        } else if ((top & 0xfe) == 0x4e) {  // cbuf B
            bv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb); cv = R((int)bits(w, 39, 8));
            hb = bits(w, 52, 1); psl = bits(w, 55, 1); mrg = bits(w, 56, 1); ext = bits(w, 54, 1); cmode = (int)bits(w, 50, 2);
        } else if ((top & 0xfe) == 0x36) {  // imm16 B
            sprintf(bb, "0x%xu", (uint32_t)bits(w, 20, 16)); bv = bb; cv = R((int)bits(w, 39, 8));
            hb = false; psl = bits(w, 36, 1); mrg = bits(w, 37, 1); ext = bits(w, 38, 1); cmode = (int)bits(w, 50, 3);
        } else {  // 0x51: B = reg39, C = cbuf
            bv = R((int)bits(w, 39, 8)); cv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb);
            hb = bits(w, 52, 1); psl = false; mrg = false; ext = bits(w, 54, 1); cmode = (int)bits(w, 50, 2);
        }
        bool sa = bits(w, 48, 1), sb = bits(w, 49, 1), wcc = bits(w, 47, 1);
        if (ext || wcc) c->uses_cc = true;
        sp(&c->body, "    { uint xa = (%s >> %d) & 0xFFFFu; uint xb = (%s >> %d) & 0xFFFFu; uint xbu = %s;\n", R(a), ha ? 16 : 0, bv, hb ? 16 : 0, bv);
        if (sa) sp(&c->body, "      xa = uint(int(short(xa)));\n");
        if (sb) sp(&c->body, "      xb = uint(int(short(xb)));\n");
        sp(&c->body, "      uint prod = xa * xb;%s\n", psl ? " prod <<= 16;" : "");
        switch (cmode) {
        case 1: sp(&c->body, "      uint cc_ = %s & 0xFFFFu;\n", cv); break;                                  // clo
        case 2: sp(&c->body, "      uint cc_ = %s >> 16;\n", cv); break;                                      // chi
        case 3: sp(&c->body, "      uint cc_ = %s - (((xa >> 31) << 16) + ((xb >> 31) << 16));\n", cv); break;  // csfu
        case 4: sp(&c->body, "      uint cc_ = %s + (xbu << 16);\n", cv); break;                              // cbcc
        default: sp(&c->body, "      uint cc_ = %s;\n", cv);                                                  // cfull
        }
        if (ext) sp(&c->body, "      uint res = prod + (cc & 1u);\n");
        else sp(&c->body, "      uint res = prod + cc_;\n");
        if (wcc) sp(&c->body, "      cc = (res < prod) ? 1u : 0u;\n");
        if (mrg) sp(&c->body, "      res = (res & 0xFFFFu) | (xbu << 16);\n");
        if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = res;\n", d); }
        sp(&c->body, "    }\n");
    } else if (OPM(0x5090000000000000ull, 0xfff8000000000000ull)) {  // PSETP
        const char *pa = P((int)bits(w, 12, 3), bits(w, 15, 1)), *pb = P((int)bits(w, 29, 3), bits(w, 32, 1));
        const char *pcc = P((int)bits(w, 39, 3), bits(w, 42, 1));
        int bo1 = (int)bits(w, 24, 2), bo2 = (int)bits(w, 45, 2);
        int p = (int)bits(w, 3, 3), q = (int)bits(w, 0, 3);
        sp(&c->body, "    { bool v = (%s %s %s); bool pp = %s;\n", pa, bool_op(bo1), pb, pcc);
        if (p != PT) { c->pred_used[p] = 1; sp(&c->body, "      p%d = v %s pp;\n", p, bool_op(bo2)); }
        if (q != PT) { c->pred_used[q] = 1; sp(&c->body, "      p%d = !v %s pp;\n", q, bool_op(bo2)); }
        sp(&c->body, "    }\n");
    } else if (OPM(0x5088000000000000ull, 0xfff8000000000000ull)) {  // PSET
        const char *pa = P((int)bits(w, 12, 3), bits(w, 15, 1)), *pb = P((int)bits(w, 29, 3), bits(w, 32, 1));
        sprintf(t, "(((%s %s %s)) %s %s)", pa, bool_op((int)bits(w, 24, 2)), pb, bool_op((int)bits(w, 45, 2)),
                P((int)bits(w, 39, 3), bits(w, 42, 1)));
        sprintf(u, bits(w, 44, 1) ? "(%s ? 0x3f800000u : 0u)" : "(%s ? 0xFFFFFFFFu : 0u)", t);
        set_reg(c, d, u);
    } else if (OPM(0xf0c8000000000000ull, 0xfff8000000000000ull)) {  // S2R
        int sr = (int)bits(w, 20, 8);
        switch (sr) {
        case 0x12: set_reg(c, d, "0xbf800000u"); break;  // y_direction: -1 (lower-left)
        case 0x21: set_reg(c, d, "tid.x"); break;
        case 0x22: set_reg(c, d, "tid.y"); break;
        case 0x23: set_reg(c, d, "tid.z"); break;
        case 0x25: set_reg(c, d, "ctaid.x"); break;
        case 0x26: set_reg(c, d, "ctaid.y"); break;
        case 0x27: set_reg(c, d, "ctaid.z"); break;
        case 0x00: set_reg(c, d, c->glsl && c->stage == STAGE_COMPUTE ? "(gl_SubgroupInvocationID & 31u)" : "0u"); break;
        default: sprintf(t, "0u /* sr %#x */", sr); set_reg(c, d, t);
        }
    } else if (OPM(0x5c30000000000000ull, 0xfff8000000000000ull) || OPM(0x4c30000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3830000000000000ull, 0xfef8000000000000ull)) {  // FLO
        const char *bv = B(false);
        sprintf(t, bits(w, 48, 1) ? "(int(%s) < 0 ? (31u - clz(~%s)) : (31u - clz(%s)))" : "(31u - clz(%s))", bv, bv, bv);
        set_reg(c, d, t);
    } else if (OPM(0x5c08000000000000ull, 0xfff8000000000000ull) || OPM(0x4c08000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3808000000000000ull, 0xfef8000000000000ull)) {  // POPC
        sprintf(t, bits(w, 40, 1) ? "popcount(~%s)" : "popcount(%s)", B(false));
        set_reg(c, d, t);
    } else if (OPM(0x5c38000000000000ull, 0xfff8000000000000ull) || OPM(0x4c38000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3838000000000000ull, 0xfef8000000000000ull)) {  // IMUL
        if (bits(w, 39, 1)) sprintf(t, bits(w, 40, 1) ? "uint(mulhi(int(%s), int(%s)))" : "mulhi(%s, %s)", R(a), B(false));
        else sprintf(t, "(%s * %s)", R(a), B(false));
        set_reg(c, d, t);
    } else if (OPM(0x1f00000000000000ull, 0xff00000000000000ull)) {  // IMUL32I
        sprintf(t, "(%s * 0x%08xu)", R(a), (uint32_t)bits(w, 20, 32));
        set_reg(c, d, t);
    } else if (OPM(0x5ce0000000000000ull, 0xfff8000000000000ull) || OPM(0x4ce0000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x38e0000000000000ull, 0xfef8000000000000ull)) {  // I2I
        int dt = (int)((bits(w, 8, 2)) | (bits(w, 12, 1) << 2)), st = (int)((bits(w, 10, 2)) | (bits(w, 13, 1) << 2));
        int sel = (int)bits(w, 41, 2);
        char src[256];
        const char *bv = B(false);
        int ssz = st & 3;
        bool ssg = st & 4;
        if (ssz == 0) sprintf(src, ssg ? "int(char((%s >> %d) & 0xFFu))" : "int((%s >> %d) & 0xFFu)", bv, sel * 8);
        else if (ssz == 1) sprintf(src, ssg ? "int(short((%s >> %d) & 0xFFFFu))" : "int((%s >> %d) & 0xFFFFu)", bv, sel * 8);
        else sprintf(src, "int(%s)", bv);
        if (bits(w, 49, 1)) { sprintf(u, "abs(%s)", src); strcpy(src, u); }
        if (bits(w, 45, 1)) { sprintf(u, "(-%s)", src); strcpy(src, u); }
        int dsz = dt & 3;
        bool dsg = dt & 4, sat = bits(w, 50, 1);
        if (dsz == 0) sprintf(t, sat ? (dsg ? "uint(clamp(%s, -128, 127))" : "uint(clamp(%s, 0, 255))") : "(uint(%s) & 0xFFu)", src);
        else if (dsz == 1) sprintf(t, sat ? (dsg ? "uint(clamp(%s, -32768, 32767))" : "uint(clamp(%s, 0, 65535))") : "(uint(%s) & 0xFFFFu)", src);
        else sprintf(t, "uint(%s)", src);
        set_reg(c, d, t);
        if (bits(w, 47, 1)) {  // .CC: zero/sign flags of the result
            c->uses_cc = true;
            sp(&c->body, "    { uint ccv = %s; ccz = ccv == 0u; ccs = int(ccv) < 0; }\n", t);
        }
    } else if (OPM(0x5bc0000000000000ull, 0xfff0000000000000ull) || OPM(0x4bc0000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x36c0000000000000ull, 0xfef0000000000000ull) || OPM(0x53c0000000000000ull, 0xfff0000000000000ull)) {  // PRMT
        const char *bv, *cv;
        char cb[256];
        if (OPM(0x53c0000000000000ull, 0xfff0000000000000ull)) { bv = R((int)bits(w, 39, 8)); cv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb); }
        else { bv = B(false); cv = R((int)bits(w, 39, 8)); }
        if (bits(w, 48, 4)) fail(c, "prmt mode");
        sprintf(t, "prmt(%s, %s, %s)", R(a), cv, bv);
        set_reg(c, d, t);
    } else if (OPM(0x5cf8000000000000ull, 0xfff8000000000000ull) || OPM(0x38f8000000000000ull, 0xfef8000000000000ull) ||
               OPM(0x5bf8000000000000ull, 0xfff8000000000000ull) || OPM(0x36f8000000000000ull, 0xfef8000000000000ull)) {  // SHF
        bool right = (w >> 56) == 0x5c || (w >> 57) == (0x38 >> 1);
        const char *sh = ((w >> 60) == 3) ? B(false) : R((int)bits(w, 20, 8));
        const char *hi = R((int)bits(w, 39, 8));
        if (right) sprintf(t, "uint((((ulong(%s) << 32) | ulong(%s)) >> (%s & 31u)))", hi, R(a), sh);
        else sprintf(t, "uint((((ulong(%s) << 32) | ulong(%s)) << (%s & 31u)) >> 32)", hi, R(a), sh);
        set_reg(c, d, t);
    } else if (OPM(0xeed0000000000000ull, 0xfff8000000000000ull) || OPM(0xeed8000000000000ull, 0xfff8000000000000ull)) {  // LDG / STG
        bool store = bits(w, 51, 1);
        bool wide = bits(w, 45, 1);
        int size = (int)bits(w, 48, 3);
        int64_t off = sbits(w, 20, 24);
        c->info->uses_gmem = true;
        char addr[256];
        if (a == RZ) sprintf(addr, "ulong(%lld)", (long long)off);
        else if (wide) sprintf(addr, "((ulong(%s) << 32 | ulong(%s)) + ulong(%lld))", R(a + 1), R(a), (long long)off);
        else sprintf(addr, "(ulong(%s) + ulong(%lld))", R(a), (long long)off);
        sp(&c->body, "    { ulong ga = %s - 0x%llxul; bool ok = ga < 0x%llxul;\n", addr,
           (unsigned long long)maxwell_gmem_base, (unsigned long long)maxwell_gmem_size);
        static const char *const ld_small[] = {"uint(gmem[ga])", "uint(int(char(gmem[ga])))",
                                               "uint(*(device ushort *)(gmem + ga))", "uint(int(*(device short *)(gmem + ga)))"};
        int nw = size == 5 ? 2 : size >= 6 ? 4 : 1;
        if (c->glsl && c->stage == STAGE_COMPUTE) {
            // Compute (Vulkan): the guest heap is host memory across PCIe on a discrete GPU, and a shader storing to
            // it in a loop crawls (the little chain chomps in Madam MeowMeow's house: ~4 ms a dispatch, ~0.07 ms without
            // the heap stores). The dispatch's storage buffers are copied to a device-local buffer (gfast_, address
            // table gmap: exec.c gfast_prepare) and back after it: loads and stores inside them use that copy.
            // Anything outside the table goes to the heap as before.
            c->info->uses_gmem_map = true;
            static const char *const gl_small[] = {
                "(%s >> (uint(ga & 3ul) * 8u)) & 0xFFu", "uint(sx8(%s >> (uint(ga & 3ul) * 8u)))",
                "(%s >> (uint(ga & 2ul) * 8u)) & 0xFFFFu", "uint(sx16(%s >> (uint(ga & 2ul) * 8u)))"};
            sp(&c->body, "      uint fw = ok ? gfind(uint(ga)) : 0xFFFFFFFFu;\n");
            if (!store) {
                if (size < 4) {
                    if (d != RZ) {
                        char fast[160], slow[160];
                        snprintf(fast, sizeof fast, gl_small[size], "gfast_.w[fw]");
                        snprintf(slow, sizeof slow, gl_small[size], "gmem_.w[uint(ga >> 2)]");
                        c->reg_used[d] = 1;
                        sp(&c->body, "      r%d = fw != 0xFFFFFFFFu ? %s : ok ? %s : 0u;\n", d, fast, slow);
                    }
                } else {
                    for (int k = 0; k < nw; k++)
                        if (d != RZ && d + k < RZ) {
                            c->reg_used[d + k] = 1;
                            sp(&c->body, "      r%d = fw != 0xFFFFFFFFu ? gfast_.w[fw + %du] : ok ? gmem_.w[uint(ga >> 2) + %du] : 0u;\n",
                               d + k, k, k);
                        }
                }
            } else {
                c->uses_gmem_store = true;
                c->info->uses_gmem_store = true;
                if (size < 4) {
                    uint32_t m = size < 2 ? 0xFFu : 0xFFFFu;
                    const char *bm = size < 2 ? "3ul" : "2ul";
                    sp(&c->body, "      if (ok) { uint sh = uint(ga & %s) * 8u; uint v = (%s & 0x%xu) << sh;\n", bm, R(d), m);
                    sp(&c->body, "        if (fw != 0xFFFFFFFFu) { atomicAnd(gfast_.w[fw], ~(0x%xu << sh)); atomicOr(gfast_.w[fw], v); }\n", m);
                    sp(&c->body, "        else { atomicAnd(gmem_.w[uint(ga >> 2)], ~(0x%xu << sh)); atomicOr(gmem_.w[uint(ga >> 2)], v); } }\n", m);
                } else {
                    for (int k = 0; k < nw; k++)
                        sp(&c->body, "      if (fw != 0xFFFFFFFFu) gfast_.w[fw + %du] = %s; else if (ok) gmem_.w[uint(ga >> 2) + %du] = %s;\n", k,
                           R(d == RZ ? RZ : d + k), k, R(d == RZ ? RZ : d + k));
                }
            }
        } else if (c->glsl) {  // gmem_.w[]: 32-bit words; sub-word accesses within the containing word
            static const char *const gl_small[] = {
                "(gmem_.w[uint(ga >> 2)] >> (uint(ga & 3ul) * 8u)) & 0xFFu",
                "uint(sx8(gmem_.w[uint(ga >> 2)] >> (uint(ga & 3ul) * 8u)))",
                "(gmem_.w[uint(ga >> 2)] >> (uint(ga & 2ul) * 8u)) & 0xFFFFu",
                "uint(sx16(gmem_.w[uint(ga >> 2)] >> (uint(ga & 2ul) * 8u)))"};
            if (!store) {
                if (size < 4) {
                    if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      if (ok) r%d = %s; else r%d = 0u;\n", d, gl_small[size], d); }
                } else {
                    for (int k = 0; k < nw; k++)
                        if (d != RZ && d + k < RZ) {
                            c->reg_used[d + k] = 1;
                            sp(&c->body, "      if (ok) r%d = gmem_.w[uint(ga >> 2) + %du]; else r%d = 0u;\n", d + k, k, d + k);
                        }
                }
            } else {
                c->uses_gmem_store = true;
                if (size < 4)
                    sp(&c->body, "      if (ok) { uint wi = uint(ga >> 2); uint sh = uint(ga & %s) * 8u; atomicAnd(gmem_.w[wi], ~(0x%xu << sh)); "
                       "atomicOr(gmem_.w[wi], (%s & 0x%xu) << sh); }\n", size < 2 ? "3ul" : "2ul", size < 2 ? 0xFFu : 0xFFFFu, R(d),
                       size < 2 ? 0xFFu : 0xFFFFu);
                else
                    for (int k = 0; k < nw; k++)
                        sp(&c->body, "      if (ok) gmem_.w[uint(ga >> 2) + %du] = %s;\n", k, R(d == RZ ? RZ : d + k));
            }
        } else if (!store) {
            if (size < 4) {
                if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = ok ? %s : 0u;\n", d, ld_small[size]); }
            } else {
                for (int k = 0; k < nw; k++)
                    if (d != RZ && d + k < RZ) { c->reg_used[d + k] = 1; sp(&c->body, "      r%d = ok ? *(device uint *)(gmem + ga + %du) : 0u;\n", d + k, k * 4); }
            }
        } else {
            if (size == 0 || size == 1) sp(&c->body, "      if (ok) gmem[ga] = uchar(%s);\n", R(d));
            else if (size == 2 || size == 3) sp(&c->body, "      if (ok) *(device ushort *)(gmem + ga) = ushort(%s);\n", R(d));
            else
                for (int k = 0; k < nw; k++)
                    sp(&c->body, "      if (ok) *(device uint *)(gmem + ga + %du) = %s;\n", k * 4, R(d == RZ ? RZ : d + k));
        }
        sp(&c->body, "    }\n");
    } else if (emit_half(c, w)) {
    } else if (OPM(0x50f8000000000000ull, 0xfff8000000000000ull)) {  // FSWZADD
        // per quad lane (laneid & 3), 2 bits of the swizzle pick: a+b, b-a, a-b, b
        uint32_t swz = (uint32_t)bits(w, 28, 8);
        if (c->stage != STAGE_FRAGMENT) {
            sprintf(t, "as_type<uint>(%s + %s)", F(R(a)), F(R((int)bits(w, 20, 8))));
        } else {
            c->uses_lane = true;
            sprintf(t, "as_type<uint>(fswzadd(%s, %s, 0x%02xu, lane))", F(R(a)), F(R((int)bits(w, 20, 8))), swz);
        }
        set_reg(c, d, t);
    } else if (OPM(0x5b40000000000000ull, 0xfff0000000000000ull) || OPM(0x4b40000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x3640000000000000ull, 0xfef0000000000000ull) || OPM(0x5340000000000000ull, 0xfff0000000000000ull)) {  // ICMP
        char cmp[512], cb[256], bb[256];
        const char *bv, *cv;
        if (OPM(0x5340000000000000ull, 0xfff0000000000000ull)) {
            bv = R((int)bits(w, 39, 8));
            cv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb);
        } else {
            bv = operand_b(c, w, false, bb);
            cv = R((int)bits(w, 39, 8));
        }
        icmp_expr(cmp, (int)bits(w, 49, 3), cv, "0u", bits(w, 48, 1));
        sprintf(t, "(%s ? %s : %s)", cmp, R(a), bv);
        set_reg(c, d, t);
    } else if (OPM(0xef40000000000000ull, 0xfff8000000000000ull) || OPM(0xef50000000000000ull, 0xfff8000000000000ull) ||
               (c->glsl && c->stage == STAGE_COMPUTE &&
                (OPM(0xef48000000000000ull, 0xfff8000000000000ull) || OPM(0xef58000000000000ull, 0xfff8000000000000ull)))) {
        // LDL / STL: thread-private local memory, modelled as a word array (byte/short accesses within a word).
        // LDS / STS (compute, GLSL): the work group's shared memory, the same way (sub-word stores atomically).
        bool store = bits(w, 52, 1), shared = bits(w, 51, 1);
        int size = (int)bits(w, 48, 3);
        int32_t off = (int32_t)sbits(w, 20, 24);
        const char *mem = shared ? "smem" : "lmem";
        int words = shared ? SMEM_WORDS : LMEM_WORDS;
        if (shared) c->uses_shared = true;
        else c->uses_local = true;
        char addr[128];
        if (a == RZ) sprintf(addr, "%du", off);
        else sprintf(addr, "(%s + %du)", R(a), (uint32_t)off);
        int nw = size == 5 ? 2 : size >= 6 ? 4 : 1;
        sp(&c->body, "    { uint la = %s;\n", addr);
        if (!store) {
            if (size < 4) {
                static const char *const ext[] = {"(v >> sh) & 0xFFu", "uint(int(char((v >> sh) & 0xFFu)))", "(v >> sh) & 0xFFFFu",
                                                  "uint(int(short((v >> sh) & 0xFFFFu)))"};
                if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      uint v = %s[(la >> 2) & %du]; uint sh = (la & 3u) * 8u; r%d = %s;\n", mem, words - 1, d, ext[size]); }
            } else {
                for (int k = 0; k < nw; k++)
                    if (d != RZ && d + k < RZ) { c->reg_used[d + k] = 1; sp(&c->body, "      r%d = %s[((la >> 2) + %du) & %du];\n", d + k, mem, k, words - 1); }
            }
        } else {
            if (size < 4 && shared) {
                uint32_t m = size < 2 ? 0xFFu : 0xFFFFu;
                sp(&c->body, "      uint sh = (la & 3u) * 8u; uint i = (la >> 2) & %du; atomicAnd(smem[i], ~(0x%xu << sh)); atomicOr(smem[i], (%s & 0x%xu) << sh);\n",
                   words - 1, m, R(d), m);
            } else if (size < 4) {
                uint32_t m = size < 2 ? 0xFFu : 0xFFFFu;
                sp(&c->body, "      uint sh = (la & 3u) * 8u; uint i = (la >> 2) & %du; lmem[i] = (lmem[i] & ~(0x%xu << sh)) | ((%s & 0x%xu) << sh);\n",
                   words - 1, m, R(d), m);
            } else {
                for (int k = 0; k < nw; k++)
                    sp(&c->body, "      %s[((la >> 2) + %du) & %du] = %s;\n", mem, k, words - 1, R(d == RZ ? RZ : d + k));
            }
        }
        sp(&c->body, "    }\n");
    } else if (c->glsl && c->stage == STAGE_COMPUTE && OPM(0x50d8000000000000ull, 0xfff8000000000000ull)) {  // VOTE
        int mode = (int)bits(w, 48, 2), pd = (int)bits(w, 45, 3);
        const char *value = P((int)bits(w, 39, 3), bits(w, 42, 1));
        if (mode > 2) { fail(c, "vote mode %d", mode); return; }
        c->uses_vote = true;
        sp(&c->body, "    { uint warp = gl_SubgroupInvocationID >> 5u;\n"
                     "      uint votes = subgroupBallot(%s)[warp];\n", value);
        set_reg(c, d, "votes");
        if (pd != PT) {
            c->pred_used[pd] = 1;
            const char *active = "subgroupBallot(true)[warp]";
            if (mode == 0) sp(&c->body, "      p%d = votes == %s;\n", pd, active);
            if (mode == 1) sp(&c->body, "      p%d = votes != 0u;\n", pd);
            if (mode == 2) sp(&c->body, "      p%d = votes == 0u || votes == %s;\n", pd, active);
        }
        sp(&c->body, "    }\n");
    } else if (OPM(0xef10000000000000ull, 0xfff8000000000000ull)) {  // SHFL
        int mode = (int)bits(w, 30, 2);
        char bb[32];
        const char *bv = bits(w, 28, 1) ? (sprintf(bb, "%uu", (unsigned)bits(w, 20, 5)), bb) : R((int)bits(w, 20, 8));
        int pd = (int)bits(w, 48, 3);
        if (c->stage == STAGE_VERTEX) {
            set_reg(c, d, R(a));  // no SIMD-group functions in vertex functions: lane-local value
        } else if (c->glsl && c->stage == STAGE_COMPUTE) {
            char cb[32];
            const char *cv = bits(w, 29, 1) ? (snprintf(cb, sizeof cb, "%uu", (unsigned)bits(w, 34, 13)), cb)
                                           : R((int)bits(w, 39, 8));
            sp(&c->body, "    { uint current = gl_SubgroupInvocationID & 31u;\n"
                         "      uint delta = %s & 31u;\n"
                         "      uint mask = (%s >> 8u) & 31u;\n"
                         "      uint low = current & mask;\n", bv, cv);
            if (mode == 1) {
                sp(&c->body, "      uint target = current - delta;\n"
                             "      bool valid = current >= delta && target >= low;\n");
            } else {
                static const char *const targets[] = {"(delta & ~mask) | low", "", "current + delta", "current ^ delta"};
                sp(&c->body, "      uint high = (%s & 31u & ~mask) | low;\n"
                             "      uint target = %s;\n"
                             "      bool valid = target <= high;\n", cv, targets[mode]);
            }
            sp(&c->body, "      uint shuffled = subgroupShuffle(%s, valid ? ((gl_SubgroupInvocationID & ~31u) | target) : gl_SubgroupInvocationID);\n", R(a));
            set_reg(c, d, "shuffled");
            if (pd != PT) { c->pred_used[pd] = 1; sp(&c->body, "      p%d = valid;\n", pd); }
            sp(&c->body, "    }\n");
            if (guarded) sp(&c->body, "  }\n");
            return;
        } else if (c->glsl) {  // a quad xor (lane mask < 4) is the subgroup xor within the quad
            static const char *const fn[] = {"subgroupShuffle", "subgroupShuffleUp", "subgroupShuffleDown", "subgroupShuffleXor"};
            sprintf(t, "%s(%s, uint(%s))", fn[mode], R(a), bv);
            set_reg(c, d, t);
        } else if (mode == 3) {
            bool quad = bits(w, 28, 1) && bits(w, 20, 5) < 4;
            sprintf(t, quad ? "quad_shuffle_xor(%s, ushort(%s))" : "simd_shuffle_xor(%s, ushort(%s))", R(a), bv);
            set_reg(c, d, t);
        } else {
            static const char *const fn[] = {"simd_shuffle", "simd_shuffle_up", "simd_shuffle_down"};
            sprintf(t, "%s(%s, ushort(%s))", fn[mode], R(a), bv);
            set_reg(c, d, t);
        }
        if (pd != PT) { c->pred_used[pd] = 1; sp(&c->body, "    p%d = true;\n", pd); }
    } else if (OPM(0x38f0000000000000ull, 0xfef8000000000000ull) || OPM(0x5cf0000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x4cf0000000000000ull, 0xfff8000000000000ull)) {  // R2P
        if (bits(w, 40, 1)) { fail(c, "r2p cc"); }
        int shift = (int)bits(w, 41, 2) * 8;
        const char *mask = B(false);
        for (int i = 0; i < 7; i++) {
            c->pred_used[i] = 1;
            sp(&c->body, c->glsl ? "    if (((%s >> %du) & 1u) != 0u) p%d = ((%s >> %du) & 1u) != 0u;\n"
                                 : "    if ((%s >> %du) & 1u) p%d = ((%s >> %du) & 1u) != 0u;\n", mask, i, i, R(a), shift + i);
        }
    } else if (OPM(0x38e8000000000000ull, 0xfef8000000000000ull) || OPM(0x5ce8000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x4ce8000000000000ull, 0xfff8000000000000ull)) {  // P2R
        int shift = (int)bits(w, 41, 2) * 8;
        const char *mask = B(false);
        if (bits(w, 40, 1)) {  // .CC: the flags Z, S, C, O as bits 0-3 (overflow isn't tracked: 0)
            c->uses_cc = true;
            sp(&c->body, "    { uint pr = (ccz ? 1u : 0u) | (ccs ? 2u : 0u) | ((cc & 1u) << 2);\n");
            sp(&c->body, "      uint m = (%s & 0xFu) << %du;\n", mask, shift);
            if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = (%s & ~m) | ((pr << %du) & m);\n", d, R(a), shift); }
            sp(&c->body, "    }\n");
            goto p2r_done;
        }
        sp(&c->body, "    { uint pr = 0u;\n");
        for (int i = 0; i < 7; i++) { c->pred_used[i] = 1; sp(&c->body, "      pr |= (p%d ? 1u : 0u) << %du;\n", i, i); }
        sp(&c->body, "      uint m = (%s & 0x7Fu) << %du;\n", mask, shift);
        if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = (%s & ~m) | ((pr << %du) & m);\n", d, R(a), shift); }
        sp(&c->body, "    }\n");
    p2r_done:;
    } else if (OPM(0xe250000000000000ull, 0xfff0000000000020ull)) {  // BRX reg + imm (relative)
        // computed targets can name a scheduling word; execution continues at the next slot (as for BRA)
        const BrxTab *tb = NULL;
        for (int b = 0; b < c->nbrx; b++) if (c->brx_tab[b].at == pc / 8) tb = &c->brx_tab[b];
        if (tb) {  // (bounded, brx_table: one of its targets' blocks; another value exits, as no case matched it before)
            sp(&c->body, "    { uint t = %uu + %s + 0x%08xu; if (((t >> 3) & 3u) == 0u) t += 8u; pc =", pc + 8, R(a),
               (uint32_t)sbits(w, 20, 24));
            for (int e = 0; e < tb->n; e++) sp(&c->body, " t == %uu ? %uu :", tb->t[e], blk(c, tb->t[e]));
            sp(&c->body, " 0xFFFFFFFFu; %s }\n", jump_end);
        } else
        sp(&c->body, "    { uint t = %uu + %s + 0x%08xu; if (((t >> 3) & 3u) == 0u) t += 8u; pc = t; %s }\n", pc + 8, R(a),
           (uint32_t)sbits(w, 20, 24), jump_end);
    } else if (OPM(0x50a0000000000000ull, 0xfff8000000000000ull)) {  // CSETP (zero/sign flags only)
        int test = (int)bits(w, 8, 5);
        const char *cond;
        switch (test) {
        case 0: cond = "false"; break;
        case 15: cond = "true"; break;
        case 2: case 10: cond = "ccz"; break;
        case 5: case 13: cond = "!ccz"; break;
        case 1: case 9: cond = "ccs"; break;
        case 6: case 14: cond = "!ccs"; break;
        case 4: case 12: cond = "(!ccz && !ccs)"; break;
        case 3: case 11: cond = "(ccz || ccs)"; break;
        default: cond = "false"; fail(c, "csetp test %d", test);
        }
        c->uses_cc = true;
        int p = (int)bits(w, 3, 3), q = (int)bits(w, 0, 3), bo = (int)bits(w, 45, 2);
        const char *pc_ = P((int)bits(w, 39, 3), bits(w, 42, 1));
        sp(&c->body, "    { bool cmp = %s; bool pp = %s;\n", cond, pc_);
        if (p != PT) { c->pred_used[p] = 1; sp(&c->body, "      p%d = cmp %s pp;\n", p, bool_op(bo)); }
        if (q != PT) { c->pred_used[q] = 1; sp(&c->body, "      p%d = !cmp %s pp;\n", q, bool_op(bo)); }
        sp(&c->body, "    }\n");
    } else if (OPM(0x5098000000000000ull, 0xfff8000000000000ull)) {  // CSET
        fail(c, "cset");
    } else if (OPM(0xf0a8000000000000ull, 0xfff8000000000000ull)) {  // BAR
        c->uses_workgroup_barrier = true;
        if (!c->glsl) sp(&c->body, "    threadgroup_barrier(mem_flags::mem_threadgroup);\n");
        else if (c->stage == STAGE_COMPUTE) sp(&c->body, "    barrier();\n");
        else sp(&c->body, "    /* bar */\n");  // GLSL barrier() is compute / tessellation only
    } else {
        fail(c, "unknown instruction %016llx at %#x", (unsigned long long)w, pc);
    }
    (void)op13;
    if (guarded) sp(&c->body, "  }\n");
}

// ------------------------------------------------------------------ program assembly
static bool is_branch_target_op(uint64_t w) {
    return ((w & 0xfff0000000000020ull) == 0xe240000000000000ull);
}

// ------------------------------------------------------------------ GLSL output
static bool id_start(char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_'; }
static bool id_char(char ch) { return id_start(ch) || (ch >= '0' && ch <= '9'); }

// MSL-spelled instruction body -> GLSL (token-aware; comments and numbers are copied as they are).
static void glsl_rewrite(Ctx *c, Str *o, const char *src) {
    static const char *const map[][2] = {
        {"float2", "vec2"}, {"float3", "vec3"}, {"float4", "vec4"}, {"int2", "ivec2"}, {"int3", "ivec3"},
        {"int4", "ivec4"}, {"uint2", "uvec2"}, {"uint3", "uvec3"}, {"uint4", "uvec4"}, {"bool2", "bvec2"},
        {"ulong", "uint64_t"}, {"rsqrt", "inversesqrt"}, {"rint", "roundEven"}, {"front_facing", "gl_FrontFacing"},
        {"point_coord", "gl_PointCoord"}, {"lane", "gl_SubgroupInvocationID"}, {"vid", "uint(gl_VertexIndex)"},
        {"iid", "uint(gl_InstanceIndex)"},
    };
    const char *p = src;
    while (*p) {
        if (p[0] == '/' && p[1] == '*') {
            const char *e = strstr(p + 2, "*/");
            e = e ? e + 2 : p + strlen(p);
            sp(o, "%.*s", (int)(e - p), p);
            p = e;
            continue;
        }
        if (p[0] == '/' && p[1] == '/') {
            const char *e = strchr(p, '\n');
            if (!e) e = p + strlen(p);
            sp(o, "%.*s", (int)(e - p), p);
            p = e;
            continue;
        }
        if (*p >= '0' && *p <= '9') {  // number (0x..u, 1.0f, ...)
            const char *e = p;
            while (id_char(*e) || *e == '.') e++;
            sp(o, "%.*s", (int)(e - p), p);
            p = e;
            continue;
        }
        if (!id_start(*p)) { sp(o, "%c", *p); p++; continue; }
        const char *e = p;
        while (id_char(*e)) e++;
        int n = (int)(e - p);
        char id[64];
        if (n >= (int)sizeof id || (p > src && p[-1] == '.')) {  // member / swizzle
            sp(o, "%.*s", n, p);
            p = e;
            continue;
        }
        memcpy(id, p, n);
        id[n] = 0;
        p = e;
        if (!strcmp(id, "textureQueryLevels") && p[0] == '(' && p[1] == 't') {
            char *end;
            unsigned long slot = strtoul(p + 2, &end, 10);
            if (end != p + 2 && *end == ')' && slot < (unsigned long)c->info->ntex &&
                c->info->tex[slot].type == TEXTYPE_2D_MS) {
                sp(o, "1");
                p = end + 1;
                continue;
            }
        }
        if (!strcmp(id, "as_type") && *p == '<') {
            const char *gt = strchr(p, '>');
            if (!gt) { fail(c, "glsl: bad as_type"); return; }
            int tn = (int)(gt - p - 1);
            if (tn == 5 && !strncmp(p + 1, "float", 5)) sp(o, "as_f");
            else if (tn == 4 && !strncmp(p + 1, "uint", 4)) sp(o, "as_u");
            else if (tn == 3 && !strncmp(p + 1, "int", 3)) sp(o, "as_i");
            else if (tn == 5 && !strncmp(p + 1, "half2", 5)) sp(o, "unpack_h2");
            else { fail(c, "glsl: as_type<%.*s>", tn, p + 1); return; }
            p = gt + 1;
            continue;
        }
        if ((!strcmp(id, "in") || !strcmp(id, "out")) && *p == '.') {  // stage I/O struct members
            const char *m = p + 1, *me = m;
            while (id_char(*me)) me++;
            char mem[32];
            snprintf(mem, sizeof mem, "%.*s", (int)(me - m), m);
            if (!strcmp(mem, "pos")) sp(o, c->stage == STAGE_FRAGMENT ? "gl_FragCoord" : "gl_Position");
            else if (!strcmp(mem, "psize")) sp(o, "gl_PointSize");
            else sp(o, "%s", mem);  // a<i> (vertex input), v<i> (varying)
            p = me;
            continue;
        }
        if ((!strcmp(id, "char") || !strcmp(id, "short")) && *p == '(') { sp(o, id[0] == 'c' ? "sx8" : "sx16"); continue; }
        if (!strcmp(id, "tid") || !strcmp(id, "ctaid")) {
            if (c->stage == STAGE_COMPUTE && c->key->split_compute_x) {
                sp(o, id[0] == 't' ?
                   "uvec3(gl_LocalInvocationID.x + (gl_WorkGroupID.x %% 3u) * 512u, gl_LocalInvocationID.yz)" :
                   "uvec3(gl_WorkGroupID.x / 3u, gl_WorkGroupID.yz)");
            } else sp(o, c->stage != STAGE_COMPUTE ? "uvec3(0u)" : id[0] == 't' ? "gl_LocalInvocationID" : "gl_WorkGroupID");
            continue;
        }
        if (id[0] == 'r' && n > 1 && n < 6) {  // registers beyond r255 (RZ) come from out-of-range encodings
            bool num = true;
            for (int i = 1; i < n; i++) num = num && id[i] >= '0' && id[i] <= '9';
            if (num && atoi(id + 1) > 255) { fail(c, "register %s out of range", id); return; }
        }
        const char *rep = id;
        for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
            if (!strcmp(id, map[i][0])) { rep = map[i][1]; break; }
        sp(o, "%s", rep);
    }
}

static const char glsl_prelude[] =
    "#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require\n"
    "#extension GL_KHR_shader_subgroup_basic : require\n"
    "#extension GL_KHR_shader_subgroup_shuffle : require\n"
    "#extension GL_KHR_shader_subgroup_shuffle_relative : require\n"
    "#extension GL_EXT_texture_shadow_lod : require\n"
    "#define cbr(cb, off) cb[min((off) >> 4, uint(cb.length() - 1))][((off) >> 2) & 3u]\n"
    "uint as_u(float x) { return floatBitsToUint(x); }\n"
    "uint as_u(uint x) { return x; }\n"
    "uint as_u(int x) { return uint(x); }\n"
    "float as_f(uint x) { return uintBitsToFloat(x); }\n"
    "float as_f(int x) { return intBitsToFloat(x); }\n"
    "float as_f(float x) { return x; }\n"
    "int as_i(uint x) { return int(x); }\n"
    "int as_i(float x) { return floatBitsToInt(x); }\n"
    "int sx8(uint v) { return bitfieldExtract(int(v), 0, 8); }\n"
    "int sx8(int v) { return bitfieldExtract(v, 0, 8); }\n"
    "int sx16(uint v) { return bitfieldExtract(int(v), 0, 16); }\n"
    "int sx16(int v) { return bitfieldExtract(v, 0, 16); }\n"
    // MSL semantics: saturate(NaN) = 0, fmin/fmax return the non-NaN operand
    "float saturate(float x) { return isnan(x) ? 0.0f : clamp(x, 0.0f, 1.0f); }\n"
    "vec2 saturate(vec2 x) { return vec2(saturate(x.x), saturate(x.y)); }\n"
    "float fmin(float a, float b) { return isnan(a) ? b : (isnan(b) ? a : min(a, b)); }\n"
    "float fmax(float a, float b) { return isnan(a) ? b : (isnan(b) ? a : max(a, b)); }\n"
    "uint clz(uint v) { return v == 0u ? 32u : uint(31 - findMSB(v)); }\n"
    "uint popcount(uint v) { return uint(bitCount(v)); }\n"
    "uint mulhi(uint a, uint b) { uint hi, lo; umulExtended(a, b, hi, lo); return hi; }\n"
    "int mulhi(int a, int b) { int hi, lo; imulExtended(a, b, hi, lo); return hi; }\n"
    "uint bfe_u(uint v, uint ctl) { uint pos = ctl & 0xFFu, len = (ctl >> 8) & 0xFFu; if (len == 0u) return 0u; if (pos >= 32u) return 0u; return bitfieldExtract(v, int(pos), int(min(len, 32u - pos))); }\n"
    "uint bfe_s(uint v, uint ctl) { uint pos = ctl & 0xFFu, len = (ctl >> 8) & 0xFFu; if (len == 0u) return 0u; if (pos >= 32u) return (int(v) < 0) ? 0xFFFFFFFFu : 0u; return uint(bitfieldExtract(int(v), int(pos), int(min(len, 32u - pos)))); }\n"
    "uint bfi(uint ins, uint ctl, uint base) { uint pos = ctl & 0xFFu, len = (ctl >> 8) & 0xFFu; if (len == 0u || pos >= 32u) return base; return bitfieldInsert(base, ins, int(pos), int(min(len, 32u - pos))); }\n"
    "float fswzadd(float a, float b, uint swz, uint lane) { uint m = (swz >> ((lane & 3u) * 2u)) & 3u; float ma = m == 1u ? -1.0f : (m == 3u ? 0.0f : 1.0f); float mb = m == 2u ? -1.0f : 1.0f; return a * ma + b * mb; }\n"
    "uvec2 rsc(uvec2 c, vec4 s) { return (s.x == 1.0f && s.y == 1.0f) ? c : uvec2(floor((vec2(c) + 0.5f) * s.xy)); }\n"
    // half -> float by bits, not unpackHalf2x16: NVIDIA's driver recognises unpacked halves and runs some of the
    // fp32 math after them in native fp16, differently per shader, so a depth pre-pass and its colour pass (EQUAL
    // test) placed wind-animated foliage apart: black slashes / flicker (tools: notes/PLAN.md 2026-10-08)
    "float h2f(uint h) { uint s = (h & 0x8000u) << 16, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;"
    " if (e == 0u) { float d = float(m) * 5.9604644775390625e-8; return s != 0u ? -d : d; }"
    " if (e == 31u) return uintBitsToFloat(s | 0x7F800000u | (m << 13));"
    " return uintBitsToFloat(s | ((e + 112u) << 23) | (m << 13)); }\n"
    "vec2 unpack_h2(uint v) { return vec2(h2f(v & 0xFFFFu), h2f(v >> 16)); }\n"
    "vec2 hx(uint v, uint swz) { if (swz == 1u) return vec2(uintBitsToFloat(v)); vec2 h = unpack_h2(v); return swz == 2u ? h.xx : (swz == 3u ? h.yy : h); }\n"
    "uint hpack(vec2 r, uint merge, uint old) { if (merge == 1u) return floatBitsToUint(r.x); uint lo = packHalf2x16(vec2(r.x, 0.0f)), hi = packHalf2x16(vec2(r.y, 0.0f)); if (merge == 2u) return (old & 0xFFFF0000u) | lo; if (merge == 3u) return (old & 0xFFFFu) | (hi << 16); return lo | (hi << 16); }\n"
    "uint prmt(uint a, uint b, uint sel) { uint r = 0u; for (uint i = 0u; i < 4u; i++) { uint s = (sel >> (i * 4u)) & 7u; uint bt = s < 4u ? (a >> (s * 8u)) & 0xFFu : (b >> ((s - 4u) * 8u)) & 0xFFu; r |= bt << (i * 8u); } return r; }\n";

static const char *glsl_sampler_type(const ShaderTexture *t) {
    if (t->type == TEXTYPE_2D_MS) return "sampler2DMS";
    static const char *const names[][2] = {
        {"sampler1D", "sampler1DShadow"}, {"sampler2D", "sampler2DShadow"}, {"sampler3D", "sampler3D"},
        {"samplerCube", "samplerCubeShadow"}, {"sampler2DArray", "sampler2DArrayShadow"},
        {"samplerCubeArray", "samplerCubeArrayShadow"}, {"sampler1DArray", "sampler1DArrayShadow"}};
    int ty = t->type <= TEXTYPE_1D_ARRAY ? t->type : TEXTYPE_2D;
    return names[ty][t->shadow ? 1 : 0];
}

// Debug (CTOAD_VS_HACK bit 2): every vec4 texture read in the body becomes vec4(1.0f).
static void strip_texture_reads(Str *body) {
    static const char *const fn[] = {"textureLodOffset(", "textureGradOffset(", "textureGatherOffset(", "texelFetchOffset(",
                                     "textureOffset(", "textureLod(", "textureGrad(", "textureGather(", "texelFetch(",
                                     "texture("};
    if (!body->buf) return;
    Str o = {0};
    const char *p = body->buf;
    while (*p) {
        int hit = -1;
        for (int i = 0; i < (int)(sizeof fn / sizeof *fn) && hit < 0; i++)
            if (!strncmp(p, fn[i], strlen(fn[i])) && (p == body->buf || !(isalnum((unsigned char)p[-1]) || p[-1] == '_')))
                hit = i;
        if (hit < 0) { sp(&o, "%c", *p++); continue; }
        const char *q = p + strlen(fn[hit]);
        for (int depth = 1; *q && depth; q++) depth += *q == '(' ? 1 : *q == ')' ? -1 : 0;
        sp(&o, "vec4(1.0f)");
        p = q;
    }
    free(body->buf);
    *body = o;
}

// Declarations + entry point around the (rewritten) body; mirrors the MSL assembly in maxwell_translate.
static ShaderInfo *glsl_finish(Ctx *c, bool any_branch, bool dbg) {
    ShaderInfo *info = c->info;
    const ShaderKey *key = c->key;
    int stage = c->stage;
    Str body = {0};
    if (key->split_compute_x && (c->uses_shared || c->uses_workgroup_barrier))
        fail(c, "cannot split a compute workgroup using shared memory or a barrier");
    glsl_rewrite(c, &body, c->body.buf ? c->body.buf : "");
    if (info->uses_gmem && (info->cbuf_mask & (1u << GMEM_BUFFER_INDEX))) fail(c, "cbuf %d clashes with gmem", GMEM_BUFFER_INDEX);
    if (info->cbuf_mask >> 18) fail(c, "cbuf index out of range");
    for (int i = 0; i < info->ntex; i++)
        if (info->tex[i].shadow && info->tex[i].type == TEXTYPE_3D) fail(c, "3d shadow texture");
    if (c->fail) { free(body.buf); free(c->body.buf); free(c); return info; }
    int set = stage == STAGE_FRAGMENT ? 1 : 0;
    Str s = {0};
    sp(&s, "#version 460\n");
    if (c->uses_vote) sp(&s, "#extension GL_KHR_shader_subgroup_ballot : require\n");
    sp(&s, "%s", glsl_prelude);
    for (int i = 0; i < 18; i++) {
        if (!(info->cbuf_mask & (1u << i))) continue;
        uint32_t n = info->cbuf_size[i] / 16;
        if (c->cbuf_need[i] > n) n = c->cbuf_need[i];
        if ((info->cbuf_dynamic & (1u << i)) && n < 4096) n = 4096;
        if (!n) n = 1;
        sp(&s, "layout(std140, set = %d, binding = %d) uniform CB%d { uvec4 cb%d[%u]; };\n", set, i, i, i, n);
    }
    if (info->uses_gmem)
        sp(&s, "layout(std430, set = %d, binding = %d) %sbuffer GMem { uint w[]; } gmem_;\n", set, GMEM_BUFFER_INDEX,
           c->uses_gmem_store ? "" : "readonly ");
    if (info->uses_gmem_map) {  // (compute) the dispatch's storage buffers, device-local: gmap[i] = heap offset, size, word
        sp(&s, "layout(std140, set = %d, binding = %d) uniform GMap { uvec4 gmap[%d]; };\n", set, GMAP_BUFFER_INDEX, GMAP_MAX + 1);
        sp(&s, "layout(std430, set = %d, binding = %d) %sbuffer GFast { uint w[]; } gfast_;\n", set, GFAST_BUFFER_INDEX,
           c->uses_gmem_store ? "" : "readonly ");
        sp(&s, "uint gfind(uint g) { uint n = gmap[%d].x; for (uint i = 0u; i < n; i++) { uint o = g - gmap[i].x; "
               "if (g >= gmap[i].x && o < gmap[i].y) return gmap[i].z + (o >> 2); } return 0xFFFFFFFFu; }\n", GMAP_MAX);
    }
    if (c->uses_rscale && stage != STAGE_VERTEX) {
        sp(&s, "layout(std140, set = %d, binding = 18) uniform RScale { vec4 rscale[%d]; };\n", set,
           key && key->flip_x ? 66 : 65);  // ([65]: mirror mode's render target width)
        info->uses_rscale = true;
    }
    if (c->bloom_prefilter) {
        // Pair adjacent texels with linear sampling, weighting each by its coverage in the bright-pass pixel.
        // Evenly spaced taps left uneven weights on the HDR texel grid, making tiny lights pulse during pans.
        // The area averaged is what the game's one bilinear tap covers at its own resolution: 2x2 of its texels (the
        // tap sits on the corner between them), so at 1.6x 3.2x3.2 of ours. Averaging the bright-pass pixel's whole
        // footprint (16x16 game texels), as before, fed every small bright detail into the glow - the lens flare's
        // dotted ghosts, sand sparkles, the sun's edge: a wide halo and square glow blocks that the Switch (and an
        // emulator at 3x) don't have. CTOAD_BLOOM_TAP=<game texels> (tests; 0 = the whole footprint, as before).
        {
            const char *e = getenv("CTOAD_BLOOM_TAP");
            float tap = e ? (float)atof(e) : 2.0f;
            sp(&s, "const float BLOOM_TAP = %.3f;\n", tap);
        }
        sp(&s, "vec2 bloomPair(float p, float lo, float hi) {\n"
               "    float a = clamp(min(hi, p + 1.0) - max(lo, p), 0.0, 1.0);\n"
               "    float b = clamp(min(hi, p + 2.0) - max(lo, p + 1.0), 0.0, 1.0);\n"
               "    return vec2(p + 0.5 + b / (a + b), a + b);\n"
               "}\n"
               "vec4 bloomSample(sampler2D src, vec2 uv, float lod, vec2 scale) {\n"
               "    if (all(lessThanEqual(scale, vec2(1.0)))) return textureLod(src, uv, lod);\n"
               "    vec2 size = vec2(textureSize(src, int(lod)));\n"
               "    vec2 footprint = fwidth(uv) * size;\n"
               "    if (any(lessThanEqual(footprint, vec2(0.0)))) return textureLod(src, uv, lod);\n"
               "    if (BLOOM_TAP > 0.0) footprint = min(footprint, BLOOM_TAP * scale);\n"
               "    vec2 lo = uv * size - 0.5 * footprint, hi = lo + footprint;\n"
               "    ivec2 first = ivec2(floor(lo)), end = ivec2(ceil(hi));\n"
               "    vec4 color = vec4(0.0);\n"
               "    for (int y = first.y; y < end.y; y += 2) {\n"
               "        vec2 ty = bloomPair(float(y), lo.y, hi.y);\n"
               "        for (int x = first.x; x < end.x; x += 2) {\n"
               "            vec2 tx = bloomPair(float(x), lo.x, hi.x);\n"
               "            color += textureLod(src, vec2(tx.x, ty.x) / size, lod) * (tx.y * ty.y);\n"
               "        }\n"
               "    }\n"
               "    return color / (footprint.x * footprint.y);\n"
               "}\n");
    }
    if (c->shadow_sharp) {
        // Shadow quality High / Ultra (key->shadow_sharp): one shadow-map compare becomes the average of 16 (each the hardware's
        // 2x2 compare) on a small disc - SHARP_R game texels across its radius, times the map's enlargement - turned per
        // pixel: the map's texel steps become a fine gradient, the edge stays defined
        {
            const char *e = getenv("CTOAD_SHARP_RADIUS");
            sp(&s, "const float SHARP_R = %.3f;\n", e ? (float)atof(e) : 1.0f);
        }
        sp(&s, "const vec2 SHARP_DISC[16] = vec2[16](vec2(-0.942, -0.399), vec2(0.946, -0.769), vec2(-0.094, -0.929),\n"
               "    vec2(0.345, 0.294), vec2(-0.916, 0.458), vec2(-0.815, -0.879), vec2(-0.383, 0.277), vec2(0.975, 0.756),\n"
               "    vec2(0.443, -0.975), vec2(0.537, -0.474), vec2(-0.265, -0.419), vec2(0.792, 0.191), vec2(-0.242, 0.997),\n"
               "    vec2(-0.814, 0.914), vec2(0.200, 0.786), vec2(0.144, -0.141));\n"
               "float sharpShadow(sampler2DShadow src, vec3 p, vec4 rs) {\n"
               "    vec2 texel = 1.0 / vec2(textureSize(src, 0));\n"
               "    float a = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))) * 6.2831853;\n"
               "    float r = SHARP_R * max(rs.x, 1.0) * 0.75, cs = cos(a), sn = sin(a);\n"
               "    float sum = 0.0;\n"
               "    for (int i = 0; i < 16; i++) {\n"
               "        vec2 o = SHARP_DISC[i];\n"
               "        o = vec2(o.x * cs - o.y * sn, o.x * sn + o.y * cs) * r * texel;\n"
               "        sum += texture(src, vec3(p.xy + o, p.z));\n"
               "    }\n"
               "    return sum * 0.0625;\n"
               "}\n");
    }
    if (c->soft_shadow) {
        // Shadow edges Soft: one shadow-map compare becomes the average of 8 (each itself the hardware's 2x2 compare)
        // on a disc 4 game texels across - times the map's own enlargement (Shadow quality: rs.x), so the softness
        // is the same in the world at every quality - turned per pixel to break up the pattern. Edges fade over a
        // few texels instead of stepping.
        {   // CTOAD_SOFT_RADIUS=<game texels> (tests): the disc's radius
            const char *e = getenv("CTOAD_SOFT_RADIUS");
            sp(&s, "const float SOFT_R = %.3f;\n", e ? (float)atof(e) : 2.0f);
        }
        sp(&s, "const vec2 SOFT_DISC[8] = vec2[8](vec2(-0.613, 0.617), vec2(0.170, -0.040), vec2(-0.299, 0.792),\n"
               "    vec2(0.645, 0.493), vec2(-0.651, 0.718), vec2(0.421, 0.027), vec2(-0.818, -0.410), vec2(0.020, -0.931));\n"
               "float softRot() { return fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))) * 6.2831853; }\n"
               "float softShadow(sampler2DShadow src, vec3 p, vec4 rs) {\n"
               "    vec2 texel = 1.0 / vec2(textureSize(src, 0));\n"
               "    float r = SOFT_R * max(rs.x, 1.0), a = softRot(), cs = cos(a), sn = sin(a);\n"
               "    float sum = 0.0;\n"
               "    for (int i = 0; i < 8; i++) {\n"
               "        vec2 o = SOFT_DISC[i];\n"
               "        o = vec2(o.x * cs - o.y * sn, o.x * sn + o.y * cs) * r * texel;\n"
               "        sum += texture(src, vec3(p.xy + o, p.z));\n"
               "    }\n"
               "    return sum * 0.125;\n"
               "}\n"
               "float softShadowA(sampler2DArrayShadow src, vec4 p, vec4 rs) {\n"
               "    vec2 texel = 1.0 / vec2(textureSize(src, 0).xy);\n"
               "    float r = SOFT_R * max(rs.x, 1.0), a = softRot(), cs = cos(a), sn = sin(a);\n"
               "    float sum = 0.0;\n"
               "    for (int i = 0; i < 8; i++) {\n"
               "        vec2 o = SOFT_DISC[i];\n"
               "        o = vec2(o.x * cs - o.y * sn, o.x * sn + o.y * cs) * r * texel;\n"
               "        sum += texture(src, vec4(p.xy + o, p.z, p.w));\n"
               "    }\n"
               "    return sum * 0.125;\n"
               "}\n");
    }
    if (c->glow_chain) {
        // (#102) The glow chain drawn larger than the game's: a read of a texture rs.xy times the game's size covers
        // the area of one game texel - a box rs wide around the point, at the level asked for, from bilinear taps on
        // texel pairs - instead of one bilinear tap, whose spacing was the game's texels: its blur keeps its shape and
        // reach, now computed per output pixel. rs <= 1 (not enlarged): one tap as the game's.
        sp(&s, "vec2 glowPair(float p, float lo, float hi) {\n"
               "    float a = clamp(min(hi, p + 1.0) - max(lo, p), 0.0, 1.0);\n"
               "    float b = clamp(min(hi, p + 2.0) - max(lo, p + 1.0), 0.0, 1.0);\n"
               "    return vec2(p + 0.5 + b / max(a + b, 1e-6), a + b);\n"
               "}\n"
               "vec4 glowTap(sampler2D src, vec2 uv, float lod, vec4 rs) {\n"
               "    vec2 k = rs.xy;\n"
               "    if (all(lessThanEqual(k, vec2(1.01)))) return textureLod(src, uv, lod);\n"
               "    vec2 size = vec2(textureSize(src, int(lod)));\n"
               "    vec2 lo = uv * size - 0.5 * k, hi = lo + k;\n"
               "    ivec2 first = ivec2(floor(lo)), end = ivec2(ceil(hi));\n"
               "    vec4 color = vec4(0.0);\n"
               "    float wsum = 0.0;\n"
               "    for (int y = first.y; y < end.y; y += 2) {\n"
               "        vec2 ty = glowPair(float(y), lo.y, hi.y);\n"
               "        for (int x = first.x; x < end.x; x += 2) {\n"
               "            vec2 tx = glowPair(float(x), lo.x, hi.x);\n"
               "            float w = tx.y * ty.y;\n"
               "            if (w > 0.0) { color += textureLod(src, vec2(tx.x, ty.x) / size, lod) * w; wsum += w; }\n"
               "        }\n"
               "    }\n"
               "    return wsum > 0.0 ? color / wsum : textureLod(src, uv, lod);\n"
               "}\n");
    }
    if (c->bloom_smooth) {
        // The HDR composite's inputs, as the draw steers each one (exec.c draw_, rscale[slot].z): 0 read as the game
        // reads it (the scene, its blurred copy, the exposure, a lens texture), 1 the glow image enlarged with a cubic
        // B-spline - four bilinear taps - instead of one bilinear tap, whose steps showed as blocks around bright sky
        // (Bloom quality High, #102), 2 the glow left out (Bloom quality Off). The game has a dozen versions of this
        // shader (kingdoms, the camera turning), the glow at any of their inputs: the draw finds it by its size.
        sp(&s, "vec4 bloomUp(sampler2D src, vec2 uv, float lod, vec4 rs) {\n"
               "    vec2 size = vec2(textureSize(src, int(lod)));\n"
               "    float q = rs.z;\n"
               "    if (q < 0.5 || size.x > 480.0) return textureLod(src, uv, lod);\n"
               "    if (q > 1.5) return vec4(0.0);\n"  // (z = 2, tests: the glow left out - what is glow and what isn't)
               "    vec2 p = uv * size - 0.5, i = floor(p), f = p - i, f2 = f * f, f3 = f2 * f;\n"
               "    vec2 w0 = (1.0 - 3.0 * f + 3.0 * f2 - f3) / 6.0, w1 = (4.0 - 6.0 * f2 + 3.0 * f3) / 6.0;\n"
               "    vec2 w2 = (1.0 + 3.0 * f + 3.0 * f2 - 3.0 * f3) / 6.0, w3 = f3 / 6.0;\n"
               "    vec2 g0 = w0 + w1, g1 = w2 + w3;\n"
               "    vec2 a = (i - 0.5 + w1 / g0) / size, b = (i + 1.5 + w3 / g1) / size;\n"
               "    return g0.y * (g0.x * textureLod(src, a, lod) + g1.x * textureLod(src, vec2(b.x, a.y), lod)) +\n"
               "           g1.y * (g0.x * textureLod(src, vec2(a.x, b.y), lod) + g1.x * textureLod(src, b, lod));\n"
               "}\n");
    }
    if (c->hud_smooth) {
        // HUD quality High (settings hud_quality; the draws of the game's layouts get this variant: key->hud_filter,
        // rscale[slot].z = the strength). The HUD's pictures and font glyphs are made for 720 lines; on a larger screen
        // one bilinear tap enlarges them: soft, with a wobble along curves. Here an enlarged texture (under 0.8 texels a
        // pixel) is read in two steps:
        //  1. where the edge is: the 4x4 texels around the point as a cubic B-spline (smooth first and second
        //     derivatives; colour times alpha, and alpha). The edge's direction n is the main axis of the channels'
        //     gradients; along it, -g''/g' x the blur's variance is how far the point is from the middle of the edge.
        //  2. the texture is read with a Catmull-Rom cubic (kept between the four nearest texels: no ringing) at a
        //     point moved away from the middle of the edge by (scale - 1) x strength x that distance (at most 1.5 x: a
        //     glyph drawn very large got lumpy beyond): the edge becomes as many times narrower, along a smooth line -
        //     no steps. The move fades out far from the middle
        //     (x / (1 + (x / 0.8)^2): the middle of a thin stroke, where the estimate is no distance at all) and on
        //     weak gradients (shading, noise).
        // Not enlarged, a scaled render target or strength 0: the game's own single tap.
        //  The colours are weighted by their alpha in both steps (a transparent texel's colour - often black - would
        //  otherwise show as a dark rim once the edge is narrow); where alpha is near 0 all around, they are read as is.
        // Not enlarged, a scaled render target or strength 0: the game's own single tap. The font's glyph sheets are
        // 2D array textures: hudSampleA, the same on one layer.
        static const char *const body =
            "    if (rs.z <= 0.0 || rs.x != 1.0 || rs.y != 1.0) return plain;\n"
            "    vec2 size = vec2(textureSize(src, 0).xy), du = dFdx(uv) * size, dv = dFdy(uv) * size;\n"
            "    float m = max(length(vec2(du.x, dv.x)), length(vec2(du.y, dv.y)));\n"  // (texels a pixel)
            "    if (!(m < 0.8) || m < 0.02) return plain;\n"
            "    vec2 p = uv * size - 0.5, i = floor(p), f = p - i, f2 = f * f, f3 = f2 * f;\n"
            "    vec4 t[16];\n"
            "    for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++)\n"
            "        t[y * 4 + x] = HUDTEX((i + vec2(float(x) - 0.5, float(y) - 0.5)) / size);\n"
            "    vec2 w[4], d[4], h[4];\n"  // (the B-spline's weights, their first and second derivatives)
            "    w[0] = (1.0 - 3.0 * f + 3.0 * f2 - f3) / 6.0; w[1] = (4.0 - 6.0 * f2 + 3.0 * f3) / 6.0;\n"
            "    w[2] = (1.0 + 3.0 * f + 3.0 * f2 - 3.0 * f3) / 6.0; w[3] = f3 / 6.0;\n"
            "    d[0] = -0.5 * (1.0 - f) * (1.0 - f); d[1] = 1.5 * f2 - 2.0 * f; d[2] = -1.5 * f2 + f + 0.5; d[3] = 0.5 * f2;\n"
            "    h[0] = 1.0 - f; h[1] = 3.0 * f - 2.0; h[2] = 1.0 - 3.0 * f; h[3] = f;\n"
            "    vec4 gx = vec4(0.0), gy = vec4(0.0), hxx = vec4(0.0), hxy = vec4(0.0), hyy = vec4(0.0);\n"
            "    for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) {\n"
            "        vec4 q = t[y * 4 + x];\n"
            "        q.rgb *= q.a;\n"
            "        gx += q * (d[x].x * w[y].y); gy += q * (w[x].x * d[y].y);\n"
            "        hxx += q * (h[x].x * w[y].y); hxy += q * (d[x].x * d[y].y); hyy += q * (w[x].x * h[y].y);\n"
            "    }\n"
            "    float a = dot(gx, gx), b = dot(gx, gy), c = dot(gy, gy), r = sqrt((a - c) * (a - c) + 4.0 * b * b);\n"
            "    vec2 v = a >= c ? vec2(a - c + r, 2.0 * b) : vec2(2.0 * b, c - a + r);\n"
            "    float vl = length(v);\n"
            "    if (vl < 1e-9) return hudCR(t, f);\n"
            "    vec2 n = v / vl;\n"
            "    vec4 gn = gx * n.x + gy * n.y, hn = hxx * (n.x * n.x) + hxy * (2.0 * n.x * n.y) + hyy * (n.y * n.y);\n"
            "    float den = dot(gn, gn), x = -0.5 * dot(gn, hn) / (den + 1e-6);\n"
            "    float mv = min((1.0 / m - 1.0) * rs.z, 1.5) * x * smoothstep(0.02, 0.10, sqrt(den)) / (1.0 + x * x * 1.5625);\n"
            "    if (abs(mv) < 0.004) return hudCR(t, f);\n"
            "    p += n * mv; i = floor(p); f = p - i;\n"
            "    for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++)\n"
            "        t[y * 4 + x] = HUDTEX((i + vec2(float(x) - 0.5, float(y) - 0.5)) / size);\n"
            "    return hudCR(t, f);\n"
            "}\n"
            "#undef HUDTEX\n";
        sp(&s, "vec4 hudCR(vec4 t[16], vec2 f) {\n"
               "    vec2 f2 = f * f, f3 = f2 * f, w[4];\n"
               "    w[0] = (-f3 + 2.0 * f2 - f) * 0.5; w[1] = (3.0 * f3 - 5.0 * f2 + 2.0) * 0.5;\n"
               "    w[2] = (-3.0 * f3 + 4.0 * f2 + f) * 0.5; w[3] = (f3 - f2) * 0.5;\n"
               "    vec4 acc = vec4(0.0), pm = vec4(0.0);\n"
               "    for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) {\n"
               "        vec4 q = t[y * 4 + x] * (w[x].x * w[y].y);\n"
               "        acc += q; pm += vec4(q.rgb * t[y * 4 + x].a, 0.0);\n"
               "    }\n"
               "    vec4 lo = min(min(t[5], t[6]), min(t[9], t[10])), hi = max(max(t[5], t[6]), max(t[9], t[10]));\n"
               "    acc = clamp(acc, lo, hi);\n"
               "    if (acc.a > 0.004) acc.rgb = mix(acc.rgb, clamp(pm.rgb / acc.a, lo.rgb, hi.rgb), smoothstep(0.004, 0.1, acc.a));\n"
               "    return acc;\n"
               "}\n");
        sp(&s, "#define HUDTEX(c) textureLod(src, c, 0.0)\n"
               "vec4 hudSample(sampler2D src, vec2 uv, vec4 rs) {\n"
               "    vec4 plain = texture(src, uv);\n%s", body);
        sp(&s, "#define HUDTEX(c) textureLod(src, vec3(c, uvl.z), 0.0)\n"
               "vec4 hudSampleA(sampler2DArray src, vec3 uvl, vec4 rs) {\n"
               "    vec2 uv = uvl.xy;\n"
               "    vec4 plain = texture(src, uvl);\n%s", body);
    }
    if (c->far_smooth) {
        // The distant view (the panorama behind every kingdom, e.g. the Lost Kingdom's sunset horizon): an RGBA8 image
        // whose alpha scales the colour (HDR = rgb * a^4 * ...), enlarged several times and read at LOD >= 0.5. One
        // bilinear tap filters the encoded texels, so each bright texel becomes a round blob and the grid shows. At
        // Bloom quality High (rscale[1].w = 1) the texels are decoded first and enlarged with a Mitchell-Netravali cubic
        // (B = C = 1/3: smooth, about as sharp as the game's own picture, faint halos at most; 16 taps per mip level,
        // the same mip blend as the game's sampler), then re-encoded for the game's own decode.
        // Tests: w = 2 a cubic B-spline (smoother, softer), w = 3 decoded but bilinear. w = 0: the game's single tap.
        sp(&s, "vec2 farMN(vec2 x) {\n"  // (Mitchell-Netravali, B = C = 1/3, at distance x from the sample)
               "    vec2 x2 = x * x, x3 = x2 * x;\n"
               "    return mix((7.0 * x3 - 12.0 * x2 + 16.0 / 3.0) / 6.0,\n"
               "               (-7.0 / 3.0 * x3 + 12.0 * x2 - 20.0 * x + 32.0 / 3.0) / 6.0, step(1.0, x));\n"
               "}\n"
               "vec4 farLevel(sampler2D src, vec2 uv, int l, float mode) {\n"
               "    vec2 size = vec2(textureSize(src, l)), p = uv * size - 0.5, i = floor(p), f = p - i, f2 = f * f, f3 = f2 * f;\n"
               "    vec2 w[4];\n"
               "    if (mode > 2.5) { w[0] = vec2(0.0); w[1] = 1.0 - f; w[2] = f; w[3] = vec2(0.0); }\n"
               "    else if (mode > 1.5) { w[0] = (1.0 - 3.0 * f + 3.0 * f2 - f3) / 6.0; w[1] = (4.0 - 6.0 * f2 + 3.0 * f3) / 6.0;\n"
               "           w[2] = (1.0 + 3.0 * f + 3.0 * f2 - 3.0 * f3) / 6.0; w[3] = f3 / 6.0; }\n"
               "    else { w[0] = farMN(1.0 + f); w[1] = farMN(f); w[2] = farMN(1.0 - f); w[3] = farMN(2.0 - f); }\n"
               "    vec4 acc = vec4(0.0);\n"
               "    for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) {\n"
               "        float k = w[x].x * w[y].y;\n"
               "        if (k == 0.0) continue;\n"
               "        vec4 t = textureLod(src, (i + vec2(float(x) - 0.5, float(y) - 0.5)) / size, float(l));\n"
               "        float a2 = t.a * t.a;\n"
               "        acc += k * vec4(t.rgb * (a2 * a2), t.a);\n"
               "    }\n"
               "    return acc;\n"
               "}\n"
               "vec4 farSample(sampler2D src, vec2 uv, vec4 rs) {\n"
               "    if (rs.w < 0.5) return texture(src, uv);\n"
               "    float lod = max(textureQueryLod(src, uv).x, 0.0), top = float(textureQueryLevels(src) - 1);\n"
               "    float l0 = min(floor(lod), top), fl = lod - l0;\n"
               "    vec4 r = farLevel(src, uv, int(l0), rs.w);\n"
               "    if (fl > 0.001 && l0 < top) r = mix(r, farLevel(src, uv, int(l0) + 1, rs.w), min(fl, 1.0));\n"
               "    r = vec4(max(r.rgb, vec3(0.0)), clamp(r.a, 0.0, 1.0));\n"  // (the cubic's negative lobes)
               "    float a4 = r.a * r.a;\n"
               "    a4 *= a4;\n"
               "    return a4 > 1e-12 ? vec4(r.rgb / a4, r.a) : vec4(0.0, 0.0, 0.0, r.a);\n"
               "}\n");
    }
    bool tint = stage == STAGE_FRAGMENT && !dbg && (c->omap_target & 0x7) == 0x7 && (!key || key->rt_kind[0] == 0);
    // NVN's alpha test (ShaderKey.alpha_func): target 0's alpha against the reference in ltint[2].x
    bool atest = stage == STAGE_FRAGMENT && !dbg && key && key->alpha_func >= 1 && key->alpha_func <= 7 &&
                 (c->omap_target & 0x8) && key->rt_kind[0] != 1 && key->rt_kind[0] != 2;
    if (tint || atest) {
        sp(&s, "layout(std140, set = %d, binding = 19) uniform Tint { vec4 ltint[%d]; };\n", set, atest && c->wipe_mask ? 5 : atest ? 3 : 2);
        info->uses_tint = true;
    }
    // The title's dot wipe in a picture of another shape (exec.c title_pic): its sky is drawn in slices, the edge ones
    // stretched, and its dot mask - its textures' alpha - with them: the outer dots stretched into streaks (16:10, owner
    // 2026-12-14). The alpha is read where the fragment is on the screen instead, the mask at its own size, and past
    // its edges made on: its dots are a checkerboard (cells of 28 texels, a period of 56 across and down) over the wave's
    // smooth ramp, so a point out of it reads the one a whole number of periods inside - the same kind of dot - plus the
    // ramp carried on from there (that point less the one a period further in: the same dot, so only the ramp differs).
    // ltint[3]: the draw's viewport (x, y, 1 / w, 1 / h); ltint[4]: x 1 a narrower picture (the mask goes on above
    // and below), 2 a wider one (at the sides), 0 as drawn; y the shape over 16:9, or its inverse; zw the period in uv.
    if (atest && c->wipe_mask)
        sp(&s, "vec4 wipeSample(sampler2D s, vec2 uv) {\n"
               "  vec4 r = texture(s, uv);\n"
               "  if (ltint[4].x > 0.5f) {\n"
               "    bool tall = ltint[4].x < 1.5f;\n"
               "    vec2 f = (gl_FragCoord.xy - ltint[3].xy) * ltint[3].zw;\n"
               "    vec2 n = tall ? vec2(f.x, 0.5f + (f.y - 0.5f) * ltint[4].y) : vec2(0.5f + (f.x - 0.5f) * ltint[4].y, f.y);\n"
               "    float t = tall ? n.y : n.x, p = tall ? ltint[4].w : ltint[4].z;\n"
               "    float k = t < 0.0f ? ceil(-t / p) : t > 1.0f ? ceil((t - 1.0f) / p) : 0.0f;\n"
               "    float d = t < 0.0f ? p : -p;\n"
               "    vec2 a = n, b = n, dx = dFdx(n), dy = dFdy(n);\n"
               "    if (tall) { a.y += k * d; b.y = a.y + d; } else { a.x += k * d; b.x = a.x + d; }\n"
               "    float ma = textureGrad(s, a, dx, dy).a;\n"
               "    r.a = k > 0.0f ? clamp(ma + k * (ma - textureGrad(s, b, dx, dy).a), 0.0f, 1.0f) : ma;\n"
               "  }\n"
               "  return r;\n"
               "}\n");
    if (c->comp_hdr) {  // (comp_main's settings: exec.c stage_set, HDRC_BUFFER_INDEX, comp_hdr_params)
        sp(&s, "layout(std140, set = %d, binding = %d) uniform HdrC { vec4 hdrc[5]; };\n", set, HDRC_BUFFER_INDEX);
        sp(&s, "float hk_[8] = float[8](1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f);\n");
    }
    for (int i = 0; i < info->ntex; i++) {
        ShaderTexture *t = &info->tex[i];
        sp(&s, "layout(set = %d, binding = %d) uniform %s t%d;\n", set, 32 + i, glsl_sampler_type(t), i);
        // size of level l as (width, height, depth or layers)
        switch (t->type) {
        case TEXTYPE_1D: sp(&s, "ivec3 tsize%d(int l) { return ivec3(textureSize(t%d, l), 1, 1); }\n", i, i); break;
        case TEXTYPE_2D_MS: sp(&s, "ivec3 tsize%d(int l) { return ivec3(textureSize(t%d), 1); }\n", i, i); break;
        case TEXTYPE_1D_ARRAY: sp(&s, "ivec3 tsize%d(int l) { ivec2 s = textureSize(t%d, l); return ivec3(s.x, 1, s.y); }\n", i, i); break;
        case TEXTYPE_3D: case TEXTYPE_2D_ARRAY: case TEXTYPE_CUBE_ARRAY:
            sp(&s, "ivec3 tsize%d(int l) { return textureSize(t%d, l); }\n", i, i); break;
        default: sp(&s, "ivec3 tsize%d(int l) { return ivec3(textureSize(t%d, l), 1); }\n", i, i);
        }
    }
    for (int i = 0; i < info->nimages; i++) {
        const ShaderImage *img = &info->images[i];
        const char *dim = img->type == TEXTYPE_1D ? "1D" : img->type == TEXTYPE_2D ? "2D" : "3D";
        bool write = img->access == SHADER_IMAGE_WRITE;
        const char *qualifier = write ? "writeonly " : img->access == SHADER_IMAGE_READ ? "readonly u" : "u";
        sp(&s, "layout(set = %d, binding = %d%s) uniform %simage%s img%d;\n",
           set, SHADER_IMAGE_BINDING + i, write ? "" : ", r32ui", qualifier, dim, i);
    }
    if (stage == STAGE_VERTEX) {
        // Every input is a vec4 (not key->attr_kind): the renderer binds integer formats as float ones that keep the
        // value (8/16-bit as SCALED, 32-bit as SFLOAT: the bits) and says per attribute in a push constant (4 bits
        // each) how its register gets it. So a program compiles once, before its first draw, whatever vertex formats
        // it is drawn with (runtime/nvn/vulkan/exec.c vertex_input_kind).
        for (int i = 0; i < 32; i++)
            if (c->in_attr_mask & (1u << i)) sp(&s, "layout(location = %d) in vec4 a%d;\n", i, i);
        if (c->in_attr_mask) {
            sp(&s, "layout(push_constant) uniform AKind { uvec4 akind; } akind_;\n");
            sp(&s, "uint vattr(float v, uint i) {\n"
                   "  uint k = (akind_.akind[i >> 3u] >> ((i & 7u) * 4u)) & 0xFu;\n"
                   "  if (k == 1u) return uint(int(v));\n"
                   "  if (k == 2u) return uint(v);\n"
                   "  if (k == 3u) return floatBitsToUint(float(floatBitsToUint(v)));\n"
                   "  if (k == 4u) return floatBitsToUint(float(int(floatBitsToUint(v))));\n"
                   "  return floatBitsToUint(v);\n}\n");
        }
        // depth pre-pass + EQUAL test needs identical positions from different shaders: invariant, and precise so no
        // compiler fuses or reorders the math feeding it (MSL gets this from preserveInvariance; without it foliage
        // drawn twice flickered black)
        sp(&s, "invariant gl_Position;\nprecise gl_Position;\n");
        for (int i = 0; i < 32; i++)
            if (c->out_attr_mask & (1u << i)) sp(&s, "layout(location = %d) out vec4 v%d;\n", i, i);
    } else if (stage == STAGE_FRAGMENT) {
        for (int i = 0; i < 32; i++) {
            if (!(c->in_attr_mask & (1u << i))) continue;
            const char *interp = (c->flat_mask & (1u << i)) ? "flat " : (c->noperspective_mask & (1u << i)) ? "noperspective " : "";
            sp(&s, "layout(location = %d) %sin vec4 v%d;\n", i, interp, i);
        }
        if (c->uses_indexed_ipa) {
            sp(&s, "float indexed_ipa(uint addr) {\n"
                   "    uint component = (addr >> 2u) & 3u;\n"
                   "    switch ((addr - 128u) >> 4u) {\n");
            for (int i = 0; i < 32; i++) {
                if (c->in_attr_mask & (1u << i)) sp(&s, "    case %du: return v%d[component];\n", i, i);
            }
            sp(&s, "    default: return component == 3u ? 1.0 : 0.0;\n    }\n}\n");
        }
        for (int rt = 0; rt < 8; rt++) {
            if (!((c->omap_target >> (rt * 4)) & 0xF)) continue;
            int kind = key ? key->rt_kind[rt] : 0;
            sp(&s, "layout(location = %d) out %s c%d;\n", rt, kind == 1 ? "ivec4" : kind == 2 ? "uvec4" : "vec4", rt);
        }
        if (c->omap_depth) info->writes_depth = true;
    } else {
        sp(&s, "layout(local_size_x_id = 0, local_size_y_id = 1, local_size_z_id = 2) in;\n");
        if (c->uses_shared) sp(&s, "shared uint smem[%d];\n", SMEM_WORDS);
    }
    if (c->comp_hdr && stage == STAGE_FRAGMENT) {  // (its outputs as parameters: they shadow the stage outputs)
        sp(&s, "void comp_(");
        bool first = true;
        for (int rt = 0; rt < 8; rt++)
            if ((c->omap_target >> (rt * 4)) & 0xF) sp(&s, "%sout vec4 c%d", first ? "" : ", ", rt), first = false;
        sp(&s, ") {\n");
    } else {
        sp(&s, "void main() {\n");
    }
    if (stage == STAGE_VERTEX) {
        sp(&s, "  gl_Position = vec4(0, 0, 0, 1);\n");
        for (int i = 0; i < 32; i++)
            if (c->out_attr_mask & (1u << i)) sp(&s, "  v%d = vec4(0, 0, 0, 1);\n", i);
        if (info->writes_point_size) sp(&s, "  gl_PointSize = 0.0f;\n");
    }
    for (int i = 0; i < 256; i++)
        if (c->reg_used[i]) sp(&s, "  uint r%d = 0u;\n", i);
    for (int i = 0; i < 7; i++)
        if (c->pred_used[i]) sp(&s, "  bool p%d = false;\n", i);
    if (c->uses_cc) sp(&s, "  uint cc = 0u; bool ccz = false, ccs = false;\n");
    if (c->uses_local) sp(&s, "  uint lmem[%d]; for (int li_ = 0; li_ < %d; li_++) lmem[li_] = 0u;\n", LMEM_WORDS, LMEM_WORDS);
    if (dbg) sp(&s, maxwell_dbg_pc == 0xffffffffu ? "  float dbgv = 1.0f;\n" : "  float dbgv = -1.0f;\n");
    // CTOAD_VS_HACK=<vertex program address in hex, as in the [draw] log's vs=>[:<bits>[:<pc hex>]] (debug, for
    // bisecting GPU faults): 1 = skip the program (outputs keep their defaults), 2 = texture reads return 1,
    // 4 = position (0,0,0,1), 8 = the program ends before the instruction at <pc> (needs CTOAD_SAVE_MSL=1)
    static long long hack_prog = -1;
    static int hack_mode;
    static unsigned hack_pc;
    if (hack_prog < 0) {
        const char *e = getenv("CTOAD_VS_HACK"), *m = e ? strchr(e, ':') : NULL, *q = m ? strchr(m + 1, ':') : NULL;
        hack_prog = e ? (long long)strtoull(e, NULL, 16) : 0;
        hack_mode = m ? atoi(m + 1) : 1;
        hack_pc = q ? (unsigned)strtoul(q + 1, NULL, 16) : 0;
    }
    int hack = stage == STAGE_VERTEX && hack_prog && (uintptr_t)(c->code - 0x80) == (uintptr_t)hack_prog ? hack_mode : 0;
    if (hack & 2) strip_texture_reads(&body);
    if ((hack & 8) && body.buf) {
        char mark[32];
        snprintf(mark, sizeof mark, "    // pc %x: ", hack_pc);
        char *at = strstr(body.buf, mark);
        if (at) {
            Str o = {0};
            sp(&o, "%.*s    %sbreak;\n%s", (int)(at - body.buf), body.buf,
               c->ordered ? "exit_now = true; pc = 0xFFFFFFFFu; " : any_branch ? "exit_now = true; " : "", at);
            free(body.buf);
            body = o;
        } else {
            fprintf(stderr, "[shader] CTOAD_VS_HACK: no instruction at pc %x\n", hack_pc);
        }
    }
    if (any_branch) {
        sp(&s, "  uint pc = %uu; uint ssy[16]; uint ssy_n = 0u; uint pbk[16]; uint pbk_n = 0u; uint pcnt[16]; uint pcnt_n = 0u;\n",
           blk(c, 8));
        sp(&s, "  bool exit_now = false;\n");
        // (blocks executed per invocation at most: a runaway loop ends here instead of timing the GPU out;
        // CTOAD_SHADER_GUARD=<n> for tests)
        static long guard = -1;
        if (guard < 0) { const char *e = getenv("CTOAD_SHADER_GUARD"); guard = e && atol(e) > 0 ? atol(e) : 100000; }
        if (hack & 1) sp(&s, "  if (false)\n");
        if (c->ordered) {  // (AMD without the loop: 75 s instead of 31)
            sp(&s, "  for (uint guard = 0u; guard < %ldu; guard++) {\n", guard);
            sp(&s, "%s", body.buf ? body.buf : "");
            sp(&s, "  } while (false); }\n  if (exit_now || pc >= %uu) break;\n  }\n", c->nblocks);
        } else {
            sp(&s, "  for (uint guard = 0u; guard < %ldu; guard++) {\n  switch (pc) {\n", guard);
            sp(&s, "%s", body.buf ? body.buf : "");
            sp(&s, "    exit_now = true; break;\n  default: exit_now = true; break;\n  }\n  if (exit_now) break;\n  }\n");
        }
    } else {
        if (hack & 1) sp(&s, "  if (false)\n");
        sp(&s, "  do {\n%s  } while (false);\n", body.buf ? body.buf : "");
    }
    free(body.buf);
    if (stage == STAGE_VERTEX) {
        if (hack & 4) sp(&s, "  gl_Position = vec4(0, 0, 0, 1);\n");
        if (key && key->flip_y) sp(&s, "  gl_Position.y = -gl_Position.y;\n");
        if (key && key->flip_x) sp(&s, "  gl_Position.x = -gl_Position.x;\n");
        if (key && key->depth_minus_one) sp(&s, "  gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;\n");
    } else if (stage == STAGE_FRAGMENT) {
        int r = 0;
        for (int rt = 0; rt < 8; rt++) {
            uint32_t m = (c->omap_target >> (rt * 4)) & 0xF;
            if (!m) continue;
            int kind = key ? key->rt_kind[rt] : 0;
            const char *cv = kind == 1 ? "int" : kind == 2 ? "uint" : "";
            if (kind == 3 || kind == 4) kind = 0;  // (float: dithered / HDR-encoded below)
            // CTOAD_FS_SOLID=1 (debug): every float output magenta, to see what is rasterized;
            // =<program address in hex> (as in the [draw] log's fs=): only that fragment program
            static long long solid = -1;
            if (solid < 0) { const char *e = getenv("CTOAD_FS_SOLID"); solid = e ? (long long)strtoull(e, NULL, 16) : 0; }
            bool solid_here = solid == 1 || (solid > 1 && (uintptr_t)(c->code - 0x80) == (uintptr_t)solid);
            // CTOAD_FS_SHOWREG=<program address>:<register> (debug): that program's colour outputs all show the register
            static long long show_at = -1;
            static int show_reg;
            if (show_at < 0) { const char *e = getenv("CTOAD_FS_SHOWREG"); show_at = 0; if (e) sscanf(e, "%llx:%d", &show_at, &show_reg); }
            if (show_at && (uintptr_t)(c->code - 0x80) == (uintptr_t)show_at && kind == 0) {
                for (int comp = 0; comp < 4; comp++)
                    if (m & (1u << comp)) {
                        if (comp == 3) sp(&s, "  c%d[3] = 1.0f;\n", rt);
                        else sp(&s, "  c%d[%d] = as_f(r%d);\n", rt, comp, show_reg);
                    }
                continue;
            }
            for (int comp = 0; comp < 4; comp++) {
                if (!(m & (1u << comp))) continue;
                if (solid_here && kind == 0) {
                    sp(&s, "  c%d[%d] = %s;\n", rt, comp, comp == 1 ? "0.0f" : "1.0f");
                } else if (dbg) {
                    if (comp == 3) sp(&s, "  c%d[%d] = %s(1.0f);\n", rt, comp, cv);
                    else sp(&s, "  c%d[%d] = %s(dbgv);\n", rt, comp, cv);
                } else if (r < 256 && c->reg_used[r]) {
                    if (kind == 0) sp(&s, "  c%d[%d] = as_f(r%d);\n", rt, comp, r);
                    else sp(&s, "  c%d[%d] = %s(r%d);\n", rt, comp, cv, r);
                } else {
                    sp(&s, "  c%d[%d] = 0;\n", rt, comp);
                }
                r++;
            }
        }
        if (tint)
            sp(&s, "  if (ltint[0].w > 0.0f) { vec3 g = c0.rgb; float l = dot(g, vec3(0.299f, 0.587f, 0.114f));\n"
                   "    c0.rgb = mix(g, ltint[0].rgb * pow(l, ltint[1].w) + ltint[1].rgb * l, ltint[0].w); }\n");
        if (atest) {  // (the pass condition per NVN func: 1 never, 2 <, 3 ==, 4 <=, 5 >, 6 !=, 7 >=)
            static const char *const pass[8] = {"", "false", "c0.a < ltint[2].x", "c0.a == ltint[2].x", "c0.a <= ltint[2].x",
                                                "c0.a > ltint[2].x", "c0.a != ltint[2].x", "c0.a >= ltint[2].x"};
            sp(&s, "  if (!(%s)) discard;\n", pass[key->alpha_func]);
            info->uses_discard = true;
        }
        // rt_kind 3: a target the hardware stores as 8-bit sRGB (the game's last copy into its window): dithered by +-1
        // step of the encoded value (triangular noise from two interleaved-gradient-noise values, fixed per pixel), so
        // smooth gradients don't round into visible steps ("banding"; vulkan/textures.c, exec.c draw_). Pure black and
        // white stay as they are.
        // rt_kind 4: the window texture in half floats for HDR output (vulkan/textures.c hdr_window): sRGB-encoded as the
        // 8-bit target would hold it, but the highlights the HDR composite keeps above 1 stay (present.frag decodes them)
        for (int rt = 0; rt < 8; rt++) {
            if (!key || key->rt_kind[rt] != 4 || !((c->omap_target >> (rt * 4)) & 0x7)) continue;
            sp(&s, "  { vec3 hl = max(c%d.rgb, vec3(0.0f));\n"
                   "    c%d.rgb = mix(hl * 12.92f, 1.055f * pow(hl, vec3(1.0f / 2.4f)) - 0.055f, step(vec3(0.0031308f), hl)); }\n",
               rt, rt);
        }
        for (int rt = 0; rt < 8; rt++) {
            if (!key || key->rt_kind[rt] != 3 || !((c->omap_target >> (rt * 4)) & 0x7)) continue;
            sp(&s, "  { vec2 dp = gl_FragCoord.xy;\n"
                   "    float dn = fract(52.9829189f * fract(dot(dp, vec2(0.06711056f, 0.00583715f))))\n"
                   "             + fract(52.9829189f * fract(dot(dp + vec2(47.0f, 17.0f), vec2(0.06711056f, 0.00583715f)))) - 1.0f;\n"
                   "    vec3 dl = clamp(c%d.rgb, 0.0f, 1.0f);\n"
                   "    vec3 ds = mix(dl * 12.92f, 1.055f * pow(dl, vec3(1.0f / 2.4f)) - 0.055f, step(vec3(0.0031308f), dl));\n"
                   "    ds = clamp(ds + dn / 255.0f * step(vec3(1e-7f), ds) * step(ds, vec3(1.0f - 1e-7f)), 0.0f, 1.0f);\n"
                   "    c%d.rgb = mix(ds / 12.92f, pow((ds + 0.055f) / 1.055f, vec3(2.4f)), step(vec3(0.04045f), ds)); }\n",
               rt, rt);
        }
        if (c->omap_depth) {
            if (c->reg_used[r + 1]) sp(&s, "  gl_FragDepth = as_f(r%d);\n", r + 1);
            else sp(&s, "  gl_FragDepth = gl_FragCoord.z;\n");
        }
    }
    sp(&s, "}\n");
    if (c->comp_hdr && stage == STAGE_FRAGMENT) comp_main(&s, c->omap_target);
    info->msl = s.buf;
    info->attr_mask = c->in_attr_mask;
    info->out_mask = stage == STAGE_FRAGMENT ? c->omap_target : c->out_attr_mask;
    free(c->body.buf);
    free(c);
    return info;
}

// Native HDR and scene grading in the game's HDR composite (exec.c draw_ recognises it: key->glow_comp). The game
// tone-maps its scene there - an exponential or a two-part rational curve per kingdom, some with a 3D grading map, an
// overlay mixed after - into the picture's 0..1. Its code is kept whole as comp_ and run up to four times on the
// same pixel, its scene and glow inputs (hk_, exec.c comp_hdr_inputs) at another exposure:
//   y   = comp_(x)          the game's own result (exposure: hdrc[0].w)
//   z   = comp_(0)          its black / overlay level
//   q4  = comp_(x / 4), q16 = comp_(x / 16): the same pixel lower on the curve, graded as the game grades it
// The pixel's light before the curve flattened it is read where the curve is near straight - its middle, not its toe
// (the filmic variants rise slowly near black: read there, the light came out too low and no highlight was kept):
// z + 4 (q4 - z) while q4 is still in the middle (luminance below 0.35), else z + 16 (q16 - z), blended between, and
// the game's own y while that is (below 0.35). Below the knee (Y < 0.5) the picture stays the game's; above it the
// luminance follows that light, rolling off to the display's peak
// (P = peak / game white), with the game's hue; highlight saturation and blowout steer the colour of what is
// restored. The grading sliders then act on the scene alone (the HUD is drawn after this pass). Values are in units
// of the game's white, scaled by game / UI white (hdrc[0].z) so the HUD's white lands at UI brightness.
// hdrc[0] = mode (0: the game's result, one run), P, scene scale, exposure; hdrc[1] / hdrc[4] = each input's kind (0
// as read, 1 scene light, 2 glow); hdrc[2] = highlights, shadows, contrast exponents, saturation; hdrc[3] =
// highlight saturation, blowout, flare, bloom gain.
static void comp_main(Str *s, uint32_t omap) {
    sp(s, "void hk_set(float k) {\n"
          "  for (int i = 0; i < 8; i++) {\n"
          "    float kind = i < 4 ? hdrc[1][i] : hdrc[4][i - 4];\n"
          "    hk_[i] = kind > 1.5f ? k * hdrc[3].w : kind > 0.5f ? k : 1.0f;\n"
          "  }\n"
          "}\n"
          "void main() {\n"
          "  vec4 a[8], z[8], q[8], u[8];\n");
    char args[4][160] = {"", "", "", ""};
    const char *nm[4] = {"a", "z", "q", "u"};
    for (int v = 0; v < 4; v++) {
        bool first = true;
        for (int rt = 0; rt < 8; rt++)
            if ((omap >> (rt * 4)) & 0xF) {
                size_t l = strlen(args[v]);
                snprintf(args[v] + l, sizeof args[v] - l, "%s%s[%d]", first ? "" : ", ", nm[v], rt);
                first = false;
            }
    }
    sp(s, "  hk_set(hdrc[0].w);\n  comp_(%s);\n", args[0]);
    for (int rt = 1; rt < 8; rt++)
        if ((omap >> (rt * 4)) & 0xF) sp(s, "  c%d = a[%d];\n", rt, rt);
    sp(s, "  if (hdrc[0].x < 0.5f) { c0 = a[0]; return; }\n"
          "  hk_set(0.0f);\n  comp_(%s);\n"
          "  hk_set(hdrc[0].w / 4.0f);\n  comp_(%s);\n"
          "  hk_set(hdrc[0].w / 16.0f);\n  comp_(%s);\n", args[1], args[2], args[3]);
    sp(s, "  const vec3 W = vec3(0.2126f, 0.7152f, 0.0722f);\n"
          "  vec3 y = max(a[0].rgb, vec3(0.0f)), f0 = max(z[0].rgb, vec3(0.0f));\n"
          "  vec3 l4 = max(f0 + (q[0].rgb - f0) * 4.0f, vec3(0.0f)), l16 = max(f0 + (u[0].rgb - f0) * 16.0f, vec3(0.0f));\n"
          "  float m1 = smoothstep(0.25f, 0.35f, dot(y, W)), m4 = smoothstep(0.25f, 0.35f, dot(q[0].rgb, W));\n"
          "  vec3 lin = mix(y, mix(l4, l16, m4), m1);\n"
          "  float Y = dot(y, W), L = max(dot(lin, W), Y), P = hdrc[0].y;\n"
          "  vec3 o = y;\n"
          "  if (P > 1.001f && Y > 1e-6f) {\n"
          // (K: where the highlights start, in the game's white. 0.8 since 1.1.0 - owner 2026-12-11: from 0.5, Captain
          // Toad's bright pastel scenes lit up nearly whole, "plastic"; only the light near its white is expanded now)
          "    const float K = 0.8f;\n"
          "    float roll = L <= K ? L : K + (P - K) * (1.0f - exp(-(L - K) / (P - K)));\n"
          "    float w = smoothstep(K, 1.0f, Y);\n"
          "    float T = Y + w * max(roll - Y, 0.0f);\n"
          "    vec3 cv = y / Y, cl = lin / max(L, 1e-6f);\n"
          "    float hs = hdrc[3].x;\n"
          "    vec3 cc = hs >= 0.5f ? mix(cv, cl, (hs - 0.5f) * 2.0f * w) : mix(cv, vec3(1.0f), (0.5f - hs) * 2.0f * w);\n"
          "    o = cc * (T / max(dot(cc, W), 1e-6f));\n"
          "    if (hdrc[3].y > 0.0f) o = mix(o, vec3(dot(o, W)), hdrc[3].y * smoothstep(1.0f, P, T));\n"
          "  }\n"
          "  float Yo = dot(o, W);\n"
          "  if (Yo > 1e-6f) {\n"
          "    float Yc = 0.18f * pow(Yo / 0.18f, hdrc[2].z);\n"
          "    Yc = Yc < 0.18f ? 0.18f * pow(Yc / 0.18f, hdrc[2].y) : 0.18f * pow(Yc / 0.18f, hdrc[2].x);\n"
          "    if (hdrc[3].z > 0.0f) Yc = Yc * Yc / (Yc + hdrc[3].z);\n"
          "    o *= Yc / Yo;\n"
          "    o = max(mix(vec3(dot(o, W)), o, hdrc[2].w), vec3(0.0f));\n"
          "  }\n"
          "  c0 = vec4(o * hdrc[0].z, a[0].a);\n"
          "}\n");
}

ShaderInfo *maxwell_translate(const uint8_t *blob, size_t max_size, int stage, const ShaderKey *key) {
    ShaderInfo *info = calloc(1, sizeof *info);
    info->stage = stage;
    Ctx *c = calloc(1, sizeof *c);
    c->info = info;
    c->key = key;
    c->stage = stage;
    c->ipa_mode = -1;
    c->glsl = key && key->glsl;
    const uint8_t *sph = blob + 0x30;
    const uint8_t *code = blob + 0x80;
    // compute programs have neither the 0x30-byte NVN header nor an SPH: code starts at the blob
    if (stage == STAGE_COMPUTE) code = blob;
    c->code = code;
    if (stage == STAGE_FRAGMENT) {
        // Odyssey 1.0.0's HDR bright pass. Only the color input is filtered; the depth input keeps its guest sampling.
        if (c->glsl && max_size == 0x200) {
            uint64_t hash = 1469598103934665603ull;
            for (size_t i = 0x30; i < max_size; i++) hash = (hash ^ blob[i]) * 1099511628211ull;
            c->bloom_prefilter = hash == 0x98f060ff25e7822full;
        }
        // The HDR composite (scene + glow, tone mapped), by its code to its end (as the translation cache keys it)
        if (c->glsl) {
            size_t ext = maxwell_code_extent(blob, max_size, stage);
            uint64_t hash = 1469598103934665603ull;
            for (size_t i = 0x30; i < ext; i++) hash = (hash ^ blob[i]) * 1099511628211ull;
            // (the composite itself is found by the draw, key->glow_comp: by its hash only 2 of its dozen versions were)
            c->bloom_smooth = key->glow_comp;
            c->glow_chain = key->glow_chain && !key->glow_comp;
            c->soft_shadow = key->soft_shadow != 0;
            c->shadow_sharp = key->shadow_sharp;
            c->wipe_mask = key->wipe_mask && key->alpha_func >= 1 && key->alpha_func <= 7;
            {   // CTOAD_HDR_COMP=0 (tests): the composite as before, without the HDR / grading main
                static int on = -1;
                if (on < 0) { const char *e = getenv("CTOAD_HDR_COMP"); on = !e || atoi(e) != 0; }
                c->comp_hdr = key->glow_comp && on;
            }
            {   // CTOAD_LOG_FS_HASH=1 (finding a shader for a flag like these): each fragment shader's hash and size
                static int lg = -1;
                if (lg < 0) lg = getenv("CTOAD_LOG_FS_HASH") != NULL;
                if (lg) fprintf(stderr, "[fs-hash] %016llx extent 0x%zx first %08x %08x\n", (unsigned long long)hash, ext,
                                *(const uint32_t *)(blob + 0x80), *(const uint32_t *)(blob + 0x84));
            }
            c->far_smooth = hash == 0x5e59c94e801f4d6cull;  // the distant view's G-buffer shader: 1.4.1
        }
        c->hud_smooth = c->glsl && key->hud_filter;
        c->omap_target = *(const uint32_t *)(sph + 0x48);
        c->omap_depth = (*(const uint32_t *)(sph + 0x4C) >> 1) & 1;
        // ImapGenericVector (SPH bytes 0x18..0x37, one per input, 2 bits per component: 1 constant, 2 perspective,
        // 3 screen linear): a screen-linear input is interpolated without perspective, and IPA's pass mode returns it
        // as is (a perspective one: attr/w). Odyssey's shadow volumes pass their screen position so: read with
        // perspective, it slid across the volume's faces and Mario's shadow never reached the ground.
        for (int i = 0; i < 32; i++) {
            uint8_t m = sph[0x18 + i];
            bool linear = false, persp = false;
            for (int k = 0; k < 4; k++) linear |= ((m >> (2 * k)) & 3) == 3, persp |= ((m >> (2 * k)) & 3) == 2;
            if (linear && !persp) c->noperspective_mask |= 1u << i;
        }
    }
    // find the end: the last EXIT followed by self-branch padding, or max_size
    size_t n = (max_size - (code - blob)) / 8;
    if (n > 65536) n = 65536;
    size_t end = 0;
    for (size_t i = 0; i < n; i++) {
        uint64_t w = ((const uint64_t *)code)[i];
        if (i % 4 == 0) continue;
        if ((w & 0xfff0000000000000ull) == 0xe240000000000000ull && sbits(w, 20, 24) == -8 && end) break;  // bra self
        if (w == 0 && i > 4) break;
        end = i + 1;
    }
    // collect branch targets (labels)
    uint8_t *label = calloc(end + 4, 1);
    label[1] = 1;
    bool any_branch = false, brx = false, brx_all = false;
    static __thread BrxTab brx_tabs[16];  // (bounded BRX, brx_table)
    int nbrx = 0;
    for (size_t i = 0; i < end; i++) {
        if (i % 4 == 0) continue;
        uint64_t w = ((const uint64_t *)code)[i];
        uint32_t pc = (uint32_t)(i * 8);
        bool is_flow = (w & 0xfff0000000000020ull) == 0xe240000000000000ull ||
                       (w & 0xfff0000000000020ull) == 0xe290000000000000ull ||
                       (w & 0xfff0000000000020ull) == 0xe2a0000000000000ull ||
                       (w & 0xfff0000000000020ull) == 0xe2b0000000000000ull;
        if (is_flow) {
            int64_t t = norm_target((int64_t)pc + 8 + sbits(w, 20, 24));
            if (t >= 0 && (size_t)(t / 8) < end) label[t / 8] = 1;
            any_branch = true;
        }
        if ((w & 0xfff0000000000000ull) == 0xe250000000000000ull) {  // BRX: any instruction may be a target
            any_branch = true;
            if (c->glsl && nbrx < 16 && brx_tab_find((const uint64_t *)code, i, end, &brx_tabs[nbrx])) {
                for (int e = 0; e < brx_tabs[nbrx].n; e++) label[brx_tabs[nbrx].t[e] / 8] = 1;
                nbrx++;
            } else brx_all = true;
        }
        if ((w & 0xfff8000000000000ull) == 0xf0f8000000000000ull || (w & 0xfff0000000000000ull) == 0xe340000000000000ull ||
            (w & 0xfff0000000000000ull) == 0xe350000000000000ull)
            any_branch = true;
        (void)is_branch_target_op;
    }
    if (brx_all) { brx = true; nbrx = 0; memset(label, 1, end); }  // (a BRX without its table: every instruction)
    c->brx_tab = brx_tabs;
    c->nbrx = nbrx;
    c->info->brx_table = nbrx > 0;
    uint32_t *pop_to = NULL;
    {
        static int on = -1;
        if (on < 0) on = !getenv("CTOAD_STATIC_STACKS") || atoi(getenv("CTOAD_STATIC_STACKS")) != 0;
        if (on && c->glsl && any_branch && !brx && end) {
            pop_to = malloc(end * sizeof *pop_to);
            if (pop_to && resolve_stacks((const uint64_t *)code, end, pop_to, brx_tabs, nbrx)) c->pop_to = pop_to;
            else { free(pop_to); pop_to = NULL; }
        }
    }
    // translate
    bool dbg = maxwell_dbg_code && blob == maxwell_dbg_code && stage == STAGE_FRAGMENT;
    static int annotate = -1;
    if (annotate < 0) annotate = getenv("CTOAD_SAVE_MSL") != NULL;
    c->branchy = any_branch;
    uint16_t *blk_of = NULL;
    if (c->glsl && any_branch && !brx) {  // (dense flow-control numbers, see blk())
        blk_of = malloc((end + 4) * sizeof *blk_of);
        uint16_t next = 0;
        for (size_t i = 0; i < end + 4; i++) blk_of[i] = i < end && label[i] && i % 4 ? next++ : 0xFFFF;
        c->blk = blk_of;
        c->nblk = end + 4;
        // Ordered blocks: the switch in a loop made one merge of every register's value from every block (each jump
        // goes back through the loop): Odyssey's largest fragment shader (~35,700 instructions, 1,419 blocks, all
        // jumps forward) took NVIDIA's compiler 147 s and ~11 GB, AMD's longer. Instead each block is
        // `if (pc == n) { pc = n + 1; do { ... } while (false); }` in code order: a jump sets pc and leaves its block,
        // the blocks after it check pc in the same pass, a jump back takes another pass of the loop. Only for programs
        // of many blocks (their caches are the ones that change). CTOAD_ORDERED_BLOCKS=<n>: from n blocks (0: never).
        static long ordered_min = -1;
        if (ordered_min < 0) ordered_min = getenv("CTOAD_ORDERED_BLOCKS") ? atol(getenv("CTOAD_ORDERED_BLOCKS")) : 256;
        c->ordered = ordered_min > 0 && next >= ordered_min;
        c->nblocks = next;
    }
    // GLSL: a forward BRA over code that holds no label becomes an if block around that code, closed right before the
    // target's case label, instead of a round trip through the switch (state machine). Nested ones end at the same
    // label. Fewer dispatches; and NVIDIA (RTX 5070) lost the device on one such round trip: an effect vertex shader
    // of the opening cutscene (frame ~3300, "ip invalid" fault; bisected with CTOAD_VS_HACK), fine on AMD.
    uint16_t *close_at = blk_of ? calloc(end + 4, sizeof *close_at) : NULL;
    c->label = label;
    for (size_t i = 0; i < end && !c->fail; i++) {
        if (i % 4 == 0) continue;
        uint32_t pc = (uint32_t)(i * 8);
        if (close_at) for (; close_at[i]; close_at[i]--) sp(&c->body, "  }\n");
        if (any_branch && label[i] && c->ordered)
            sp(&c->body, "%s  if (pc == %uu) { pc = %uu; do {\n", blk(c, pc) ? "  } while (false); }\n" : "", blk(c, pc),
               blk(c, pc) + 1);
        else if (any_branch && label[i]) sp(&c->body, "  case %uu:\n", blk(c, pc));
        if (annotate) sp(&c->body, "    // pc %x: %016llx\n", pc, (unsigned long long)((const uint64_t *)code)[i]);
        uint64_t w = ((const uint64_t *)code)[i];
        if (close_at && (w & 0xfff000000000003full) == 0xe24000000000000full) {  // BRA (relative, CC.T)
            size_t ti = norm_target((int64_t)pc + 8 + sbits(w, 20, 24)) / 8, k = i + 1;
            while (k < ti && k < end && !label[k]) k++;
            int pr = (int)bits(w, 16, 3);
            bool prn = bits(w, 19, 1);
            if (ti > i && ti < end && k == ti) {
                c->uses_branches = true;
                if (!(pr == PT && prn)) {  // (@!PT: never taken, nothing to skip)
                    sp(&c->body, "  if (%s) {\n", P(pr, !prn));
                    close_at[ti]++;
                }
                info->num_insts++;
                continue;
            }
        }
        emit_insn(c, w, pc);
        if (dbg && pc == maxwell_dbg_pc) {
            int rr = maxwell_dbg_reg % 1000, half = maxwell_dbg_reg / 1000;  // +1000: low f16, +2000: high f16
            c->reg_used[rr] = 1;
            if (half) sp(&c->body, c->glsl ? "    dbgv = unpackHalf2x16(r%d)[%d];\n" : "    dbgv = float(as_type<half2>(r%d)[%d]);\n", rr, half - 1);
            else sp(&c->body, "    dbgv = as_type<float>(r%d);\n", rr);
        }
        info->num_insts++;
    }
    c->label = NULL;
    c->pop_to = NULL;
    free(pop_to);
    free(label);
    free(close_at);
    if (c->fail) { free(c->body.buf); free(blk_of); free(c); return info; }
    if (c->glsl) { ShaderInfo *r = glsl_finish(c, any_branch, dbg); free(blk_of); return r; }

    // ---------------------------------------------------------- MSL source
    Str s = {0};
    sp(&s, "#include <metal_stdlib>\nusing namespace metal;\n");
    sp(&s, "static inline uint cbr(constant uint4 *cb, uint off) { return cb[off >> 4][(off >> 2) & 3]; }\n");
    sp(&s, "static inline uint bfe_u(uint v, uint ctl) { uint pos = ctl & 0xFFu, len = (ctl >> 8) & 0xFFu; if (len == 0u) return 0u; if (pos >= 32u) return 0u; return extract_bits(v, pos, min(len, 32u - pos)); }\n");
    sp(&s, "static inline uint bfe_s(uint v, uint ctl) { uint pos = ctl & 0xFFu, len = (ctl >> 8) & 0xFFu; if (len == 0u) return 0u; if (pos >= 32u) return (int(v) < 0) ? 0xFFFFFFFFu : 0u; return uint(extract_bits(int(v), pos, min(len, 32u - pos))); }\n");
    sp(&s, "static inline uint bfi(uint ins, uint ctl, uint base) { uint pos = ctl & 0xFFu, len = (ctl >> 8) & 0xFFu; if (len == 0u || pos >= 32u) return base; return insert_bits(base, ins, pos, min(len, 32u - pos)); }\n");
    sp(&s, "static inline float fswzadd(float a, float b, uint swz, uint lane) { uint m = (swz >> ((lane & 3u) * 2u)) & 3u; float ma = m == 1u ? -1.0f : (m == 3u ? 0.0f : 1.0f); float mb = m == 2u ? -1.0f : 1.0f; return a * ma + b * mb; }\n");
    sp(&s, "static inline uint2 rsc(uint2 c, float4 s) { return (s.x == 1.0f && s.y == 1.0f) ? c : uint2(floor((float2(c) + 0.5f) * s.xy)); }\n");
    sp(&s, "static inline float2 hx(uint v, uint swz) { if (swz == 1u) return float2(as_type<float>(v)); float2 h = float2(as_type<half2>(v)); return swz == 2u ? h.xx : swz == 3u ? h.yy : h; }\n");
    // merges on half2 lanes rather than with integer masks: on an M1 (macOS 15.0.1) the Metal compiler miscompiled
    // (old & 0xFFFF0000u) | lo in Link's body shader - the merged low half read back as a constant 512.0 and Link
    // rendered white. Same bits either way.
    sp(&s, "static inline uint hpack(float2 r, uint merge, uint old) { if (merge == 1u) return as_type<uint>(r.x); half2 o = as_type<half2>(old), n = half2(r); if (merge == 2u) o.x = n.x; else if (merge == 3u) o.y = n.y; else o = n; return as_type<uint>(o); }\n");
    sp(&s, "static inline uint prmt(uint a, uint b, uint sel) { uint r = 0; for (uint i = 0; i < 4; i++) { uint s = (sel >> (i * 4)) & 7u; uint byte = s < 4 ? (a >> (s * 8)) & 0xFFu : (b >> ((s - 4) * 8)) & 0xFFu; r |= byte << (i * 8); } return r; }\n");

    // inputs/outputs
    if (stage == STAGE_VERTEX) {
        sp(&s, "struct VIn {\n");
        for (int i = 0; i < 32; i++) {
            if (!(c->in_attr_mask & (1u << i))) continue;
            int kind = key ? key->attr_kind[i] : 0;
            sp(&s, "  %s4 a%d [[attribute(%d)]];\n", kind == 1 || kind == 4 ? "int" : kind == 2 || kind == 3 ? "uint" : "float", i, i);
        }
        sp(&s, "};\n");
        sp(&s, "struct VOut {\n  float4 pos [[position, invariant]];\n");  // depth pre-pass + EQUAL test needs identical positions
        for (int i = 0; i < 32; i++)
            if (c->out_attr_mask & (1u << i)) sp(&s, "  float4 v%d [[user(locn%d)]];\n", i, i);
        if (info->writes_point_size) sp(&s, "  float psize [[point_size]];\n");
        sp(&s, "};\n");
    } else if (stage == STAGE_FRAGMENT) {
        sp(&s, "struct FIn {\n  float4 pos [[position]];\n");
        for (int i = 0; i < 32; i++) {
            if (!(c->in_attr_mask & (1u << i))) continue;
            const char *interp = (c->flat_mask & (1u << i)) ? " [[flat]]" : (c->noperspective_mask & (1u << i)) ? " [[center_no_perspective]]" : "";
            sp(&s, "  float4 v%d [[user(locn%d)]]%s;\n", i, i, interp);
        }
        if (c->uses_point_coord) sp(&s, "  float2 point_coord [[point_coord]];\n");
        sp(&s, "};\n");
        sp(&s, "struct FOut {\n");
        for (int rt = 0; rt < 8; rt++) {
            if (!((c->omap_target >> (rt * 4)) & 0xF)) continue;
            int kind = key ? key->rt_kind[rt] : 0;
            sp(&s, "  %s4 c%d [[color(%d)]];\n", kind == 1 ? "int" : kind == 2 ? "uint" : "float", rt, rt);
        }
        if (c->omap_depth) { sp(&s, "  float depth [[depth(any)]];\n"); info->writes_depth = true; }
        sp(&s, "};\n");
    }

    // entry point
    Str args = {0};
    for (int i = 0; i < 18; i++)
        if (info->cbuf_mask & (1u << i)) sp(&args, ", constant uint4 *cb%d [[buffer(%d)]]", i, i);
    if (info->uses_gmem) {
        if (info->cbuf_mask & (1u << GMEM_BUFFER_INDEX)) {
            free(args.buf);
            args = (Str){0};  // (was a use after free + double free of args.buf)
            fail(c, "cbuf %d clashes with gmem", GMEM_BUFFER_INDEX);
        }
        sp(&args, ", device uchar *gmem [[buffer(%d)]]", GMEM_BUFFER_INDEX);
    }
    if (c->uses_rscale && stage != STAGE_VERTEX) {
        sp(&args, ", constant float4 *rscale [[buffer(18)]]");
        info->uses_rscale = true;
    }
    // Runtime highlight (e.g. golden unchecked pots): fragment shaders writing a float color target 0 get a
    // per-draw tint, float4 [0] = colour.rgb + strength, [1] = added glow.rgb (strength 0 = untouched).
    bool tint = stage == STAGE_FRAGMENT && !dbg && (c->omap_target & 0x7) == 0x7 && (!key || key->rt_kind[0] == 0);
    if (tint) {
        sp(&args, ", constant float4 *ltint [[buffer(19)]]");
        info->uses_tint = true;
    }
    for (int i = 0; i < info->ntex; i++) {
        ShaderTexture *t = &info->tex[i];
        const char *tn = tex_type_name(t->type);
        if (t->shadow) sp(&args, ", depth%s<float> t%d [[texture(%d)]], sampler s%d [[sampler(%d)]]", tn, i, i, i, i);
        else sp(&args, ", texture%s<float> t%d [[texture(%d)]], sampler s%d [[sampler(%d)]]", tn, i, i, i, i);
    }
    if (stage == STAGE_VERTEX) {
        sp(&s, "vertex VOut main0(VIn in [[stage_in]], uint vid [[vertex_id]], uint iid [[instance_id]]%s%s) {\n",
           (maxwell_dbg_vs && blob == maxwell_dbg_vs) ? ", device float4 *dbgout [[buffer(29)]]" : "",
           args.buf ? args.buf : "");
        sp(&s, "  VOut out = {};\n  out.pos = float4(0, 0, 0, 1);\n");
        for (int i = 0; i < 32; i++)
            if (c->out_attr_mask & (1u << i)) sp(&s, "  out.v%d = float4(0, 0, 0, 1);\n", i);
    } else if (stage == STAGE_FRAGMENT) {
        sp(&s, "fragment FOut main0(FIn in [[stage_in]], bool front_facing [[front_facing]]%s%s) {\n",
           c->uses_lane ? ", uint lane [[thread_index_in_simdgroup]]" : "", args.buf ? args.buf : "");
    } else {
        sp(&s, "kernel void main0(uint3 tid [[thread_position_in_threadgroup]], uint3 ctaid [[threadgroup_position_in_grid]]%s) {\n",
           args.buf ? args.buf : "");
    }
    free(args.buf);
    for (int i = 0; i < 256; i++)
        if (c->reg_used[i]) sp(&s, "  uint r%d = 0;\n", i);
    for (int i = 0; i < 7; i++)
        if (c->pred_used[i]) sp(&s, "  bool p%d = false;\n", i);
    if (c->uses_cc) sp(&s, "  uint cc = 0; bool ccz = false, ccs = false;\n");
    if (c->uses_local) sp(&s, "  uint lmem[%d] = {};\n", LMEM_WORDS);
    if (dbg) sp(&s, maxwell_dbg_pc == 0xffffffffu ? "  float dbgv = 1.0f;\n" : "  float dbgv = -1.0f;\n");
    if (any_branch) {
        sp(&s, "  uint pc = 8u; uint ssy[16]; uint ssy_n = 0; uint pbk[16]; uint pbk_n = 0; uint pcnt[16]; uint pcnt_n = 0;\n");
        sp(&s, "  bool exit_now = false;\n");
        sp(&s, "  for (uint guard = 0; guard < 100000u; guard++) {\n  switch (pc) {\n");
        sp(&s, "%s", c->body.buf ? c->body.buf : "");
        sp(&s, "    exit_now = true; break;\n  default: exit_now = true; break;\n  }\n  if (exit_now) break;\n  }\n");
    } else {
        sp(&s, "  do {\n%s  } while (false);\n", c->body.buf ? c->body.buf : "");
    }
    if (stage == STAGE_VERTEX) {
        if (key && key->flip_y) sp(&s, "  out.pos.y = -out.pos.y;\n");
        if (key && key->flip_x) sp(&s, "  out.pos.x = -out.pos.x;\n");
        if (key && key->depth_minus_one) sp(&s, "  out.pos.z = (out.pos.z + out.pos.w) * 0.5f;\n");
        if (maxwell_dbg_vs && blob == maxwell_dbg_vs) sp(&s, "  if (iid < 64u && vid < 8u) { dbgout[iid * 8u + vid] = out.pos; dbgout[512u + iid * 8u + vid] = %s; }\n", (c->out_attr_mask & 2u) ? "out.v1" : "float4(0)");
        sp(&s, "  return out;\n}\n");
    } else if (stage == STAGE_FRAGMENT) {
        sp(&s, "  FOut o;\n");
        int r = 0;
        for (int rt = 0; rt < 8; rt++) {
            uint32_t m = (c->omap_target >> (rt * 4)) & 0xF;
            if (!m) continue;
            int kind = key ? key->rt_kind[rt] : 0;
            for (int comp = 0; comp < 4; comp++) {
                if (!(m & (1u << comp))) continue;
                if (dbg) {
                    sp(&s, comp == 3 ? "  o.c%d[%d] = 1.0f;\n" : "  o.c%d[%d] = dbgv;\n", rt, comp);
                } else if (r < 256 && c->reg_used[r]) {
                    if (kind == 0) sp(&s, "  o.c%d[%d] = as_type<float>(r%d);\n", rt, comp, r);
                    else sp(&s, "  o.c%d[%d] = r%d;\n", rt, comp, r);
                } else {
                    sp(&s, "  o.c%d[%d] = 0;\n", rt, comp);
                }
                r++;
            }
        }
        if (tint)
            sp(&s, "  if (ltint[0].w > 0.0f) { float3 g = o.c0.rgb; float l = dot(g, float3(0.299f, 0.587f, 0.114f));\n"
                   "    o.c0.rgb = mix(g, ltint[0].rgb * pow(l, ltint[1].w) + ltint[1].rgb * l, ltint[0].w); }\n");
        if (c->omap_depth) {
            if (c->reg_used[r + 1]) sp(&s, "  o.depth = as_type<float>(r%d);\n", r + 1);
            else sp(&s, "  o.depth = in.pos.z;\n");
        }
        sp(&s, "  return o;\n}\n");
    } else {
        sp(&s, "  return;\n}\n");
    }
    info->msl = s.buf;
    info->attr_mask = c->in_attr_mask;
    info->out_mask = stage == STAGE_FRAGMENT ? c->omap_target : c->out_attr_mask;
    free(c->body.buf);
    free(c);
    return info;
}

void maxwell_free(ShaderInfo *s) {
    if (!s) return;
    free(s->msl);
    free(s);
}

// The bytes of blob maxwell_translate reads: its headers and the code up to the end it finds (same scan), with the
// word after it (the scan looked at it). A translation depends on these, its key and max_size == 0x200 (fragment).
size_t maxwell_code_extent(const uint8_t *blob, size_t max_size, int stage) {
    size_t head = stage == STAGE_COMPUTE ? 0 : 0x80;
    if (max_size <= head) return max_size;
    const uint8_t *code = blob + head;
    size_t n = (max_size - head) / 8;
    if (n > 65536) n = 65536;
    size_t end = 0, i = 0;
    for (; i < n; i++) {
        uint64_t w = ((const uint64_t *)code)[i];
        if (i % 4 == 0) continue;
        if ((w & 0xfff0000000000000ull) == 0xe240000000000000ull && sbits(w, 20, 24) == -8 && end) break;
        if (w == 0 && i > 4) break;
        end = i + 1;
    }
    size_t words = i < n ? i + 1 : n;  // (through the word that ended the scan)
    return head + words * 8;
}

// Changes with every build of the translator (its output may change): saved translations of another build aren't used
// What the game's saved translations (nvn/vulkan/exec.c tcache) and setup's are labelled with: the Makefile's hash of
// the translator's sources (PREP_ID, also setup's identity: device.c prep_identity). It was this file's build date and
// time: every release (a fresh build) made players' saved translations look stale while setup, going by PREP_ID, was not
// due - the first kingdom loaded after an update translated ~2,800 shaders while playing (the owner, 2026-11-20).
// A build without it (no Makefile): its date and time, as before.
// GLSL's switch of blocks (Mesa's drivers: device.c): a jump leaves the switch with break, to the loop's end, instead of
// continue. Mesa (spirv_to_nir's nir_lower_continue_constructs, rewritten in 26.1) turns every continue of a loop into a
// flag guarding the code after it and rebuilds the whole shader's SSA: a large switch's hundreds of them made the
// shader preparation of a handheld on Mesa 26.3 (Legion Go 2) ~4x slower and ~12x the memory - one vertex shader 5 s
// and 1.9 GB instead of 1.4 s and 364 MB; the whole preparation, RADV on drm-shim: 198 s / 13 GB -> 47 s / 1.1 GB
// (Mesa 25: 72 -> 54 s). Not on NVIDIA's driver: it lost the device in a level with it ("ip invalid", as in the switch's
// note below). Part of the stamp: saved translations of the other kind aren't used.
bool maxwell_switch_break;

uint64_t maxwell_translator_stamp(void) {
#ifdef TRANSLATOR_ID
    static const char stamp[] = TRANSLATOR_ID;
#else
    static const char stamp[] = __DATE__ " " __TIME__;
#endif
    uint64_t h = 1469598103934665603ull ^ (sizeof(ShaderInfo) << 16 ^ sizeof(ShaderKey));
    for (const char *s = stamp; *s; s++) h = (h ^ (uint8_t)*s) * 1099511628211ull;
    if (maxwell_brx_table) h = (h ^ 0x4258u) * 1099511628211ull;
    return maxwell_switch_break ? (h ^ 0x5357u) * 1099511628211ull : h;
}

void maxwell_disassemble(const uint8_t *code, size_t max_size, int stage, void *file) {
    (void)code; (void)max_size; (void)stage; (void)file;
}
