// Button prompts for the controller in use (runtime/nvn/kbprompts.h).
//
// Captain Toad writes its button icons into its texts as the Switch's private-use characters (U+E0A0 A, U+E0A1 B,
// U+E0A7 ZR, U+E0B3 +, U+E0B4 -...), drawn from its own text font, MessageFont38.bffnt in each language's
// LayoutData/FontData.szs: one 512x1024 BC4 sheet of 51x60 cells, the icons among the letters. Two versions of it
// (the European languages' 139 glyphs, the American ones' 130). Nothing of it is shipped here: the sheets are read from
// the player's own files, and the game's texture is recognized at its upload by which of its cells are drawn (vulkan/
// textures.c). That texture then gets, while the player is on an Xbox or PlayStation controller or the keyboard / mouse
// (Auto follows the device used last), other icons in those cells:
// - a controller: the button that plays each Switch button (by the Controls tab's bindings: Switch A is the east
//   button, Xbox B, PlayStation circle), Kenney's outlined picture of it in the game's icon's place. A button Kenney
//   has no picture of is drawn in the game's own icon: its ring kept, its name in place of what was inside;
// - the keyboard / mouse: key caps with the bound keys, in the icons' style (dark outline, light face).
// The sticks: Kenney's, the keyboard's four keys (or the mouse, for the camera). The tutorials' pictures of the Joy-Con
// and the console: Kenney's mouse / DualSense / Xbox controller. The glyph sheet's levels: 0 nothing, ~128 the light part (the text's border colour on screen),
// 255 the dark part (the text's colour).
#include <pthread.h>
#include <stdatomic.h>
#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kbprompts.h"
#include "tegra.h"
#include "../input_bind.h"
#include "../input_players.h"
#include "../paths.h"
#include "../romfs_read.h"
#include "../rt.h"
#include "../settings.h"

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "../../third_party/imgui/imstb_truetype.h"

// ---------------------------------------------------------------- the game's sheets (read from the player's files)
typedef struct { uint32_t code, glyph; } CodeGlyph;
typedef struct {
    uint32_t w, h, cellw, cellh, cols, rows, glyphs;  // glyphs: one past the highest glyph index the font maps
    uint32_t sheets;  // (the Japanese text and title fonts: two, the layers of one texture; a glyph's: its index / (cols * rows))
    CodeGlyph *map;
    uint32_t nmap;
    uint64_t sig;  // (the font file's hash: the same font in several languages read once)
} FontRef;
#define MAX_FONTS 8
#define MAX_SHEETS 2
static struct {
    int state;  // 0 not read yet, 1 read, -1 not found
    FontRef f[MAX_FONTS];
    int n;
} ref;
static const FontRef *cur;  // the one the game's texture was found to be (kbprompts_identify)
// MessageNXIconFont38: the guide balloons' font (LayoutData/GuideBalloon), twelve button icons alone - A B X Y, the
// d-pad, L R ZL ZR - in one column, characters '0'.. ';' (a 64x1024 BC4 sheet)
static struct { int state; FontRef ref; } nx;
// TitleFont32: the title menu's buttons' font (ButtonSeasonParts' TxtSeason: PARTE 1...) - the VR page's word
// drawn in it (owner 2026-12-09). Its sheet (512x1024 BC4, as the text font's) recognized as it is uploaded and kept,
// never changed.
static FontRef g_title_ref[MAX_FONTS], g_title_font;
static int g_ntitle;
static uint8_t *g_title_px;  // (its texels, stored orientation; NULL: not uploaded yet)
#define NX_WHICH 100  // (kbprompts_identify's number for its sheet)

static uint16_t r16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t r32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static int cmp_code(const void *a, const void *b) {
    uint32_t x = ((const CodeGlyph *)a)->code, y = ((const CodeGlyph *)b)->code;
    return x < y ? -1 : x > y;
}

static bool parse_font(const uint8_t *f, size_t n, FontRef *out) {
    if (n < 0x40 || memcmp(f, "FFNT", 4)) return false;
    const uint8_t *finf = NULL;
    for (size_t i = 0; i + 4 <= n && i < 0x200; i++)
        if (!memcmp(f + i, "FINF", 4)) { finf = f + i; break; }
    if (!finf) return false;
    uint32_t tglp = r32(finf + 8 + 12);
    if (tglp < 8 || tglp + 0x20 > n || memcmp(f + tglp - 8, "TGLP", 4)) return false;
    const uint8_t *t = f + tglp;  // (offsets point at the section's data, past its 8-byte header)
    uint32_t cellw = t[0], cellh = t[1], sheets = t[2], fmt = r16(t + 10);
    uint32_t cols = r16(t + 12), rows = r16(t + 14), w = r16(t + 16), h = r16(t + 18);
    if (!sheets || sheets > MAX_SHEETS || fmt != 0xC || !cellw || !cellh || !cols || !rows) return false;
    FontRef r = {w, h, cellw, cellh, cols, rows, 0, sheets, NULL, 0, 1469598103934665603ull};
    for (size_t i = 0; i < n; i++) r.sig = (r.sig ^ f[i]) * 1099511628211ull;
    uint32_t cap = 0;
    uint32_t cmap = r32(finf + 28);
    // CMAP sections (offsets past their 8-byte header): first code, last code, method (0 direct, 1 table, 2 scan),
    // the next section, then the method's data
    for (unsigned maps = 0; cmap && maps < 64 && (size_t)cmap + 20 <= n; maps++) {
        uint32_t lo = r32(f + cmap), hi = r32(f + cmap + 4), method = r16(f + cmap + 8), next = r32(f + cmap + 12);
        const uint8_t *body = f + cmap + 16;
        uint32_t add = method == 2 ? r32(body) : hi >= lo ? hi - lo + 1 : 0;
        size_t need = method == 0 ? 2 : method == 1 ? (size_t)add * 2 : 4 + (size_t)add * 8;
        if (add > 0x10000 || (size_t)(body - f) + need > n) return free(r.map), false;
        if (r.nmap + add > cap) {
            cap = r.nmap + add + 64;
            CodeGlyph *m = realloc(r.map, cap * sizeof *m);
            if (!m) return free(r.map), false;
            r.map = m;
        }
        for (uint32_t i = 0; i < add; i++) {
            uint32_t code, glyph;
            if (method == 0) code = lo + i, glyph = r16(body) + i;
            else if (method == 1) { code = lo + i, glyph = r16(body + i * 2); if (glyph == 0xFFFF) continue; }
            else code = r32(body + 4 + i * 8), glyph = r16(body + 8 + i * 8);
            r.map[r.nmap++] = (CodeGlyph){code, glyph};
            if (glyph < cols * rows * sheets && glyph + 1 > r.glyphs) r.glyphs = glyph + 1;
        }
        cmap = next;
    }
    if (!r.nmap) return free(r.map), false;
    qsort(r.map, r.nmap, sizeof *r.map, cmp_code);
    *out = r;
    return true;
}

static int glyph_of(const FontRef *f, uint32_t code) {
    size_t lo = 0, hi = f->nmap;
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (f->map[m].code < code) lo = m + 1;
        else hi = m;
    }
    return lo < f->nmap && f->map[lo].code == code ? (int)f->map[lo].glyph : -1;
}

static uint8_t *read_host_file(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *p = len > 0 ? malloc((size_t)len) : NULL;
    if (p && fread(p, 1, (size_t)len, f) != (size_t)len) { free(p); p = NULL; }
    fclose(f);
    *n = p ? (size_t)len : 0;
    return p;
}

static void load_ref(void) {
    if (ref.state) return;
    ref.state = -1;
    static const char *const langs[] = {"USen", "EUen", "EUfr", "EUde", "EUes", "EUit", "EUnl", "EUru", "USes", "USfr",
                                        "KRko", "CNzh", "TWzh", "JPja"};
    char image[2048] = "extracted/romfs.bin";
    if (g_romfs_dir) {
        const char *slash = strrchr(g_romfs_dir, '/'), *back = strrchr(g_romfs_dir, '\\');
        if (back && (!slash || back > slash)) slash = back;
        if (slash) snprintf(image, sizeof image, "%.*s/romfs.bin", (int)(slash - g_romfs_dir), g_romfs_dir);
    }
    for (size_t i = 0; i < sizeof langs / sizeof *langs && ref.n < MAX_FONTS; i++) {
        char path[96], host[2200];
        snprintf(path, sizeof path, "LocalizedData/%s/LayoutData/FontData.szs", langs[i]);
        size_t n = 0, dn = 0, fn = 0;
        uint8_t *raw = NULL;
        if (g_romfs_dir) {  // (a folder install: the file itself; else the RomFS image)
            snprintf(host, sizeof host, "%s/%s", g_romfs_dir, path);
            raw = read_host_file(host, &n);
        }
        if (!raw) raw = romfs_read_file(image, path, &n);
        if (!raw) continue;
        uint8_t *d = yaz0_decode(raw, n, &dn);
        const uint8_t *arc = d ? d : raw;
        const uint8_t *font = sarc_find(arc, d ? dn : n, "MessageFont38.bffnt", &fn);
        FontRef r;
        if (font && parse_font(font, fn, &r)) {
            bool dup = false;
            for (int k = 0; k < ref.n && !dup; k++) dup = ref.f[k].sig == r.sig;
            if (dup) free(r.map);
            else {
                ref.f[ref.n++] = r;
                ref.state = 1;
                LOG("[prompts] the text font's icons: %u %ux%u sheet(s), %ux%u cells, %u glyphs (%s)\n", r.sheets, r.w, r.h,
                    r.cellw, r.cellh, r.glyphs, langs[i]);
            }
        }
        const uint8_t *tf = g_ntitle < MAX_FONTS ? sarc_find(arc, d ? dn : n, "TitleFont32.bffnt", &fn) : NULL;
        if (tf && parse_font(tf, fn, &r)) {
            bool dup = false;
            for (int k = 0; k < g_ntitle && !dup; k++) dup = g_title_ref[k].sig == r.sig;
            if (dup) free(r.map);
            else g_title_ref[g_ntitle++] = r;
        }
        const uint8_t *nxf = nx.state ? NULL : sarc_find(arc, d ? dn : n, "MessageNXIconFont38.bffnt", &fn);
        if (nxf && parse_font(nxf, fn, &nx.ref)) {
            nx.state = 1;
            LOG("[prompts] the balloons' icon font: %ux%u sheet, %u glyphs\n", nx.ref.w, nx.ref.h, nx.ref.glyphs);
        }
        free(d);
        free(raw);
    }
    if (ref.state < 0) LOG("[prompts] the game's text font wasn't found: the game's own button icons stay\n");
}

bool kbprompts_candidate(uint32_t w, uint32_t h, uint32_t bw, uint32_t bh, uint32_t bpb, uint32_t layers) {
    if (bw != 4 || bh != 4) return false;
    if (layers > 1) return layers == 2 && w == 1024 && h == 1024 && bpb == 8;  // (the Japanese font's two sheets)
    if (w == 512 && h == 1024 && bpb == 8) return true;  // (the font's sheet, BC4: before reading the font)
    if (w == 64 && h == 1024 && bpb == 8) return true;  // (the balloons' icon font's sheet)
    if (w == 200 && h == 128 && (bpb == 16 || bpb == 8)) return true;  // (the tutorials' pictures of the Switch)
    if (w == 24 && h == 24 && bpb == 8) return true;  // (their dot)
    if (w == 304 && h == 160 && bpb == 16) return true;  // (its VR page's goggles, BC3: the options button's word)
    if ((w == 304 || w == 400) && h == 240 && bpb == 16) return true;  // (the one / two players cards, BC5)
    if (((w == 232 && h == 113) || (w == 32 && h == 32)) && bpb == 16) return true;  // (its Labo logo and its X, BC5)
    return bpb == 16 && w == h && (w == 64 || w == 74 || w == 128);  // (the layouts' button pictures, BC5)
}

// The game's texture is recognized by its grid: the cells of the font's glyphs (in the grid's order: glyph 0, 1,
// 2...) drawn, the rest empty. A few of the font's cells are empty (the space) or barely drawn (a full stop), and a
// font of the other version has 9 glyphs more or fewer: a texture matches the font with the fewest glyphs that covers
// what is drawn, missing at most a few of them.
static void bc4_decode(const uint8_t *b, uint8_t out[16]);
static void cell_ink(const FontRef *f, const uint8_t *blocks, uint32_t wb, uint32_t hb, uint32_t *ink) {
    uint32_t H = hb * 4, sw = f->cellw + 1, sh = f->cellh + 1;
    memset(ink, 0, f->cols * f->rows * sizeof *ink);
    for (uint32_t by = 0; by < hb; by++)
        for (uint32_t bx = 0; bx < wb; bx++) {
            uint8_t v[16];
            bc4_decode(blocks + ((size_t)by * wb + bx) * 8, v);
            for (int i = 0; i < 16; i++) {
                uint32_t x = bx * 4 + i % 4, y = H - 1 - (by * 4 + i / 4), col = x / sw, row = y / sh;  // (y from the top)
                if (v[i] > 128 && col < f->cols && row < f->rows) ink[row * f->cols + col]++;
            }
        }
}
#define INKED 12  // (pixels: a drawn cell; a full stop has about 40)

// The texture (its layers one after another) is the font's sheets: its glyphs' cells drawn but a few, the rest empty
static bool font_match(const FontRef *f, const uint8_t *blocks, uint32_t wb, uint32_t hb, uint32_t layers, uint32_t *missing) {
    if (wb * 4 != f->w || hb * 4 != f->h || layers != f->sheets) return false;
    uint32_t n = f->cols * f->rows, *ink = malloc(n * sizeof *ink), extra = 0;
    if (!ink) return false;
    *missing = 0;
    for (uint32_t s = 0; s < layers; s++) {
        cell_ink(f, blocks + (size_t)s * wb * hb * 8, wb, hb, ink);
        for (uint32_t i = 0; i < n; i++) {
            bool drawn = ink[i] > INKED, glyph = s * n + i < f->glyphs;
            if (glyph && !drawn) ++*missing;
            if (!glyph && drawn) extra++;
        }
    }
    free(ink);
    if (getenv("CTOAD_LOG_PROMPTS"))
        LOG("[prompts] a %ux%u BC4 texture (%u layers) against a %u-glyph font: %u missing, %u extra\n", f->w, f->h, layers,
            f->glyphs, *missing, extra);
    return !extra && *missing <= 4;
}
// The sheets' texels (malloc'd; stored orientation, one sheet after another)
static uint8_t *sheet_texels(const uint8_t *blocks, uint32_t wb, uint32_t hb, uint32_t layers) {
    uint32_t W = wb * 4;
    uint8_t *o = malloc((size_t)W * hb * 4 * layers);
    for (uint32_t by = 0; o && by < hb * layers; by++)
        for (uint32_t bx = 0; bx < wb; bx++) {
            uint8_t v[16];
            bc4_decode(blocks + ((size_t)by * wb + bx) * 8, v);
            for (int i = 0; i < 16; i++) o[(size_t)(by * 4 + i / 4) * W + bx * 4 + i % 4] = v[i];
        }
    return o;
}
static void keep_originals(const uint8_t *blocks, uint32_t wb, uint32_t hb);

static int pic_identify(const uint8_t *blocks, uint32_t wb, uint32_t hb, uint32_t bpb);
int kbprompts_identify(const uint8_t *blocks, uint32_t wb, uint32_t hb, uint32_t bpb, uint32_t layers) {
    if (bpb == 8 && wb * 4 == 64 && hb * 4 == 1024) {  // (the balloons' icon font: its twelve cells drawn, the rest empty)
        load_ref();
        if (nx.state != 1) return 0;
        uint32_t n = nx.ref.cols * nx.ref.rows, *ink = malloc(n * sizeof *ink), missing = 0, extra = 0;
        if (!ink) return 0;
        cell_ink(&nx.ref, blocks, wb, hb, ink);
        for (uint32_t i = 0; i < n; i++) {
            if (i < nx.ref.glyphs && ink[i] <= INKED) missing++;
            if (i >= nx.ref.glyphs && ink[i] > INKED) extra++;
        }
        free(ink);
        if (missing || extra) return 0;
        LOG("[prompts] the balloons' icon font's sheet found\n");
        return NX_WHICH;
    }
    if (layers <= 1 && (bpb != 8 || wb * 4 != 512 || hb * 4 != 1024)) return pic_identify(blocks, wb, hb, bpb);
    load_ref();
    if (ref.state != 1) return 0;
    const FontRef *best = NULL;
    uint32_t best_off = 0;
    for (int k = 0; k < ref.n; k++) {
        const FontRef *f = &ref.f[k];
        uint32_t missing;
        if (!font_match(f, blocks, wb, hb, layers, &missing)) continue;
        if (!best || f->glyphs < best->glyphs) best = f, best_off = missing;
    }
    if (!best) {  // (the title menu's buttons' font: kept for the VR page's word, left as it is)
        for (int k = 0; k < g_ntitle && !g_title_px; k++) {
            const FontRef *f = &g_title_ref[k];
            uint32_t missing;
            if (!font_match(f, blocks, wb, hb, layers, &missing)) continue;
            uint8_t *o = sheet_texels(blocks, wb, hb, layers);
            if (!o) return 0;
            g_title_font = *f;
            g_title_px = o;
            LOG("[prompts] the title menu's buttons' font found (%u glyphs): the VR page's word in it\n", f->glyphs);
        }
        return 0;
    }
    cur = best;
    keep_originals(blocks, wb, hb);
    LOG("[prompts] the text font's sheet found (%u glyphs, %u empty): its button icons can change\n", best->glyphs,
        best_off);
    return 1;
}

// ---------------------------------------------------------------- which icons
enum { STYLE_GAME = 0, STYLE_KEYBOARD, STYLE_XBOX, STYLE_PLAYSTATION };
// the device used last: 1 keyboard / mouse, 0 controller, 2 the touch screen (a handheld's: the controller's icons, the
// touch's a finger - owner 2026-12-16), -1 none yet
static _Atomic int g_last_kb = -1;
static _Atomic bool g_ever;         // icons other than the game's were wanted once (from then on the sheet is looked after)
void kbprompts_note_device(bool keyboard) {
    g_last_kb = keyboard;
}
void kbprompts_note_touch(void) {
    g_last_kb = 2;
}

static int pad_style(void) {
    extern int input_pad_family(void);  // runtime/hle/input.c: 1 Xbox, 2 PlayStation, 0 Nintendo / other
    int f = input_pad_family();
    return f == 1 ? STYLE_XBOX : f == 2 ? STYLE_PLAYSTATION : STYLE_GAME;
}
static int p2_style(void);
static int wanted_style_p1(void) {
    switch (g_settings.prompts) {
    case PROMPTS_KEYBOARD: return STYLE_KEYBOARD;
    case PROMPTS_SWITCH: return STYLE_GAME;
    case PROMPTS_XBOX: return STYLE_XBOX;
    case PROMPTS_PLAYSTATION: return STYLE_PLAYSTATION;
    default: return g_last_kb == 1 ? STYLE_KEYBOARD : pad_style();
    }
}
// Player 2's while a tutorial shows its text (hle/captain_toad.c ct_text_player: with two players on different
// devices it goes from one player's to the other's - owner 2026-12-13)
// The balloons' pictures and font are drawn for the balloons' player (hle/captain_toad.c ct_balloon_player), and
// some pictures for one player always (k_pics' player): g_style_for while they are (kbprompts_generation_for,
// kbprompts_apply) - FOR_TEXT the tutorials' player, FOR_BALLOON the balloons', else 1 + the player
enum { FOR_TEXT, FOR_BALLOON, FOR_P1, FOR_P2 };
static _Thread_local int g_style_for;
static int style_player(void) {
    extern int ct_text_player(void), ct_balloon_player(void);
    return g_style_for == FOR_P1 ? 0 : g_style_for == FOR_P2 ? 1 : g_style_for == FOR_BALLOON ? ct_balloon_player() : ct_text_player();
}
// Player 1's own with two players (wanted_style_p1 is the device used last - player 2's, as soon as player 2 plays:
// a balloon of player 1's had player 2's button then, owner 2026-12-13); for what is player 1's (FOR_P1) and while a
// tutorial or a balloon takes the two players' turns - else as ever
static int p1_style_two(int style);
static int p1_style(void) {
    extern uint32_t input_p2_id(void);
    extern bool ct_two_players(void);
    return input_p2_id() && ct_two_players() ? p1_style_two(wanted_style_p1()) : wanted_style_p1();
}
static int wanted_style(void) {
    extern bool ct_turns_active(bool balloon);
    if (style_player() == 1) return p2_style();
    return g_style_for == FOR_P1 || ct_turns_active(g_style_for == FOR_BALLOON) ? p1_style() : wanted_style_p1();
}

bool kbprompts_active(void) {
    if (g_ever) return true;
    int st = wanted_style();
    if (st == STYLE_GAME) return false;
    g_ever = true;
    LOG("[prompts] %s icons on\n", st == STYLE_KEYBOARD ? "keyboard / mouse" : st == STYLE_XBOX ? "Xbox" : "PlayStation");
    return true;
}

// One player's, whatever a tutorial shows now (hle/captain_toad.c guide_text_sync)
int kbprompts_resolved_for(int player) {
    int st = player ? p2_style() : p1_style();
    return st == STYLE_KEYBOARD ? PROMPTS_KEYBOARD : st == STYLE_XBOX ? PROMPTS_XBOX :
           st == STYLE_PLAYSTATION ? PROMPTS_PLAYSTATION : PROMPTS_SWITCH;
}
int kbprompts_resolved(void) {
    int st = wanted_style();
    return st == STYLE_KEYBOARD ? PROMPTS_KEYBOARD : st == STYLE_XBOX ? PROMPTS_XBOX :
           st == STYLE_PLAYSTATION ? PROMPTS_PLAYSTATION : PROMPTS_SWITCH;
}

// Player 1's, whoever the tutorial's turn is (hle/captain_toad.c: the tutorial shown changes with it)
bool kbprompts_touch_p1(void) {
    if (g_last_kb != 2) return false;
    int st = wanted_style_p1();
    return st == STYLE_XBOX || st == STYLE_PLAYSTATION;
}
// The touch screen used last, player 1's tutorials and icons with a controller's (hle/ct_texts.c: the touch's sentences)
bool kbprompts_touch(void) {
    if (g_last_kb != 2 || style_player() != 0) return false;
    int st = wanted_style();
    return st == STYLE_XBOX || st == STYLE_PLAYSTATION;
}

// The DualSense aiming the cursor with its touchpad (Accessibility > "Move the cursor with", hle/input.c input_ct_aim):
// the console's picture - the touch screen, the game's touch - is the touchpad then (owner 2026-12-09)
static bool ds_touchpad(void) {
    extern int input_ct_aim(void), input_p2_aim(void);
    return (style_player() == 1 ? input_p2_aim() : input_ct_aim()) == 2;
}
// Player 2's icons: its controller's, or the one's it would get; none there, player 1's kind - and with player 1 on the
// keyboard and mouse a controller's still. The keyboard and mouse when they are player 2's (f 3).
static int p2_style(void) {
    if (g_settings.prompts == PROMPTS_SWITCH) return STYLE_GAME;
    if (g_settings.prompts == PROMPTS_XBOX) return STYLE_XBOX;
    if (g_settings.prompts == PROMPTS_PLAYSTATION) return STYLE_PLAYSTATION;
    int f = input_p2_id() ? input_p2_family() : input_p2_candidate() ? input_p2_candidate_family() : -1;
    if (f == 3) return STYLE_KEYBOARD;
    if (f >= 0) return f == 1 ? STYLE_XBOX : f == 2 ? STYLE_PLAYSTATION : STYLE_GAME;
    int own = pad_style();
    return own != STYLE_GAME || wanted_style_p1() != STYLE_KEYBOARD ? own : STYLE_XBOX;
}
// Player 1's on the one / two players cards: what it will have once player 2 has its device
static int p1_style_two(int style) {
    if (g_settings.prompts != PROMPTS_AUTO) return style;
    if (input_p2_takes_primary()) return STYLE_KEYBOARD;
    return p2_style() == STYLE_KEYBOARD ? pad_style() : style;
}
static uint8_t *g_orig;  // (below: the text font's sheet as the game uploaded it)
// Captain Toad's assist mode, player 1's icons (owner 2026-12-14): the game draws its sideways left Joy-Con's - its ▶
// the action (pulling a turnip), its one stick looking around too - which came out as the d-pad's key (an arrow) and
// the left stick's (WASD, Toad's walk). Player 1's controls are a whole controller's there (hle/input.c joycon_sideways:
// any face button is ▶, the right stick looks): ▶ is A, the stick the right one.
static bool kb_right_alone(void) {  // (the tutorial shown has the right Joy-Con alone: pad_pic)
    extern bool ct_guide_right_alone(void);
    return game_is_captain_toad() && ct_guide_right_alone();
}
static bool sideways_p1(void) {
    extern bool ct_shared_play(void);
    return game_is_captain_toad() && ct_shared_play() && style_player() == 0;
}
uint32_t kbprompts_generation(void) {
    uint32_t h = 2166136261u;  // the bindings' signature: a rebind redraws the icons
    for (int i = 0; i < BIND_KEY_COUNT; i++) h = (h ^ (uint16_t)g_bind_key[i]) * 16777619u;
    for (int i = 0; i < BIND_PAD_COUNT; i++) h = (h ^ (uint16_t)bind_prompt_host(i)) * 16777619u;
    h = (h ^ (uint32_t)(cur && g_orig) ^ (uint32_t)(g_title_px != NULL) << 1 ^
         (uint32_t)(wanted_style() == STYLE_PLAYSTATION && ds_touchpad()) << 2 ^ (uint32_t)p2_style() << 3 ^ (uint32_t)p1_style_two(wanted_style_p1()) << 5 ^ (uint32_t)kb_right_alone() << 8) * 16777619u;  // (the text font's sheet known: the title menu's words redrawn in it)
    extern bool ct_shared_ride(void);
    const bool ride = game_is_captain_toad() && ct_shared_ride();
    return (h << 5 | (uint32_t)ride << 3 | (uint32_t)sideways_p1() << 2 | (uint32_t)wanted_style()) | 0x80000000u;
}
// The text font's sheet's: the above and the touch screen's finger (bit 4) - only that sheet has it, so a touch redraws
// nothing else (the Joy-Con's pictures, the balloons' font), and its sheet is built ahead with the others (prebuild_thread:
// a touch on the Legion Go 2 drew them all again, 100-160 ms, owner 2026-12-16)
#define GEN_TOUCH 16u
static uint32_t sheet_generation(void) { return kbprompts_generation() | (kbprompts_touch() ? GEN_TOUCH : 0); }
static _Thread_local bool g_build_touch;  // (build: the sheet being drawn is the touch's - its gen's GEN_TOUCH)

// ---------------------------------------------------------------- drawing (a cell's levels, 0..1, y down)
// 0 nothing, MID the icons' light part, INK their dark part (the sheet's 0, ~128, 255)
typedef struct { float *a; int w, h; } Canvas;
#define INK 1.0f
#define MID 0.5f

static void put(Canvas *c, int x, int y, float cov, float lv) {
    if (x < 0 || y < 0 || x >= c->w || y >= c->h || cov <= 0) return;
    float *p = &c->a[y * c->w + x];
    if (cov > 1) cov = 1;
    *p += (lv - *p) * cov;
}

typedef bool (*Inside)(const float *s, float x, float y);
// 4x4 samples per pixel over the shape's bounds
static void shape(Canvas *c, float x0, float y0, float x1, float y1, Inside in, const float *s, float lv) {
    for (int y = (int)floorf(y0); y <= (int)ceilf(y1); y++)
        for (int x = (int)floorf(x0); x <= (int)ceilf(x1); x++) {
            int hit = 0;
            for (int j = 0; j < 4; j++)
                for (int i = 0; i < 4; i++) hit += in(s, x + (i + 0.5f) / 4, y + (j + 0.5f) / 4);
            put(c, x, y, hit / 16.0f, lv);
        }
}

static bool in_rrect(const float *s, float x, float y) {  // s: x0 y0 x1 y1 radius
    if (x < s[0] || x > s[2] || y < s[1] || y > s[3]) return false;
    float r = s[4], cx = fminf(fmaxf(x, s[0] + r), s[2] - r), cy = fminf(fmaxf(y, s[1] + r), s[3] - r);
    return (x - cx) * (x - cx) + (y - cy) * (y - cy) <= r * r;
}
static void rrect(Canvas *c, float x0, float y0, float x1, float y1, float r, float lv) {
    if (x1 <= x0 || y1 <= y0) return;
    r = fminf(r, fminf(x1 - x0, y1 - y0) / 2);
    float s[5] = {x0, y0, x1, y1, r};
    shape(c, x0, y0, x1, y1, in_rrect, s, lv);
}
static void disc(Canvas *c, float cx, float cy, float r, float lv) { rrect(c, cx - r, cy - r, cx + r, cy + r, r, lv); }

static bool in_tri(const float *s, float x, float y) {  // s: three corners
    float d1 = (x - s[2]) * (s[1] - s[3]) - (s[0] - s[2]) * (y - s[3]);
    float d2 = (x - s[4]) * (s[3] - s[5]) - (s[2] - s[4]) * (y - s[5]);
    float d3 = (x - s[0]) * (s[5] - s[1]) - (s[4] - s[0]) * (y - s[1]);
    return !((d1 < 0 || d2 < 0 || d3 < 0) && (d1 > 0 || d2 > 0 || d3 > 0));
}
static void tri(Canvas *c, float ax, float ay, float bx, float by, float cx, float cy, float lv) {
    float s[6] = {ax, ay, bx, by, cx, cy};
    shape(c, fminf(ax, fminf(bx, cx)), fminf(ay, fminf(by, cy)), fmaxf(ax, fmaxf(bx, cx)), fmaxf(ay, fmaxf(by, cy)),
          in_tri, s, lv);
}
// an arrow head pointing dir (0 up, 1 down, 2 left, 3 right) in the square of size r around (cx, cy)
static void arrow(Canvas *c, float cx, float cy, float r, int dir, float lv) {
    float h = r * 0.87f;
    if (dir == 0) tri(c, cx, cy - h, cx - r, cy + h * 0.75f, cx + r, cy + h * 0.75f, lv);
    else if (dir == 1) tri(c, cx, cy + h, cx - r, cy - h * 0.75f, cx + r, cy - h * 0.75f, lv);
    else if (dir == 2) tri(c, cx - h, cy, cx + h * 0.75f, cy - r, cx + h * 0.75f, cy + r, lv);
    else tri(c, cx + h, cy, cx - h * 0.75f, cy - r, cx - h * 0.75f, cy + r, lv);
}

static bool in_capsule(const float *s, float x, float y) {  // s: ends (x0 y0) (x1 y1), radius
    float dx = s[2] - s[0], dy = s[3] - s[1], l = dx * dx + dy * dy;
    float t = l > 0 ? ((x - s[0]) * dx + (y - s[1]) * dy) / l : 0;
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    float px = s[0] + t * dx - x, py = s[1] + t * dy - y;
    return px * px + py * py <= s[4] * s[4];
}
static void capsule(Canvas *c, float x0, float y0, float x1, float y1, float r, float lv) {
    float s[5] = {x0, y0, x1, y1, r};
    shape(c, fminf(x0, x1) - r, fminf(y0, y1) - r, fmaxf(x0, x1) + r, fmaxf(y0, y1) + r, in_capsule, s, lv);
}

// The light border the game's glyphs have around their dark part (~3 px at this size), for what is drawn here
// from nothing (the keyboard's caps)
static void outline(Canvas *c, float r) {
    int R = (int)ceilf(r) + 1;
    float *src = malloc((size_t)c->w * c->h * sizeof *src);
    if (!src) return;
    memcpy(src, c->a, (size_t)c->w * c->h * sizeof *src);
    for (int y = 0; y < c->h; y++)
        for (int x = 0; x < c->w; x++) {
            if (src[y * c->w + x] >= MID) continue;
            float best = 1e9f;
            for (int j = -R; j <= R; j++)
                for (int i = -R; i <= R; i++) {
                    int xx = x + i, yy = y + j;
                    if (xx < 0 || yy < 0 || xx >= c->w || yy >= c->h || src[yy * c->w + xx] < MID * 0.9f) continue;
                    float d = sqrtf((float)(i * i + j * j));
                    if (d < best) best = d;
                }
            float cov = r + 0.5f - best;
            if (cov > 0) {
                float v = MID * fminf(cov, 1);
                if (v > c->a[y * c->w + x]) c->a[y * c->w + x] = v;
            }
        }
    free(src);
}

// ---------------------------------------------------------------- text: the font's own letters, or Roboto
static uint8_t *g_orig;  // the sheet's texels as the game has them (stored orientation: bottom row first)
static uint32_t g_W, g_H;
static float orig_at(int g, int x, int y) {  // glyph g's cell, (x, y) from its top left: 0..1
    uint32_t sw = cur->cellw + 1, sh = cur->cellh + 1, per = cur->cols * cur->rows;
    uint32_t sheet = (uint32_t)g / per, col = (uint32_t)g % per % cur->cols, row = (uint32_t)g % per / cur->cols;
    if (x < 0 || y < 0 || (uint32_t)x >= sw || (uint32_t)y >= sh) return 0;
    uint32_t X = col * sw + (uint32_t)x, Y = row * sh + (uint32_t)y;
    if (X >= g_W || Y >= g_H || sheet >= cur->sheets) return 0;
    return g_orig[((size_t)sheet * g_H + g_H - 1 - Y) * g_W + X] / 255.0f;
}
// a letter's dark part (its light border left out): coverage 0..1
static float letter_cov(int g, float x, float y) {
    int xi = (int)floorf(x), yi = (int)floorf(y);
    float fx = x - xi, fy = y - yi;
    float v = (orig_at(g, xi, yi) * (1 - fx) + orig_at(g, xi + 1, yi) * fx) * (1 - fy) +
              (orig_at(g, xi, yi + 1) * (1 - fx) + orig_at(g, xi + 1, yi + 1) * fx) * fy;
    v = (v - 0.62f) / 0.3f;
    return v < 0 ? 0 : v > 1 ? 1 : v;
}
static void letter_box(int g, int *x0, int *y0, int *x1, int *y1) {  // where its dark part is
    uint32_t sw = cur->cellw + 1, sh = cur->cellh + 1;
    *x0 = (int)sw, *y0 = (int)sh, *x1 = -1, *y1 = -1;
    for (uint32_t y = 0; y < sh; y++)
        for (uint32_t x = 0; x < sw; x++)
            if (orig_at(g, (int)x, (int)y) > 0.75f) {
                if ((int)x < *x0) *x0 = (int)x;
                if ((int)x > *x1) *x1 = (int)x;
                if ((int)y < *y0) *y0 = (int)y;
                if ((int)y > *y1) *y1 = (int)y;
            }
}

static stbtt_fontinfo g_font;
static int g_font_ok = -1;
static uint8_t *g_font_data;
static bool font_ready(void) {
    if (g_font_ok >= 0) return g_font_ok;
    g_font_ok = 0;
    char path[1024];
    if (!rt_resource("Roboto-Medium.ttf", "third_party/imgui/misc/fonts/Roboto-Medium.ttf", path, sizeof path)) return false;
    size_t n = 0;
    g_font_data = read_host_file(path, &n);
    if (g_font_data && stbtt_InitFont(&g_font, g_font_data, stbtt_GetFontOffsetForIndex(g_font_data, 0))) g_font_ok = 1;
    if (!g_font_ok) LOG("[prompts] the menu font couldn't be read: key caps without names\n");
    return g_font_ok;
}

// Roboto: text centered on (cx, cy), its capitals at most maxh tall and the whole at most maxw wide
static void text_roboto(Canvas *c, const char *s, float cx, float cy, float maxw, float maxh, float lv) {
    if (!*s || !font_ready()) return;
    const float CAP = 0.711f;  // (Roboto's capitals: 0.711 of the em)
    float em = maxh / CAP, scale = stbtt_ScaleForMappingEmToPixels(&g_font, em), width = 0;
    for (const char *p = s; *p; p++) {
        int adv, lsb;
        stbtt_GetCodepointHMetrics(&g_font, (unsigned char)*p, &adv, &lsb);
        width += adv * scale + (p[1] ? stbtt_GetCodepointKernAdvance(&g_font, (unsigned char)*p, (unsigned char)p[1]) * scale : 0);
    }
    if (width > maxw) { em *= maxw / width; scale = stbtt_ScaleForMappingEmToPixels(&g_font, em); width = maxw; }
    float pen = cx - width / 2, base = cy + CAP * em / 2;
    for (const char *p = s; *p; p++) {
        int ch = (unsigned char)*p, adv, lsb, x0, y0, x1, y1;
        stbtt_GetCodepointHMetrics(&g_font, ch, &adv, &lsb);
        float fx = pen - floorf(pen);
        stbtt_GetCodepointBitmapBoxSubpixel(&g_font, ch, scale, scale, fx, 0, &x0, &y0, &x1, &y1);
        int gw = x1 - x0, gh = y1 - y0;
        if (gw > 0 && gh > 0) {
            uint8_t *g = calloc((size_t)gw * gh, 1);
            stbtt_MakeCodepointBitmapSubpixel(&g_font, g, gw, gh, gw, scale, scale, fx, 0, ch);
            int ox = (int)floorf(pen) + x0, oy = (int)lroundf(base) + y0;
            for (int y = 0; y < gh; y++)
                for (int x = 0; x < gw; x++) put(c, ox + x, oy + y, g[y * gw + x] / 255.0f, lv);
            free(g);
        }
        pen += adv * scale + (p[1] ? stbtt_GetCodepointKernAdvance(&g_font, ch, (unsigned char)p[1]) * scale : 0);
    }
}

// Text centered on (cx, cy), at most maxw x maxh: in the font's own letters (as the game's icons have them) when it
// has them all, else in Roboto. Capitals and digits share one height (the tallest of them), so "R2" stays level.
static bool g_roboto;  // (the layouts' pictures: always Roboto, the sheet's letters may not be known yet)
static void text(Canvas *c, const char *s, float cx, float cy, float maxw, float maxh, float lv) {
    size_t n = strlen(s);
    if (!n || n > 8) return;
    if (g_roboto || !cur || !g_orig) { text_roboto(c, s, cx, cy, maxw, maxh, lv); return; }
    int g[8], bx0[8], by0[8], bx1[8], by1[8], top = 1 << 30, bot = -1;
    float width = 0;
    for (size_t i = 0; i < n; i++) {
        g[i] = glyph_of(cur, (unsigned char)s[i]);
        if (g[i] < 0) { text_roboto(c, s, cx, cy, maxw, maxh, lv); return; }
        letter_box(g[i], &bx0[i], &by0[i], &bx1[i], &by1[i]);
        if (bx1[i] < 0) { text_roboto(c, s, cx, cy, maxw, maxh, lv); return; }
        if (by0[i] < top) top = by0[i];
        if (by1[i] > bot) bot = by1[i];
    }
    float tall = (float)(bot - top + 1), gap = tall * 0.1f;
    for (size_t i = 0; i < n; i++) width += (float)(bx1[i] - bx0[i] + 1) + (i + 1 < n ? gap : 0);
    float k = fminf(maxh / tall, maxw / width);  // (destination pixels per source pixel)
    float pen = cx - width * k / 2, y0 = cy - tall * k / 2;
    for (size_t i = 0; i < n; i++) {
        float w = (float)(bx1[i] - bx0[i] + 1) * k;
        for (int y = (int)floorf(y0); y <= (int)ceilf(y0 + tall * k); y++)
            for (int x = (int)floorf(pen); x <= (int)ceilf(pen + w); x++) {
                float cov = 0;  // (3x3 samples per pixel)
                for (int j = 0; j < 3; j++)
                    for (int ii = 0; ii < 3; ii++) {
                        float sx = bx0[i] + (x + (ii + 0.5f) / 3 - pen) / k, sy = top + (y + (j + 0.5f) / 3 - y0) / k;
                        if (sx >= bx0[i] - 1 && sx <= bx1[i] + 1) cov += letter_cov(g[i], sx - 0.5f, sy - 0.5f);
                    }
                put(c, x, y, cov / 9, lv);
            }
        pen += w + gap * k;
    }
}

// ---------------------------------------------------------------- the game's icon as a frame
// The game's icon in glyph g's cell, with what was inside its ring (or its rounded frame) taken out: the ring is the
// dark part joined to the outside (through the light border), the inside all the rest of it. A filled icon (a dark
// disc with a light letter: U+E0E0..) gets its inside dark, the others light. Gives the inside's box and what to draw
// in it with (the other level).
typedef struct { float x0, y0, x1, y1, lv, bg; } Inner;  // (lv: to draw with; bg: the inside's own level)
static bool frame_of(Canvas *c, int g, Inner *in) {
    int w = c->w, h = c->h, n = w * h;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) c->a[y * w + x] = orig_at(g, x, y);
    uint8_t *k = calloc((size_t)n, 1);  // 1 outside, 2 ring
    int *stack = malloc((size_t)n * sizeof *stack), sp = 0;
    if (!k || !stack) { free(k); free(stack); return false; }
    const float DARK = 0.75f;
    for (int x = 0; x < w; x++) for (int e = 0; e < 2; e++) { int i = (e ? h - 1 : 0) * w + x; if (c->a[i] < DARK && !k[i]) k[i] = 1, stack[sp++] = i; }
    for (int y = 0; y < h; y++) for (int e = 0; e < 2; e++) { int i = y * w + (e ? w - 1 : 0); if (c->a[i] < DARK && !k[i]) k[i] = 1, stack[sp++] = i; }
    while (sp) {
        int i = stack[--sp], x = i % w, y = i / w;
        int nb[4] = {x > 0 ? i - 1 : -1, x + 1 < w ? i + 1 : -1, y > 0 ? i - w : -1, y + 1 < h ? i + w : -1};
        for (int d = 0; d < 4; d++)
            if (nb[d] >= 0 && !k[nb[d]] && c->a[nb[d]] < DARK) k[nb[d]] = 1, stack[sp++] = nb[d];
    }
    for (int i = 0; i < n; i++) {  // the ring: dark pixels next to the outside, and the dark joined to them
        if (k[i] || c->a[i] < DARK) continue;
        int x = i % w, y = i / w;
        bool edge = (x > 0 && k[i - 1] == 1) || (x + 1 < w && k[i + 1] == 1) || (y > 0 && k[i - w] == 1) || (y + 1 < h && k[i + w] == 1);
        if (edge) k[i] = 2, stack[sp++] = i;
    }
    while (sp) {
        int i = stack[--sp], x = i % w, y = i / w;
        int nb[4] = {x > 0 ? i - 1 : -1, x + 1 < w ? i + 1 : -1, y > 0 ? i - w : -1, y + 1 < h ? i + w : -1};
        for (int d = 0; d < 4; d++)
            if (nb[d] >= 0 && !k[nb[d]] && c->a[nb[d]] >= DARK) k[nb[d]] = 2, stack[sp++] = nb[d];
    }
    int ring = 0, inside = 0, ix0 = w, iy0 = h, ix1 = -1, iy1 = -1, ox0 = w, oy0 = h, ox1 = -1, oy1 = -1;
    for (int i = 0; i < n; i++) {
        int x = i % w, y = i / w;
        if (k[i] == 1) continue;
        if (x < ox0) ox0 = x;
        if (x > ox1) ox1 = x;
        if (y < oy0) oy0 = y;
        if (y > oy1) oy1 = y;
        if (k[i] == 2) { ring++; continue; }
        inside++;
        if (x < ix0) ix0 = x;
        if (x > ix1) ix1 = x;
        if (y < iy0) iy0 = y;
        if (y > iy1) iy1 = y;
    }
    bool ok = ring > 0 && inside > 0;
    bool filled = ok && ring > (ring + inside) * 6 / 10;
    if (ok) {
        // (a filled icon's light letter has a soft edge darker than the threshold, counted with the disc: what of
        // the disc isn't fully dark within 2 px of the inside goes too, or the old letter shows faintly)
        if (filled)
            for (int i = 0; i < n; i++) {
                if (k[i] != 2 || c->a[i] >= 0.97f) continue;
                int x = i % w, y = i / w;
                bool near = false;
                for (int j = -2; j <= 2 && !near; j++)
                    for (int ii = -2; ii <= 2 && !near; ii++) {
                        int xx = x + ii, yy = y + j;
                        near = xx >= 0 && yy >= 0 && xx < w && yy < h && !k[yy * w + xx];
                    }
                if (near) c->a[i] = INK;
            }
        for (int i = 0; i < n; i++)
            if (!k[i]) c->a[i] = filled ? INK : MID;
        if (filled) {  // (the inside: the disc less a margin as wide as a ring)
            float mx = (ox1 - ox0 + 1) * 0.2f, my = (oy1 - oy0 + 1) * 0.2f;
            *in = (Inner){ox0 + mx, oy0 + my, ox1 + 1 - mx, oy1 + 1 - my, MID, INK};
        } else {
            float mx = (ix1 - ix0 + 1) * 0.08f, my = (iy1 - iy0 + 1) * 0.08f;
            *in = (Inner){ix0 + mx, iy0 + my, ix1 + 1 - mx, iy1 + 1 - my, INK, MID};
        }
    }
    free(k);
    free(stack);
    return ok;
}

// ---------------------------------------------------------------- controller icons (Xbox, PlayStation)
// A face button's mark: the Xbox letter or the PlayStation shape. host: SDL's south / east / west / north
static void face_mark(Canvas *c, const Inner *in, int host, int style) {
    float cx = (in->x0 + in->x1) / 2, cy = (in->y0 + in->y1) / 2, r = fminf(in->x1 - in->x0, in->y1 - in->y0) / 2;
    if (style == STYLE_XBOX) {
        static const char *const letters[4] = {"A", "B", "X", "Y"};
        text(c, letters[host], cx, cy, r * 1.3f, r * 1.05f, in->lv);
        return;
    }
    float s = r * 0.62f, w = fmaxf(1.4f, r * 0.15f);  // (the shape's half size and half its line)
    switch (host) {
    case 0:  // cross
        capsule(c, cx - s, cy - s, cx + s, cy + s, w, in->lv);
        capsule(c, cx - s, cy + s, cx + s, cy - s, w, in->lv);
        break;
    case 1: {  // circle: 8% wider than the cross (as wide as the triangle: it looked the smallest, owner 2026-12-08)
        float o = (s + w) * 1.08f;
        disc(c, cx, cy, o, in->lv);
        disc(c, cx, cy, o - 2 * w, in->bg);
        break;
    }
    case 2: {  // square: 10% larger (it looked the smallest, owner 2026-12-08)
        float o = (s + w * 0.2f) * 1.10f;
        rrect(c, cx - o, cy - o, cx + o, cy + o, w * 0.6f, in->lv);
        rrect(c, cx - o + w * 2, cy - o + w * 2, cx + o - w * 2, cy + o - w * 2, 0, in->bg);
        break;
    }
    default: {  // triangle: 4% larger (owner 2026-12-08)
        float t = s * 1.04f, top = cy - t * 1.05f, bot = cy + t * 0.75f, half = t * 1.1f;
        capsule(c, cx, top, cx - half, bot, w, in->lv);
        capsule(c, cx, top, cx + half, bot, w, in->lv);
        capsule(c, cx - half, bot, cx + half, bot, w, in->lv);
    }
    }
}

// Start / select: Xbox Menu (three lines) and View (two windows), PlayStation Options (three lines) and Create (the
// DualSense's mark: three short rays fanning up from below)
static void system_mark(Canvas *c, const Inner *in, bool start, int style) {
    float cx = (in->x0 + in->x1) / 2, cy = (in->y0 + in->y1) / 2, r = fminf(in->x1 - in->x0, in->y1 - in->y0) / 2;
    float line = fmaxf(1.6f, r * 0.2f), s = r * 0.62f, other = in->bg;
    if (start) {
        for (int i = -1; i <= 1; i++) rrect(c, cx - s, cy + i * s * 0.66f - line / 2, cx + s, cy + i * s * 0.66f + line / 2, line / 2, in->lv);
    } else if (style == STYLE_XBOX) {  // View: a window over another
        float a = s * 0.95f, b = s * 0.3f;
        rrect(c, cx - a, cy - a, cx + b, cy + b, line * 0.3f, in->lv);
        rrect(c, cx - a + line, cy - a + line, cx + b - line, cy + b - line, 0, other);
        rrect(c, cx - b, cy - b, cx + a, cy + a, line * 0.3f, in->lv);
        rrect(c, cx - b + line, cy - b + line, cx + a - line, cy + a - line, 0, other);
    } else {  // Create: rays from a point below the middle, at -40, 0 and 40 degrees, their inner ends kept apart
        float ox = cx, oy = cy + s * 0.95f, r0 = s * 0.75f, r1 = s * 1.75f;
        for (int i = -1; i <= 1; i++) {
            float a = i * 0.70f, dx = sinf(a), dy = -cosf(a);
            capsule(c, ox + dx * r0, oy + dy * r0, ox + dx * r1, oy + dy * r1, line * 0.55f, in->lv);
        }
    }
}

#define SLOT_LS_TILT 100  // (a stick tilted: not a button of the bindings)
#define SLOT_RS_TILT 101
// The DualSense's own (owner 2026-12-08: no Switch icon left with it): the positional diamonds (a lit place of the four
// face buttons: the button there), SL / SR (a sideways Joy-Con's: in the assist mode player 2's L1 / R1, hle/input.c
// joycon_sideways) and the pictures of the console and the Joy-Cons (the DualSense's)
#define SLOT_SL 102
#define SLOT_SR 103
#define SLOT_PAD_PIC 104
#define SLOT_OPTIONS_PIC 107  // (the title menu's VR page: its button opens the options menu - hle/captain_toad.c)
#define SLOT_BLANK_PIC 108    // (a picture taken away with any icons: the VR page's Labo logo)
#define SLOT_MODE_PIC 106     // (the one / two players cards: each player's controller under its face)
#define SLOT_CONSOLE_PIC 105  // (the console's picture: with the keyboard the left click - the touch screen's touch)
static int ds_slot_of_code(uint32_t code) {
    switch (code) {
    case 0xE0AB: return BIND_A;  // (the diamond's right place lit)
    case 0xE0AC: return BIND_B;  // (bottom)
    case 0xE0AD: return BIND_X;  // (top)
    case 0xE0AE: return BIND_Y;  // (left)
    case 0xE0A8: return SLOT_SL;
    case 0xE0A9: return SLOT_SR;
    case 0xE121: case 0xE122: return SLOT_CONSOLE_PIC;
    case 0xE123: case 0xE124: case 0xE125: case 0xE126: case 0xE127: return SLOT_PAD_PIC;
    default: return -1;
    }
}
// The Switch button each private-use character shows (the icons this font has: U+E0A0.. outlined, U+E0E0.. filled)
static int slot_of_code(uint32_t code) {
    switch (code) {
    case 0xE0A0: case 0xE0E0: return BIND_A;
    case 0xE0A1: case 0xE0E1: return BIND_B;
    case 0xE0A2: case 0xE0E2: return BIND_X;
    case 0xE0A3: case 0xE0E3: return BIND_Y;
    case 0xE0A4: case 0xE0E4: return BIND_L;
    case 0xE0A5: case 0xE0E5: return BIND_R;
    case 0xE0A6: case 0xE0E6: return BIND_ZL;
    case 0xE0A7: case 0xE0E7: return BIND_ZR;
    case 0xE0B3: case 0xE0EF: return BIND_PLUS;
    case 0xE0AF: case 0xE0EB: return BIND_UP;  // (the d-pad: the Joy-Con's round buttons, an arrow in each)
    case 0xE0B0: case 0xE0EC: return BIND_DOWN;
    case 0xE0B1: case 0xE0ED: return BIND_LEFT;
    case 0xE0B2: case 0xE0EE: return BIND_RIGHT;
    case 0xE0B4: case 0xE0F0: return BIND_MINUS;
    // the sticks: tilted (the plain stick is the left one, Toad's), pressed (the stick's button)
    case 0xE077: case 0xE0C0: case 0xE0C1: case 0xE100: case 0xE101: return SLOT_LS_TILT;
    case 0xE0C2: case 0xE102: return SLOT_RS_TILT;
    case 0xE0C3: case 0xE0C4: case 0xE103: case 0xE104: return BIND_LSTICK;
    case 0xE0C5: return BIND_RSTICK;
    // (the font has no ZL: the right stick's press, filled - only the VR mode's text has it, and the VR mode isn't
    // played here - is ZL's icon with other icons than the Switch's: hle/ct_texts.c ZL_CODE, owner 2026-12-16)
    case 0xE105: return BIND_ZL;
    default: return -1;
    }
}

// The controller's button `host` (SDL's, PADB_*) drawn inside a frame
static void pad_mark(Canvas *c, Inner in, int host, int style) {
    if (host <= 3) face_mark(c, &in, host, style);
    else if (host == SDL_GAMEPAD_BUTTON_START || host == SDL_GAMEPAD_BUTTON_BACK)
        system_mark(c, &in, host == SDL_GAMEPAD_BUTTON_START, style);
    else if (host >= SDL_GAMEPAD_BUTTON_DPAD_UP && host <= SDL_GAMEPAD_BUTTON_DPAD_RIGHT) {
        static const int dir[4] = {0, 1, 2, 3};
        float cx = (in.x0 + in.x1) / 2, cy = (in.y0 + in.y1) / 2, r = fminf(in.x1 - in.x0, in.y1 - in.y0) / 2;
        arrow(c, cx, cy, r * 0.6f, dir[host - SDL_GAMEPAD_BUTTON_DPAD_UP], in.lv);
    } else {
        const char *name = bind_pad_label(host, style == STYLE_XBOX ? 1 : 2);
        // short names: a long one was cut to its first 7 letters ("Touchpa")
        static const char *const shorter[][2] = {{"LS (press)", "LS"}, {"RS (press)", "RS"}, {"Touchpad", "TP"},
            {"Paddle P1", "P1"}, {"Paddle P2", "P2"}, {"Paddle P3", "P3"}, {"Paddle P4", "P4"}, {"Right back button", "RB"},
            {"Left back button", "LB"}, {"Right Fn", "FnR"}, {"Left Fn", "FnL"}, {"Misc 2", "M2"}, {"Misc 3", "M3"},
            {"Misc 4", "M4"}, {"Misc 5", "M5"}, {"Misc 6", "M6"}};
        for (size_t i = 0; i < sizeof shorter / sizeof *shorter; i++)
            if (!strcmp(name, shorter[i][0])) { name = shorter[i][1]; break; }
        char shortn[8];
        snprintf(shortn, sizeof shortn, "%s", name);
        float cx = (in.x0 + in.x1) / 2, cy = (in.y0 + in.y1) / 2, w = in.x1 - in.x0, h = in.y1 - in.y0;
        text(c, shortn, cx, cy, w * 0.86f, fminf(h * 0.62f, w * 0.5f), in.lv);
    }
}

// The game's icon in glyph g's cell: its whole box, light border included (false: an empty cell)
static bool icon_box(int g, int *x0, int *y0, int *x1, int *y1) {
    uint32_t sw = cur->cellw + 1, sh = cur->cellh + 1;
    *x0 = (int)sw, *y0 = (int)sh, *x1 = -1, *y1 = -1;
    for (uint32_t y = 0; y < sh; y++)
        for (uint32_t x = 0; x < sw; x++)
            if (orig_at(g, (int)x, (int)y) > 0.12f) {
                if ((int)x < *x0) *x0 = (int)x;
                if ((int)x > *x1) *x1 = (int)x;
                if ((int)y < *y0) *y0 = (int)y;
                if ((int)y > *y1) *y1 = (int)y;
            }
    return *x1 >= 0;
}

// A stick's press drawn outlined (U+E0C3..C5): a dark letter on the light middle of the rings, which frame_of can't
// tell from the outside. The letter is the dark part apart from the rest nearest the middle: it goes (the middle's
// light over it) and the box to write in is round it.
static bool stick_letter(Canvas *c, int g, Inner *in) {
    int w = c->w, h = c->h, n = w * h, bx0, by0, bx1, by1;
    if (!icon_box(g, &bx0, &by0, &bx1, &by1)) return false;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) c->a[y * w + x] = orig_at(g, x, y);
    int *lab = calloc((size_t)n, sizeof *lab), *stack = malloc((size_t)n * sizeof *stack), nl = 0, best = 0;
    if (!lab || !stack) { free(lab); free(stack); return false; }
    float mx = (bx0 + bx1) / 2.0f, my = (by0 + by1) / 2.0f + (by1 - by0) * 0.1f, bestd = 1e9f;  // (below the arrow)
    int lx0 = 0, ly0 = 0, lx1 = 0, ly1 = 0;
    for (int i = 0; i < n; i++) {
        if (lab[i] || c->a[i] < 0.75f) continue;
        int sp = 0, cnt = 0, x0 = w, y0 = h, x1 = -1, y1 = -1;
        lab[i] = ++nl, stack[sp++] = i;
        while (sp) {
            int j = stack[--sp], x = j % w, y = j / w;
            cnt++;
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
            int nb[4] = {x > 0 ? j - 1 : -1, x + 1 < w ? j + 1 : -1, y > 0 ? j - w : -1, y + 1 < h ? j + w : -1};
            for (int d = 0; d < 4; d++)
                if (nb[d] >= 0 && !lab[nb[d]] && c->a[nb[d]] >= 0.75f) lab[nb[d]] = nl, stack[sp++] = nb[d];
        }
        // a letter: under 40% of the icon across, a few pixels at least, its middle near the icon's
        // (and not tiny: a filled icon's light letter has dark holes, as R's bowl)
        if (cnt < 12 || (x1 - x0) > (bx1 - bx0) * 0.4f || (y1 - y0) > (by1 - by0) * 0.4f || (y1 - y0) < (by1 - by0) * 0.2f) continue;
        float d = hypotf((x0 + x1) / 2.0f - mx, (y0 + y1) / 2.0f - my);
        if (d < bestd && d < (bx1 - bx0) * 0.15f) bestd = d, best = nl, lx0 = x0, ly0 = y0, lx1 = x1, ly1 = y1;
    }
    free(lab);
    free(stack);
    if (!best) return false;
    for (int y = ly0 - 2; y <= ly1 + 2; y++)  // (its soft edge too)
        for (int x = lx0 - 2; x <= lx1 + 2; x++)
            if (x >= 0 && y >= 0 && x < w && y < h) c->a[y * w + x] = MID;
    float cx = (lx0 + lx1 + 1) / 2.0f, cy = (ly0 + ly1 + 1) / 2.0f, lh = (float)(ly1 - ly0 + 1);
    *in = (Inner){cx - lh * 0.8f, cy - lh * 0.65f, cx + lh * 0.8f, cy + lh * 0.65f, INK, MID};
    return true;
}

// ---- the DualSense's and the Xbox controller's icons: Kenney's Input Prompts 1.5 (CC0, runtime/ui/prompts, the 128 px "Double" set; owner
// 2026-12-08), drawn as the font's own: what is opaque dark (INK), what it encloses light (MID), the light border
// round it (outline). Always Kenney's _outline picture, whatever the game's icon was - a ring (U+E0A0..), a solid disc
// (U+E0E0..) or a guide balloon's (owner 2026-12-09). The exceptions are named where they are: a button with one
// picture only (kenney_name), the balloons' touchpad (pic_apply).
typedef struct { char name[48]; float *a; int w, h; } KPic;  // (a: alpha 0..1, cut to its opaque part)
static KPic g_kpic[160];  // (each name once)
static int g_nkpic;
static const KPic *kenney_pic(const char *name) {
    for (int i = 0; i < g_nkpic; i++)
        if (!strcmp(g_kpic[i].name, name)) return g_kpic[i].a ? &g_kpic[i] : NULL;
    if (g_nkpic == (int)(sizeof g_kpic / sizeof *g_kpic)) return NULL;
    KPic *k = &g_kpic[g_nkpic++];
    snprintf(k->name, sizeof k->name, "%s", name);
    char rel[96], dev[128], path[1024];
    snprintf(rel, sizeof rel, "prompts/%s.png", name);
    snprintf(dev, sizeof dev, "runtime/ui/prompts/%s.png", name);
    SDL_Surface *s0 = rt_resource(rel, dev, path, sizeof path) ? SDL_LoadPNG(path) : NULL;
    SDL_Surface *s = s0 ? SDL_ConvertSurface(s0, SDL_PIXELFORMAT_RGBA32) : NULL;
    if (s0) SDL_DestroySurface(s0);
    if (!s) { LOG("[prompts] %s.png not found: the drawn icon stays\n", name); return NULL; }
    int x0 = s->w, y0 = s->h, x1 = -1, y1 = -1;
    for (int y = 0; y < s->h; y++)
        for (int x = 0; x < s->w; x++)
            if (((const uint8_t *)s->pixels)[y * s->pitch + x * 4 + 3] > 20) {
                if (x < x0) x0 = x;
                if (x > x1) x1 = x;
                if (y < y0) y0 = y;
                if (y > y1) y1 = y;
            }
    if (x1 >= 0 && (k->a = malloc(sizeof(float) * (size_t)(x1 - x0 + 1) * (y1 - y0 + 1)))) {
        k->w = x1 - x0 + 1, k->h = y1 - y0 + 1;
        for (int y = 0; y < k->h; y++)
            for (int x = 0; x < k->w; x++)
                k->a[y * k->w + x] = ((const uint8_t *)s->pixels)[(y0 + y) * s->pitch + (x0 + x) * 4 + 3] / 255.0f;
    }
    SDL_DestroySurface(s);
    return k->a ? k : NULL;
}

// Kenney's picture for the Xbox controller's button `host`, the outlined one (NULL: none)
static const char *kenney_xbox_name(int host, char *buf, size_t n) {
    const char *base;
    switch (host) {
    case SDL_GAMEPAD_BUTTON_SOUTH: base = "button_a"; break;
    case SDL_GAMEPAD_BUTTON_EAST: base = "button_b"; break;
    case SDL_GAMEPAD_BUTTON_WEST: base = "button_x"; break;
    case SDL_GAMEPAD_BUTTON_NORTH: base = "button_y"; break;
    case SDL_GAMEPAD_BUTTON_BACK: base = "button_view"; break;
    case SDL_GAMEPAD_BUTTON_START: base = "button_menu"; break;
    case SDL_GAMEPAD_BUTTON_GUIDE: base = "guide"; break;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: base = "ls"; break;
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: base = "rs"; break;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: base = "lb"; break;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: base = "rb"; break;
    case PADB_LTRIGGER: base = "lt"; break;
    case PADB_RTRIGGER: base = "rt"; break;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: base = "dpad_up"; break;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: base = "dpad_down"; break;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: base = "dpad_left"; break;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: base = "dpad_right"; break;
    case SDL_GAMEPAD_BUTTON_MISC1: base = "button_share"; break;
    case SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1: base = "elite_paddle_top_right"; break;  // (the Elite's paddles, as controls_ui.mm)
    case SDL_GAMEPAD_BUTTON_LEFT_PADDLE1: base = "elite_paddle_top_left"; break;
    case SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2: base = "elite_paddle_bottom_right"; break;
    case SDL_GAMEPAD_BUTTON_LEFT_PADDLE2: base = "elite_paddle_bottom_left"; break;
    default: return NULL;
    }
    snprintf(buf, n, "xbox_%s_outline", base);
    return buf;
}

// Kenney's picture for the controller's button `host` (NULL: none, the drawn icon stays)
static const char *kenney_name(int host, int style, char *buf, size_t n) {
    if (style == STYLE_XBOX) return kenney_xbox_name(host, buf, n);
    bool outline = true;
    const char *base;
    switch (host) {
    case SDL_GAMEPAD_BUTTON_SOUTH: base = "playstation_button_cross"; break;
    case SDL_GAMEPAD_BUTTON_EAST: base = "playstation_button_circle"; break;
    case SDL_GAMEPAD_BUTTON_WEST: base = "playstation_button_square"; break;
    case SDL_GAMEPAD_BUTTON_NORTH: base = "playstation_button_triangle"; break;
    case SDL_GAMEPAD_BUTTON_BACK: base = "playstation5_button_create"; break;
    case SDL_GAMEPAD_BUTTON_START: base = "playstation5_button_options"; break;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: base = "playstation_button_l3"; break;
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: base = "playstation_button_r3"; break;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: base = "playstation_trigger_l1"; break;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: base = "playstation_trigger_r1"; break;
    case PADB_LTRIGGER: base = "playstation_trigger_l2"; break;
    case PADB_RTRIGGER: base = "playstation_trigger_r2"; break;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: base = "playstation_dpad_up"; break;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: base = "playstation_dpad_down"; break;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: base = "playstation_dpad_left"; break;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: base = "playstation_dpad_right"; break;
    case SDL_GAMEPAD_BUTTON_MISC1: base = "playstation5_button_mute"; break;
    case SDL_GAMEPAD_BUTTON_TOUCHPAD: base = "playstation5_touchpad_press", outline = false; break;  // (one picture only)
    case SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1: base = "playstation5_elite_rb"; break;  // (the DualSense Edge's back buttons)
    case SDL_GAMEPAD_BUTTON_LEFT_PADDLE1: base = "playstation5_elite_lb"; break;
    case SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2: base = "playstation5_elite_fn_r"; break;  // (its Fn buttons)
    case SDL_GAMEPAD_BUTTON_LEFT_PADDLE2: base = "playstation5_elite_fn_l"; break;
    default: return NULL;  // (the PS button: no picture, its name in the ring)
    }
    snprintf(buf, n, "%s%s", base, outline ? "_outline" : "");
    return buf;
}

// Kenney's picture fitted to the box (x0, y0)-(x1, y1) of a w x h cell, as two layers: A, the picture itself (its
// coverage), and L, the light round it - what it encloses and what lies within rb of it outside. All of it is made at
// the picture's own size (128 px) and brought down to the cell by the mean of the area under each pixel: made at the
// cell's size, the border's steps left the round icons lumpy (owner 2026-12-08). L holds (1 - A) * light, so a pixel
// is A of the picture and L of the light.
static bool kenney_layers(const KPic *k, int w, int h, float x0, float y0, float x1, float y1, float rb, float *A, float *L) {
    float sc = fminf((x1 - x0) / k->w, (y1 - y0) / k->h);  // (cell px per source px)
    if (sc <= 0) return false;
    float ox = (x0 + x1) / 2 - k->w * sc / 2, oy = (y0 + y1) / 2 - k->h * sc / 2;
    // the cell in source pixels, the picture in it at (px, py)
    int W = (int)ceilf(w / sc) + 2, H = (int)ceilf(h / sc) + 2, px = (int)lroundf(ox / sc), py = (int)lroundf(oy / sc), N = W * H;
    float *al = calloc((size_t)N, sizeof *al), *dist = malloc((size_t)N * sizeof *dist), *lt = malloc((size_t)N * sizeof *lt);
    uint8_t *out = calloc((size_t)N, 1);
    int *stack = malloc((size_t)N * sizeof *stack), sp = 0;
    if (!al || !dist || !lt || !out || !stack) { free(al); free(dist); free(lt); free(out); free(stack); return false; }
    for (int y = 0; y < k->h; y++)
        for (int x = 0; x < k->w; x++)
            if (px + x >= 0 && py + y >= 0 && px + x < W && py + y < H) al[(py + y) * W + px + x] = k->a[y * k->w + x];
    for (int x = 0; x < W; x++) for (int e = 0; e < 2; e++) { int i = (e ? H - 1 : 0) * W + x; if (al[i] < 0.5f && !out[i]) out[i] = 1, stack[sp++] = i; }
    for (int y = 0; y < H; y++) for (int e = 0; e < 2; e++) { int i = y * W + (e ? W - 1 : 0); if (al[i] < 0.5f && !out[i]) out[i] = 1, stack[sp++] = i; }
    while (sp) {  // (the outside: the clear part joined to the edge; the clear part the picture encloses is its inside)
        int i = stack[--sp], x = i % W, y = i / W;
        int nb[4] = {x > 0 ? i - 1 : -1, x + 1 < W ? i + 1 : -1, y > 0 ? i - W : -1, y + 1 < H ? i + W : -1};
        for (int d = 0; d < 4; d++)
            if (nb[d] >= 0 && !out[nb[d]] && al[nb[d]] < 0.5f) out[nb[d]] = 1, stack[sp++] = nb[d];
    }
    // distance to the shape (chamfer 5-7-11, in fifths of a pixel): the border is what lies within rb of it
    for (int i = 0; i < N; i++) dist[i] = out[i] ? 1e9f : 0;
    static const int off[8][3] = {{-1, 0, 5}, {0, -1, 5}, {-1, -1, 7}, {1, -1, 7}, {-2, -1, 11}, {-1, -2, 11}, {1, -2, 11}, {2, -1, 11}};
    for (int pass = 0; pass < 2 && rb > 0; pass++)
        for (int n = 0; n < N; n++) {
            int i = pass ? N - 1 - n : n, x = i % W, y = i / W;
            for (int d = 0; d < 8; d++) {
                int dx = pass ? -off[d][0] : off[d][0], dy = pass ? -off[d][1] : off[d][1], xx = x + dx, yy = y + dy;
                if (xx >= 0 && yy >= 0 && xx < W && yy < H && dist[yy * W + xx] + off[d][2] < dist[i]) dist[i] = dist[yy * W + xx] + off[d][2];
            }
        }
    float r5 = rb / sc * 5;
    for (int i = 0; i < N; i++) lt[i] = (1 - al[i]) * (!out[i] || (rb > 0 && dist[i] <= r5) ? 1 : 0);
    for (int y = 0; y < h; y++)  // (down to the cell: each pixel the mean of the area under it)
        for (int x = 0; x < w; x++) {
            float u0 = x / sc, u1 = (x + 1) / sc, v0 = y / sc, v1 = (y + 1) / sc, sa = 0, sl = 0;
            for (int sy = (int)floorf(v0); sy < H && sy < v1; sy++) {
                float wy = fminf(sy + 1, v1) - fmaxf(sy, v0);
                for (int sx = (int)floorf(u0); sx < W && sx < u1; sx++) {
                    float f = wy * (fminf(sx + 1, u1) - fmaxf(sx, u0));
                    sa += al[sy * W + sx] * f, sl += lt[sy * W + sx] * f;
                }
            }
            float area = (u1 - u0) * (v1 - v0);
            A[y * w + x] = sa / area, L[y * w + x] = sl / area;
        }
    free(al);
    free(dist);
    free(lt);
    free(out);
    free(stack);
    return true;
}

// The picture in the box the game's icon took (its light border inside it), drawn in the font's levels: the picture
// dark (INK), the light round it MID
static bool kenney_icon_named(Canvas *c, int g, const char *name, bool whole_width) {
    const KPic *k = kenney_pic(name);
    int x0, y0, x1, y1;
    if (!k || !icon_box(g, &x0, &y0, &x1, &y1)) return false;
    if (whole_width) {  // (the DualSense, the same size in the console's and the Joy-Cons' places: as wide as the cell -
        int cy = (y0 + y1) / 2;  // the Joy-Cons' narrow places widened, font_widths)
        x0 = 0, x1 = c->w - 2, y0 = cy - c->w / 2, y1 = cy + c->w / 2;
    }
    const float b = 3.0f;
    int n = c->w * c->h;
    float *A = malloc((size_t)n * sizeof *A), *L = malloc((size_t)n * sizeof *L);
    bool ok = A && L && kenney_layers(k, c->w, c->h, x0 + b, y0 + b, x1 + 1 - b, y1 + 1 - b, b, A, L);
    if (ok)
        for (int i = 0; i < n; i++) c->a[i] = A[i] * INK + L[i] * MID;
    free(A);
    free(L);
    return ok;
}
static bool kenney_icon(Canvas *c, int g, int host, int style) {
    char name[64];
    return kenney_name(host, style, name, sizeof name) && kenney_icon_named(c, g, name, false);
}

// The controller's icon for Switch button `slot` in glyph g's cell: false where the game's own stays
static bool draw_pad_icon(Canvas *c, int g, int slot, int style) {
    Inner in;
    bool xbox = style == STYLE_XBOX;
    if (slot >= SLOT_LS_TILT) {  // (Kenney's sticks, the controller, its L1 / R1)
        if (slot == SLOT_LS_TILT || slot == SLOT_RS_TILT)
            return kenney_icon_named(c, g, slot == SLOT_LS_TILT ? (xbox ? "xbox_stick_l" : "playstation_stick_l")
                                                                : (xbox ? "xbox_stick_r" : "playstation_stick_r"), false);
        if (slot == SLOT_CONSOLE_PIC && g_build_touch)  // (the touch screen's touch: a finger - ours, outlined from Kenney's filled one)
            return kenney_icon_named(c, g, "touch_tap_outline", true);
        if (slot == SLOT_CONSOLE_PIC && !xbox && ds_touchpad())  // (outlined, as the tutorials' icons below; no finger: "slide on it")
            return kenney_icon_named(c, g, "playstation5_touchpad_outline", true);
        if (slot == SLOT_PAD_PIC || slot == SLOT_CONSOLE_PIC) {
            extern bool diagnostics_is_legion_go2(void);  // (a Legion Go 2: its own - console_kpic)
            return kenney_icon_named(c, g, !xbox ? "controller_playstation5" : diagnostics_is_legion_go2() ? "controller_legiongo2_hd"
                                                                                                        : "controller_xboxseries", true);
        }
        return kenney_icon(c, g, slot == SLOT_SL ? SDL_GAMEPAD_BUTTON_LEFT_SHOULDER : SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, style);
    }
    int host = bind_prompt_host(slot);
    if (host < 0) return false;
    if (kenney_icon(c, g, host, style)) return true;
    if ((slot == BIND_LSTICK || slot == BIND_RSTICK) && stick_letter(c, g, &in)) {
        pad_mark(c, in, host, style);
        return true;
    }
    if (!frame_of(c, g, &in)) return false;
    pad_mark(c, in, host, style);
    return true;
}

// ---------------------------------------------------------------- keyboard / mouse icons
// a key's name for its cap: short words; drawn symbols as negative: -1..-4 arrows (up, down, left, right), -5 Enter,
// -6 Backspace
static int key_name(int sc, char *out, size_t n) {
    switch (sc) {
    case SDL_SCANCODE_UP: return -1;
    case SDL_SCANCODE_DOWN: return -2;
    case SDL_SCANCODE_LEFT: return -3;
    case SDL_SCANCODE_RIGHT: return -4;
    case SDL_SCANCODE_RETURN: case SDL_SCANCODE_KP_ENTER: return -5;
    case SDL_SCANCODE_BACKSPACE: return -6;
    default: break;
    }
    static const struct { int sc; const char *s; } shorts[] = {
        {SDL_SCANCODE_SPACE, "Space"}, {SDL_SCANCODE_ESCAPE, "Esc"}, {SDL_SCANCODE_TAB, "Tab"},
        {SDL_SCANCODE_LSHIFT, "Shift"}, {SDL_SCANCODE_RSHIFT, "Shift"}, {SDL_SCANCODE_LCTRL, "Ctrl"},
        {SDL_SCANCODE_RCTRL, "Ctrl"}, {SDL_SCANCODE_LALT, "Alt"}, {SDL_SCANCODE_RALT, "Alt"},
        {SDL_SCANCODE_CAPSLOCK, "Caps"}, {SDL_SCANCODE_DELETE, "Del"}, {SDL_SCANCODE_INSERT, "Ins"},
        {SDL_SCANCODE_HOME, "Home"}, {SDL_SCANCODE_END, "End"}, {SDL_SCANCODE_PAGEUP, "PgUp"},
        {SDL_SCANCODE_PAGEDOWN, "PgDn"},
    };
    for (size_t i = 0; i < sizeof shorts / sizeof *shorts; i++)
        if (shorts[i].sc == sc) { snprintf(out, n, "%s", shorts[i].s); return 1; }
    const char *nm = sc > 0 && sc < SDL_SCANCODE_COUNT ? SDL_GetScancodeName((SDL_Scancode)sc) : "";
    if (!nm || !*nm) { snprintf(out, n, "?"); return 1; }
    if (!strncmp(nm, "Keypad ", 7)) { snprintf(out, n, "Num%s", nm + 7); return 1; }  // ("Keypad 0" -> "Num0")
    snprintf(out, n, "%.5s", nm);
    return 1;
}

// a computer mouse with one button (or the wheel) dark: the body's outline dark, its face light
static void mouse_button(Canvas *c, float x0, float y0, float x1, float y1, int code) {
    float h = y1 - y0, bh = h, bw = fminf(bh * 0.66f, x1 - x0);
    float cx = (x0 + x1) / 2, top = y0, line = fmaxf(2.0f, bw * 0.12f), split = top + bh * 0.44f;
    rrect(c, cx - bw / 2, top, cx + bw / 2, top + bh, bw * 0.48f, INK);
    rrect(c, cx - bw / 2 + line, top + line, cx + bw / 2 - line, top + bh - line, bw * 0.4f, MID);
    rrect(c, cx - bw / 2, split - line / 2, cx + bw / 2, split + line / 2, 0, INK);  // under the buttons
    rrect(c, cx - line / 2, top, cx + line / 2, split, 0, INK);                      // between them
    switch (code) {
    case 0: break;  // (the mouse itself: moved)
    case BIND_MOUSE_LEFT: rrect(c, cx - bw / 2, top, cx, split, bw * 0.4f, INK); break;
    case BIND_MOUSE_RIGHT: rrect(c, cx, top, cx + bw / 2, split, bw * 0.4f, INK); break;
    case BIND_MOUSE_MIDDLE: case BIND_WHEEL_UP: case BIND_WHEEL_DOWN: {
        float ww = bw * 0.26f;
        rrect(c, cx - ww / 2, top + bh * 0.1f, cx + ww / 2, top + bh * 0.36f, ww / 2, INK);
        if (code != BIND_MOUSE_MIDDLE) arrow(c, cx, code == BIND_WHEEL_UP ? top + bh * 0.62f : top + bh * 0.72f, bw * 0.18f,
                                             code == BIND_WHEEL_UP ? 0 : 1, INK);
        break;
    }
    default:  // (back / forward: the side buttons)
        rrect(c, cx - bw / 2, top + bh * (code == BIND_MOUSE_X1 ? 0.6f : 0.48f), cx - bw / 2 + line * 2,
              top + bh * (code == BIND_MOUSE_X1 ? 0.72f : 0.58f), line * 0.5f, INK);
    }
}

// a key cap filling the box: a dark rounded square, its face light, the key's name dark
static void keycap(Canvas *c, float x0, float y0, float x1, float y1, int sc) {
    if (bind_is_mouse(sc)) { mouse_button(c, x0, y0, x1, y1, sc); return; }
    float w = x1 - x0, h = y1 - y0, m = fminf(w, h), line = fmaxf(2.0f, m * 0.11f);
    rrect(c, x0, y0, x1, y1, m * 0.24f, INK);
    rrect(c, x0 + line, y0 + line, x1 - line, y1 - line * 1.8f, m * 0.16f, MID);
    char name[16];
    int k = key_name(sc, name, sizeof name);
    if (k > 0 && m < 26 && !strncmp(name, "Num", 3)) memmove(name, name + 3, strlen(name + 3) + 1);  // (a small cap)
    float fx0 = x0 + line, fy0 = y0 + line, fx1 = x1 - line, fy1 = y1 - line * 1.8f;
    float cx = (fx0 + fx1) / 2, cy = (fy0 + fy1) / 2, fw = fx1 - fx0, fh = fy1 - fy0, s = fminf(fw, fh);
    float bar = fmaxf(2.0f, s * 0.13f);
    if (k == -5) {  // Enter: a line down from the top right, then left into an arrow head
        float rx = cx + s * 0.24f, tp = cy - s * 0.26f, mid = cy + s * 0.1f, lx = cx - s * 0.1f;
        rrect(c, rx - bar / 2, tp, rx + bar / 2, mid + bar / 2, 0, INK);
        rrect(c, lx, mid - bar / 2, rx + bar / 2, mid + bar / 2, 0, INK);
        arrow(c, lx - s * 0.06f, mid, s * 0.2f, 2, INK);
    } else if (k == -6) {  // Backspace: a long arrow to the left
        float lx = cx - s * 0.1f, rx = cx + s * 0.3f;
        rrect(c, lx, cy - bar / 2, rx, cy + bar / 2, 0, INK);
        arrow(c, lx - s * 0.08f, cy, s * 0.22f, 2, INK);
    } else if (k < 0) arrow(c, cx, cy, s * 0.3f, -k - 1, INK);
    else text(c, name, cx, cy, fw * 0.8f, fh * (strlen(name) > 1 ? 0.42f : 0.56f), INK);
}

// ---- the keyboard's and the mouse's icons: Kenney's too (owner 2026-12-08), as the DualSense's - the outlined pictures
// (the cap's rim and its name dark, its face light; a mouse's pressed button dark). Kenney's name for a key (an SDL
// scancode) or a mouse button (BIND_MOUSE_*, BIND_WHEEL_*); NULL: none (the drawn cap stays)
static const char *kenney_key_name(int code, char *buf, size_t n) {
    const char *base = NULL;
    char tmp[32];
    switch (code) {
    case BIND_MOUSE_LEFT: base = "mouse_left"; break;
    case BIND_MOUSE_MIDDLE: base = "mouse_scroll"; break;
    case BIND_MOUSE_RIGHT: base = "mouse_right"; break;
    case BIND_MOUSE_X1: base = "mouse_side_back"; break;
    case BIND_MOUSE_X2: base = "mouse_side_forward"; break;
    case BIND_WHEEL_UP: base = "mouse_scroll_up"; break;
    case BIND_WHEEL_DOWN: base = "mouse_scroll_down"; break;
    }
    if (!base && code >= SDL_SCANCODE_A && code <= SDL_SCANCODE_Z) snprintf(tmp, sizeof tmp, "keyboard_%c", 'a' + code - SDL_SCANCODE_A), base = tmp;
    if (!base && code >= SDL_SCANCODE_1 && code <= SDL_SCANCODE_0) snprintf(tmp, sizeof tmp, "keyboard_%d", (code - SDL_SCANCODE_1 + 1) % 10), base = tmp;
    if (!base && code >= SDL_SCANCODE_F1 && code <= SDL_SCANCODE_F12) snprintf(tmp, sizeof tmp, "keyboard_f%d", code - SDL_SCANCODE_F1 + 1), base = tmp;
    if (!base) switch (code) {
    case SDL_SCANCODE_RETURN: base = "keyboard_enter"; break;
    case SDL_SCANCODE_ESCAPE: base = "keyboard_escape"; break;
    case SDL_SCANCODE_BACKSPACE: base = "keyboard_backspace"; break;
    case SDL_SCANCODE_TAB: base = "keyboard_tab"; break;
    case SDL_SCANCODE_SPACE: base = "keyboard_space"; break;
    case SDL_SCANCODE_MINUS: base = "keyboard_minus"; break;
    case SDL_SCANCODE_EQUALS: base = "keyboard_equals"; break;
    case SDL_SCANCODE_LEFTBRACKET: base = "keyboard_bracket_open"; break;
    case SDL_SCANCODE_RIGHTBRACKET: base = "keyboard_bracket_close"; break;
    case SDL_SCANCODE_BACKSLASH: base = "keyboard_slash_back"; break;
    case SDL_SCANCODE_SEMICOLON: base = "keyboard_semicolon"; break;
    case SDL_SCANCODE_APOSTROPHE: base = "keyboard_apostrophe"; break;
    case SDL_SCANCODE_GRAVE: base = "keyboard_tilde"; break;
    case SDL_SCANCODE_COMMA: base = "keyboard_comma"; break;
    case SDL_SCANCODE_PERIOD: base = "keyboard_period"; break;
    case SDL_SCANCODE_SLASH: base = "keyboard_slash_forward"; break;
    case SDL_SCANCODE_CAPSLOCK: base = "keyboard_capslock"; break;
    case SDL_SCANCODE_PRINTSCREEN: base = "keyboard_printscreen"; break;
    case SDL_SCANCODE_SCROLLLOCK: base = "keyboard_scroll_lock"; break;
    case SDL_SCANCODE_PAUSE: base = "keyboard_pause"; break;
    case SDL_SCANCODE_INSERT: base = "keyboard_insert"; break;
    case SDL_SCANCODE_HOME: base = "keyboard_home"; break;
    case SDL_SCANCODE_PAGEUP: base = "keyboard_page_up"; break;
    case SDL_SCANCODE_DELETE: base = "keyboard_delete"; break;
    case SDL_SCANCODE_END: base = "keyboard_end"; break;
    case SDL_SCANCODE_PAGEDOWN: base = "keyboard_page_down"; break;
    case SDL_SCANCODE_RIGHT: base = "keyboard_arrow_right"; break;
    case SDL_SCANCODE_LEFT: base = "keyboard_arrow_left"; break;
    case SDL_SCANCODE_DOWN: base = "keyboard_arrow_down"; break;
    case SDL_SCANCODE_UP: base = "keyboard_arrow_up"; break;
    case SDL_SCANCODE_NUMLOCKCLEAR: base = "keyboard_numlock"; break;
    case SDL_SCANCODE_KP_ENTER: base = "keyboard_numpad_enter"; break;
    case SDL_SCANCODE_KP_PLUS: base = "keyboard_numpad_plus"; break;
    case SDL_SCANCODE_KP_MULTIPLY: base = "keyboard_asterisk"; break;
    case SDL_SCANCODE_LCTRL: case SDL_SCANCODE_RCTRL: base = "keyboard_ctrl"; break;
    case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_RSHIFT: base = "keyboard_shift"; break;
    case SDL_SCANCODE_LALT: case SDL_SCANCODE_RALT: base = "keyboard_alt"; break;
    case SDL_SCANCODE_LGUI: case SDL_SCANCODE_RGUI: base = "keyboard_win"; break;
    }
    if (!base) return NULL;
    snprintf(buf, n, "%s_outline", base);
    return buf;
}
// Kenney's picture `name` in the box (x0, y0)-(x1, y1), over what the canvas has (the darker of the two)
static bool kenney_into(Canvas *c, const char *name, float x0, float y0, float x1, float y1, float b) {
    const KPic *k = kenney_pic(name);
    int n = c->w * c->h;
    float *A = k ? malloc((size_t)n * sizeof *A) : NULL, *L = A ? malloc((size_t)n * sizeof *L) : NULL;
    bool ok = L && kenney_layers(k, c->w, c->h, x0, y0, x1, y1, b, A, L);
    if (ok)
        for (int i = 0; i < n; i++) c->a[i] = fmaxf(c->a[i], A[i] * INK + L[i] * MID);
    free(A);
    free(L);
    return ok;
}

// The keyboard's icon for Switch button `slot` in a cell: Kenney's picture of its key (a cap drawn where there is none),
// in the box the game's glyph covered, with the glyphs' light border round it
static bool draw_key_icon(Canvas *c, int g, int slot) {
    if (slot == SLOT_SL || slot == SLOT_SR) slot = slot == SLOT_SL ? BIND_L : BIND_R;  // (a sideways Joy-Con's: L / R)
    if (slot == SLOT_PAD_PIC || slot == SLOT_CONSOLE_PIC) {  // (the console: the left click - its touch screen's touch,
        memset(c->a, 0, (size_t)c->w * c->h * sizeof *c->a);   // hle/ct_texts.c's "click"; the Joy-Cons: the keyboard)
        return kenney_icon_named(c, g, slot == SLOT_CONSOLE_PIC ? "mouse_left_outline" : "keyboard_outline", true);
    }
    int sc = slot >= SLOT_LS_TILT ? 1 : g_bind_key[slot];
    if (!sc) return false;
    int x0, y0, x1, y1;  // (the game's icon: its whole box, border included)
    if (!icon_box(g, &x0, &y0, &x1, &y1)) return false;
    memset(c->a, 0, (size_t)c->w * c->h * sizeof *c->a);
    float b = 3.0f, bx0 = x0 + b, by0 = y0 + b, bx1 = x1 + 1 - b, by1 = y1 + 1 - b;  // (inside the border)
    char name[64];
    if (slot < SLOT_LS_TILT && kenney_key_name(sc, name, sizeof name) && kenney_icon_named(c, g, name, false)) return true;
    if (slot >= SLOT_LS_TILT) {  // a stick tilted: the mouse (the right one, with the mouse camera on) or its four keys
        float h = by1 - by0, w = bx1 - bx0, cx = (bx0 + bx1) / 2;
        // (the mouse camera: the right button held and the mouse moved)
        if (slot == SLOT_RS_TILT && kenney_icon_named(c, g, "mouse_right_outline", false)) return true;
        if (slot == SLOT_RS_TILT) mouse_button(c, cx - h / 2, by0, cx + h / 2, by1, 0);
        else {
            int base = slot == SLOT_LS_TILT ? BIND_LS_UP : BIND_RS_UP;  // (up, down, left, right)
            int up = g_bind_key[base], down = g_bind_key[base + 1], left = g_bind_key[base + 2], right = g_bind_key[base + 3];
            if (!up || !down || !left || !right) return false;
            float gap = 1.0f, s = fminf((h - gap) / 2, (w - 2 * gap) / 3), top = by0 + (h - (2 * s + gap)) / 2;
            float row = top + s + gap;  // (up above down, left and right beside it)
            char n0[64], n1[64], n2[64], n3[64];
            if (kenney_key_name(up, n0, sizeof n0) && kenney_key_name(down, n1, sizeof n1) &&
                kenney_key_name(left, n2, sizeof n2) && kenney_key_name(right, n3, sizeof n3) &&
                kenney_into(c, n0, cx - s / 2, top, cx + s / 2, top + s, 0) &&
                kenney_into(c, n2, cx - s / 2 - gap - s, row, cx - s / 2 - gap, row + s, 0) &&
                kenney_into(c, n1, cx - s / 2, row, cx + s / 2, row + s, 0) &&
                kenney_into(c, n3, cx + s / 2 + gap, row, cx + s / 2 + gap + s, row + s, 0)) {
                outline(c, b);
                return true;
            }
            memset(c->a, 0, (size_t)c->w * c->h * sizeof *c->a);
            keycap(c, cx - s / 2, top, cx + s / 2, top + s, up);
            keycap(c, cx - s / 2 - gap - s, row, cx - s / 2 - gap, row + s, left);
            keycap(c, cx - s / 2, row, cx + s / 2, row + s, down);
            keycap(c, cx + s / 2 + gap, row, cx + s / 2 + gap + s, row + s, right);
        }
        outline(c, b);
        return true;
    }
    int k = key_name(sc, name, sizeof name);
    float h = by1 - by0, w = bx1 - bx0, cw = fminf(w, k > 0 && strlen(name) > 2 ? w : h), cx = (bx0 + bx1) / 2;
    keycap(c, cx - cw / 2, by0, cx + cw / 2, by1, sc);
    outline(c, b);
    return true;
}

// ---------------------------------------------------------------- BC4
static void bc4_decode(const uint8_t *b, uint8_t out[16]) {
    uint8_t p[8] = {b[0], b[1]};
    if (b[0] > b[1]) for (int i = 0; i < 6; i++) p[2 + i] = (uint8_t)(((6 - i) * b[0] + (1 + i) * b[1]) / 7);
    else { for (int i = 0; i < 4; i++) p[2 + i] = (uint8_t)(((4 - i) * b[0] + (1 + i) * b[1]) / 5); p[6] = 0, p[7] = 255; }
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
    for (int i = 0; i < 16; i++) out[i] = p[bits >> (3 * i) & 7];
}
static void bc4_encode(const uint8_t v[16], uint8_t *b) {
    uint8_t lo = 255, hi = 0;
    for (int i = 0; i < 16; i++) { if (v[i] < lo) lo = v[i]; if (v[i] > hi) hi = v[i]; }
    memset(b, 0, 8);
    b[0] = hi, b[1] = lo;
    if (hi == lo) return;  // (index 0 everywhere: the one value)
    uint8_t p[8] = {hi, lo};
    for (int i = 0; i < 6; i++) p[2 + i] = (uint8_t)(((6 - i) * hi + (1 + i) * lo) / 7);
    uint64_t bits = 0;
    for (int i = 0; i < 16; i++) {
        int best = 0, bd = 999;
        for (int k = 0; k < 8; k++) { int d = abs(p[k] - v[i]); if (d < bd) bd = d, best = k; }
        bits |= (uint64_t)best << (3 * i);
    }
    for (int i = 0; i < 6; i++) b[2 + i] = (uint8_t)(bits >> (8 * i));
}

// ---------------------------------------------------------------- the patched sheet
static uint8_t *g_orig_blocks;  // (the game's blocks as they came: blocks no icon touches are kept as they are)
// Built sheets by generation (BC4 blocks): a switch between keyboard and controller, back and forth, takes a built one.
// The likely ones (keyboard, the controller's style, the game's own) are built ahead on a thread of their own once the
// game's sheet is known, and again after a rebind.
#define SHEET_CACHE 8
static struct { uint32_t gen; uint8_t *blocks; } g_sheets[SHEET_CACHE];
static unsigned g_sheet_next;
static pthread_mutex_t g_sheet_lock = PTHREAD_MUTEX_INITIALIZER;  // (the cache; building runs outside it)
static pthread_mutex_t g_build_lock = PTHREAD_MUTEX_INITIALIZER;  // (one build at a time: the font rasterizer's state)
static uint32_t g_wb, g_hb;

static uint8_t *sheet_find(uint32_t gen) {  // (g_sheet_lock held)
    for (int i = 0; i < SHEET_CACHE; i++) if (g_sheets[i].blocks && g_sheets[i].gen == gen) return g_sheets[i].blocks;
    return NULL;
}

// The DualSense in a Joy-Con's place (owner 2026-12-08: as big as the text's other icons). The text shows of a glyph's
// cell only its width in the font's CWDH (left, glyph width, advance; read from the font file in the game's memory
// wherever the text is laid out), and the Joy-Cons alone (E123 / E124) are narrow: with PlayStation icons they get the
// console's (E121) widths, the game's own back with other icons. The font files: from nn::font::ResFont::SetResource
// (hle/captain_toad.c), the text font's alone (its sheet's size).
static uint64_t g_ffnt[8];
static int g_nffnt;
static struct { uint8_t *at; uint8_t orig[3]; } g_wp[8];
static int g_nwp;
static uint8_t *cwdh_entry(const uint8_t *f, size_t n, const uint8_t *finf, int glyph) {
    uint32_t off = r32(finf + 8 + 16);
    for (int k = 0; off && k < 64 && (size_t)off + 8 <= n; k++) {
        uint32_t lo = r16(f + off), hi = r16(f + off + 2);
        if ((uint32_t)glyph >= lo && (uint32_t)glyph <= hi && (size_t)off + 8 + (glyph - lo + 1) * 3 <= n)
            return (uint8_t *)f + off + 8 + (glyph - lo) * 3;
        off = r32(f + off + 4);
    }
    return NULL;
}
static void font_widths(int style) {
    static int done = -1, fonts;  // (again only when the style or the fonts changed)
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;  // (the game's thread: a font seen; the renderer's: a style)
    if (!cur) return;
    pthread_mutex_lock(&lock);
    if (style == done && fonts == g_nffnt) { pthread_mutex_unlock(&lock); return; }
    done = style, fonts = g_nffnt;
    for (int i = 0; i < g_nffnt; i++) {
        const uint8_t *f = (const uint8_t *)(uintptr_t)g_ffnt[i];
        size_t n = r32(f + 12);
        FontRef r;
        if (!cur || !parse_font(f, n, &r)) continue;
        bool same = r.w == cur->w && r.h == cur->h && r.cellw == cur->cellw && r.cellh == cur->cellh;
        const uint8_t *finf = NULL;
        for (size_t k = 0; k + 4 <= n && k < 0x200; k++)
            if (!memcmp(f + k, "FINF", 4)) { finf = f + k; break; }
        uint8_t *con = same && finf ? cwdh_entry(f, n, finf, glyph_of(&r, 0xE121)) : NULL;
        for (uint32_t code = 0xE123; con && code <= 0xE124; code++) {
            uint8_t *e = cwdh_entry(f, n, finf, glyph_of(&r, code));
            if (!e) continue;
            int w = 0;
            while (w < g_nwp && g_wp[w].at != e) w++;
            if (w == g_nwp) {
                if (g_nwp == 8) continue;
                g_wp[g_nwp].at = e, memcpy(g_wp[g_nwp].orig, e, 3), g_nwp++;
            }
            memcpy(e, style != STYLE_GAME ? con : g_wp[w].orig, 3);
            static int nlog;
            if (nlog++ < 2) LOG("[prompts] U+%X's width %d (the game's %d)\n", code, e[1], g_wp[w].orig[1]);
        }
        free(r.map);
    }
    pthread_mutex_unlock(&lock);
}
void kbprompts_font_loaded(uint64_t file) {
    const uint8_t *f = (const uint8_t *)(uintptr_t)file;
    if (!file || memcmp(f, "FFNT", 4) || g_nffnt == 8) return;
    for (int i = 0; i < g_nffnt; i++) if (g_ffnt[i] == file) return;
    g_ffnt[g_nffnt++] = file;
    font_widths(wanted_style());
}

// The sheet with the button icons, the only one changed (the Japanese font's: its second, all of them)
static uint32_t icon_sheet(const FontRef *f) {
    int g = glyph_of(f, 0xE0A0);
    return g < 0 ? 0 : (uint32_t)g / (f->cols * f->rows);
}

static void build(uint32_t gen, uint32_t wb, uint32_t hb, uint8_t *out) {
    int style = (int)(gen & 3);
    const bool sideways = gen >> 2 & 1;  // (sideways_p1)
    g_build_touch = (gen & GEN_TOUCH) != 0;
    uint32_t W = wb * 4, H = hb * 4;
    uint8_t *img = malloc((size_t)W * H), *touched = calloc((size_t)wb * hb, 1);
    uint32_t sheet = icon_sheet(cur), per = cur->cols * cur->rows;
    memcpy(img, g_orig + (size_t)sheet * W * H, (size_t)W * H);
    memcpy(out, g_orig_blocks + (size_t)sheet * wb * hb * 8, (size_t)wb * hb * 8);
    uint32_t sw = cur->cellw + 1, sh = cur->cellh + 1;  // a cell and the line after it
    Canvas c = {calloc((size_t)sw * sh, sizeof(float)), (int)sw, (int)sh};
    int drawn = 0;
    for (uint32_t m = 0; style != STYLE_GAME && m < cur->nmap; m++) {
        int slot = slot_of_code(cur->map[m].code), g = (int)cur->map[m].glyph;
        if (slot < 0) slot = ds_slot_of_code(cur->map[m].code);
        if (sideways) slot = slot == BIND_RIGHT ? BIND_A : slot == SLOT_LS_TILT ? SLOT_RS_TILT : slot;
        // (the assist mode's minecart and cannon: the game's prompts are the sideways Joy-Con's - its ▶ the throw, its ▲
        // the view's switch, its ▼ getting off - and player 2's: its R2, its X and its B; owner 2026-12-14)
        if (gen >> 3 & 1) slot = slot == BIND_RIGHT ? BIND_ZR : slot == BIND_UP ? BIND_X : slot == BIND_DOWN ? BIND_B : slot == BIND_LEFT ? BIND_Y : slot;
        if (slot < 0 || (uint32_t)g / per != sheet) continue;
        uint32_t x0 = (uint32_t)g % per % cur->cols * sw, y0 = (uint32_t)g % per / cur->cols * sh;  // (y from the top)
        if (x0 + sw > W || y0 + sh > H) continue;
        bool ok = style == STYLE_KEYBOARD ? draw_key_icon(&c, g, slot) : draw_pad_icon(&c, g, slot, style);
        if (!ok) continue;
        for (uint32_t y = 0; y < sh; y++)
            for (uint32_t x = 0; x < sw; x++) {
                uint32_t X = x0 + x, Y = H - 1 - (y0 + y);
                img[(size_t)Y * W + X] = (uint8_t)lroundf(fminf(fmaxf(c.a[y * sw + x], 0), 1) * 255);
                touched[(size_t)(Y / 4) * wb + X / 4] = 1;
            }
        drawn++;
    }
    free(c.a);
    const char *dump = getenv("CTOAD_DUMP_PROMPTS");  // (tests) <path>.pgm: the whole sheet as drawn, top row first
    if (dump) {
        char path[1100];
        snprintf(path, sizeof path, "%s.%d.pgm", dump, style);
        FILE *f = fopen(path, "wb");
        if (f) {
            fprintf(f, "P5 %u %u 255\n", W, H);
            for (uint32_t y = 0; y < H; y++) fwrite(img + (size_t)(H - 1 - y) * W, 1, W, f);
            fclose(f);
        }
    }
    for (uint32_t by = 0; by < hb; by++)
        for (uint32_t bx = 0; bx < wb; bx++) {
            if (!touched[(size_t)by * wb + bx]) continue;
            uint8_t v[16];
            for (int i = 0; i < 16; i++) v[i] = img[(by * 4 + i / 4) * W + bx * 4 + i % 4];
            bc4_encode(v, out + ((size_t)by * wb + bx) * 8);
        }
    free(img);
    free(touched);
    g_build_touch = false;
    LOG("[prompts] %s icons drawn (%d)\n", style == STYLE_KEYBOARD ? "keyboard" : style == STYLE_XBOX ? "Xbox" :
        style == STYLE_PLAYSTATION ? "PlayStation" : "the game's", drawn);
}

// Builds gen's sheet (unless built meanwhile), keeps it, and copies it to out when given
static void sheet_build_store(uint32_t gen, uint8_t *out) {
    size_t size = (size_t)g_wb * g_hb * 8;
    pthread_mutex_lock(&g_build_lock);
    pthread_mutex_lock(&g_sheet_lock);
    uint8_t *have = sheet_find(gen);
    if (have && out) memcpy(out, have, size);
    pthread_mutex_unlock(&g_sheet_lock);
    if (!have) {
        uint8_t *b = malloc(size);
        if (b) {
            build(gen, g_wb, g_hb, b);
            if (out) memcpy(out, b, size);
            pthread_mutex_lock(&g_sheet_lock);
            unsigned slot = g_sheet_next++ % SHEET_CACHE;
            free(g_sheets[slot].blocks);
            g_sheets[slot].gen = gen, g_sheets[slot].blocks = b;
            pthread_mutex_unlock(&g_sheet_lock);
        }
    }
    pthread_mutex_unlock(&g_build_lock);
}

static _Atomic uint32_t g_prebuilt_base = 0;  // (the bindings' part of the generation, built ahead)
static void *prebuild_thread(void *arg) {
    uint32_t base = (uint32_t)(uintptr_t)arg;
    int pad = pad_style();
    const int styles[3] = {pad == STYLE_GAME ? STYLE_XBOX : pad, STYLE_KEYBOARD, STYLE_GAME};
    for (int i = 0; i < 3; i++) sheet_build_store(base | (uint32_t)styles[i], NULL);
    // (and the controller's with the touch's finger, or without it: a touch on a handheld's screen - kbprompts_touch)
    if (pad == STYLE_XBOX || pad == STYLE_PLAYSTATION) sheet_build_store((base ^ GEN_TOUCH) | (uint32_t)pad, NULL);
    return NULL;
}
static void prebuild_kick(uint32_t gen) {
    // (the finger's bit out too: with it the keyboard's and the game's sheets came out new at each touch, the controller's
    // with and without it evicted - each touch drew them all again under the build lock, owner 2026-12-17)
    uint32_t base = gen & ~(3u | GEN_TOUCH);
    if (atomic_exchange(&g_prebuilt_base, base) == base) return;
    pthread_t t;
    if (pthread_create(&t, NULL, prebuild_thread, (void *)(uintptr_t)base) == 0) pthread_detach(t);
}

static void pic_apply(int which, uint8_t *blocks, uint32_t wb, uint32_t hb);
static void nx_apply(uint8_t *blocks, uint32_t wb, uint32_t hb);
// The text font's sheets as the game has them (cur's: once, from their first upload)
static void keep_originals(const uint8_t *blocks, uint32_t wb, uint32_t hb) {
    if (g_orig) return;
    size_t size = (size_t)wb * hb * 8 * cur->sheets;
    uint8_t *o = sheet_texels(blocks, wb, hb, cur->sheets), *ob = malloc(size);
    if (!o || !ob) { free(o); free(ob); return; }
    memcpy(ob, blocks, size);
    g_W = cur->w, g_H = cur->h, g_orig_blocks = ob, g_orig = o;
}
static int texture_for(int which);
void kbprompts_apply(int which, uint32_t lv, uint32_t layer, uint8_t *blocks, uint32_t wb, uint32_t hb) {
    if (lv) return;
    if (which == NX_WHICH || which >= 2) {
        g_style_for = texture_for(which);
        if (which == NX_WHICH) nx_apply(blocks, wb, hb);
        else pic_apply(which - 2, blocks, wb, hb);
        g_style_for = FOR_TEXT;
        return;
    }
    if (!cur || wb * 4 != cur->w || hb * 4 != cur->h) return;
    if (!g_orig || layer != icon_sheet(cur)) return;
    uint32_t gen = sheet_generation();
    g_wb = wb, g_hb = hb;
    font_widths((int)(gen & 3));  // (the style shown - not in build: the other styles' sheets are built ahead too)
    if (!kbprompts_active()) { prebuild_kick(gen); return; }  // (the game's own icons for now; the others built ahead)
    pthread_mutex_lock(&g_sheet_lock);
    uint8_t *have = sheet_find(gen);
    if (have) memcpy(blocks, have, (size_t)wb * hb * 8);
    pthread_mutex_unlock(&g_sheet_lock);
    if (!have) sheet_build_store(gen, blocks);  // (not built ahead: here)
    prebuild_kick(gen);
}

// ---------------------------------------------------------------- the balloons' icon font
// The Switch button of each of its characters ('0'.. ';': A B X Y, up down right left, L R ZL ZR)
static int nx_slot(uint32_t code) {
    static const int slots[12] = {BIND_A, BIND_B, BIND_X, BIND_Y, BIND_UP, BIND_DOWN, BIND_RIGHT, BIND_LEFT,
                                  BIND_L, BIND_R, BIND_ZL, BIND_ZR};
    return code >= '0' && code < '0' + 12 ? slots[code - '0'] : -1;
}

static struct { uint32_t gen; uint8_t *blocks; } g_nx_cache[4];
static unsigned g_nx_next;
static pthread_mutex_t g_nx_lock = PTHREAD_MUTEX_INITIALIZER;

// Its sheet with the icons of the device in use, drawn as the text font's are (the drawing reads the font through
// cur / g_orig: the icon font's put there for the while, under the build lock)
static void nx_apply(uint8_t *blocks, uint32_t wb, uint32_t hb) {
    if (nx.state != 1 || wb * 4 != nx.ref.w || hb * 4 != nx.ref.h || !kbprompts_active()) return;
    uint32_t gen = kbprompts_generation();
    int style = (int)(gen & 3);
    if (style == STYLE_GAME) return;  // (the game's bytes, as uploaded)
    size_t size = (size_t)wb * hb * 8;
    pthread_mutex_lock(&g_nx_lock);
    for (int i = 0; i < 4; i++)
        if (g_nx_cache[i].blocks && g_nx_cache[i].gen == gen) {
            memcpy(blocks, g_nx_cache[i].blocks, size);
            pthread_mutex_unlock(&g_nx_lock);
            return;
        }
    pthread_mutex_unlock(&g_nx_lock);
    uint32_t W = wb * 4, H = hb * 4;
    uint8_t *o = malloc((size_t)W * H), *img = malloc((size_t)W * H), *out = malloc(size), *touched = calloc((size_t)wb * hb, 1);
    if (!o || !img || !out || !touched) { free(o); free(img); free(out); free(touched); return; }
    for (uint32_t by = 0; by < hb; by++)
        for (uint32_t bx = 0; bx < wb; bx++) {
            uint8_t v[16];
            bc4_decode(blocks + ((size_t)by * wb + bx) * 8, v);
            for (int i = 0; i < 16; i++) o[(by * 4 + i / 4) * W + bx * 4 + i % 4] = v[i];
        }
    memcpy(img, o, (size_t)W * H);
    memcpy(out, blocks, size);
    const char *dump = getenv("CTOAD_DUMP_PROMPTS");  // (tests) <path>.nx.pgm: the game's sheet, top row first
    if (dump) {
        char path[1100];
        snprintf(path, sizeof path, "%s.nx.pgm", dump);
        FILE *f = fopen(path, "wb");
        if (f) {
            fprintf(f, "P5 %u %u 255\n", W, H);
            for (uint32_t y = 0; y < H; y++) fwrite(o + (size_t)(H - 1 - y) * W, 1, W, f);
            fclose(f);
        }
    }
    pthread_mutex_lock(&g_build_lock);
    const FontRef *was_cur = cur;
    uint8_t *was_orig = g_orig;
    uint32_t was_W = g_W, was_H = g_H;
    cur = &nx.ref, g_orig = o, g_W = W, g_H = H;
    uint32_t sw = nx.ref.cellw + 1, sh = nx.ref.cellh + 1;
    Canvas c = {calloc((size_t)sw * sh, sizeof(float)), (int)sw, (int)sh};
    int drawn = 0;
    for (uint32_t m = 0; c.a && m < nx.ref.nmap; m++) {
        int slot = nx_slot(nx.ref.map[m].code), g = (int)nx.ref.map[m].glyph;
        if (gen >> 2 & 1 && slot == BIND_RIGHT) slot = BIND_A;  // (the assist mode's player 1: sideways_p1)
        if (gen >> 3 & 1) slot = slot == BIND_RIGHT ? BIND_ZR : slot == BIND_UP ? BIND_X : slot == BIND_DOWN ? BIND_B : slot == BIND_LEFT ? BIND_Y : slot;  // (its minecart: build)
        if (slot < 0 || (uint32_t)g >= nx.ref.cols * nx.ref.rows) continue;
        uint32_t x0 = (uint32_t)g % nx.ref.cols * sw, y0 = (uint32_t)g / nx.ref.cols * sh;  // (y from the top)
        if (x0 + sw > W || y0 + sh > H) continue;
        bool ok = style == STYLE_KEYBOARD ? draw_key_icon(&c, g, slot) : draw_pad_icon(&c, g, slot, style);
        if (!ok) continue;
        for (uint32_t y = 0; y < sh; y++)
            for (uint32_t x = 0; x < sw; x++) {
                uint32_t X = x0 + x, Y = H - 1 - (y0 + y);
                img[(size_t)Y * W + X] = (uint8_t)lroundf(fminf(fmaxf(c.a[y * sw + x], 0), 1) * 255);
                touched[(size_t)(Y / 4) * wb + X / 4] = 1;
            }
        drawn++;
    }
    free(c.a);
    cur = was_cur, g_orig = was_orig, g_W = was_W, g_H = was_H;
    if (dump) {  // (tests) <path>.nx.<style>.pgm: as drawn
        char path[1100];
        snprintf(path, sizeof path, "%s.nx.%d.pgm", dump, style);
        FILE *f = fopen(path, "wb");
        if (f) {
            fprintf(f, "P5 %u %u 255\n", W, H);
            for (uint32_t y = 0; y < H; y++) fwrite(img + (size_t)(H - 1 - y) * W, 1, W, f);
            fclose(f);
        }
    }
    pthread_mutex_unlock(&g_build_lock);
    for (uint32_t by = 0; by < hb; by++)
        for (uint32_t bx = 0; bx < wb; bx++) {
            if (!touched[(size_t)by * wb + bx]) continue;
            uint8_t v[16];
            for (int i = 0; i < 16; i++) v[i] = img[(by * 4 + i / 4) * W + bx * 4 + i % 4];
            bc4_encode(v, out + ((size_t)by * wb + bx) * 8);
        }
    free(o);
    free(img);
    free(touched);
    memcpy(blocks, out, size);
    pthread_mutex_lock(&g_nx_lock);
    unsigned k = g_nx_next++ % 4;
    free(g_nx_cache[k].blocks);
    g_nx_cache[k].gen = gen, g_nx_cache[k].blocks = out;
    pthread_mutex_unlock(&g_nx_lock);
    LOG("[prompts] the balloons' %s icons drawn (%d)\n", style == STYLE_KEYBOARD ? "keyboard" :
        style == STYLE_XBOX ? "Xbox" : "PlayStation", drawn);
}

// ---------------------------------------------------------------- the layouts' button pictures
// Some buttons are pictures in the layouts' texture archives (LayoutData/<name>.szs: layout.lyarc, timg/
// __Combined.bntx), BC5: red the shade (white / black, the pane's two colours), green the coverage. Each is recognized
// at its upload by its bytes, compared with the same picture read from the player's files, and gets the same change
// as the font's icons: its ring (or the rim joined to its edge) kept, what was inside it black, the new mark white.
// Not changed: SL / SR, the pause menu's pictures of the Joy-Con. The buttons by their place (the guide balloons'
// diamond, its right one filled) are made A's.
// (like: drawn from that picture of the same archive, its size; player: drawn for that one always, 1 or 2)
static const struct { const char *arc, *name; int slot; const char *like; int player; } k_pics[] = {
    {"IconAParts", "SKP_BtnIcnA2^t", BIND_A},           // (the message windows' A)
    // (the same A as a single Joy-Con's - the right one of the four, filled: the game shows it with two players, player 1
    // on a Joy-Con (L) - input.c; on the book's level picture too. Owner 2026-12-13)
    {"IconAParts", "SKP_BtnIcnGenericR^t", BIND_A},
    // (... and the left Joy-Con's: its right arrow, the A's place held sideways - the same windows' third picture)
    {"IconAParts", "SKP_BtnIcnArrowR2^t", BIND_A},
    {"ButtonBackParts", "SKP_BtnIcnB1^t", BIND_B},      // (the back button)
    // (... and its single Joy-Con's - the four, the bottom one filled: pane img_iconGenericD, shown with two players as
    // the A's GenericR above; owner 2026-12-13, player 2 on a DualSense - and the left Joy-Con's down arrow, pane
    // img_iconArrowD of the same button)
    {"ButtonBackParts", "SKP_BtnIcnS^t", BIND_B},
    {"ButtonBackParts", "SKP_BtnIcnArrowD^t", BIND_B},
    {"AmiiboButtonParts", "SKP_BtnIcnPlus^t", BIND_PLUS},
    {"AmiiboButtonParts", "SKP_BtnIcnSL^t", BIND_PLUS},  // (a single Joy-Con's for the same button)
    {"ButtonPixelToadParts", "SKP_BtnIcnZR^t", BIND_ZR},
    {"ButtonPixelToadParts", "SKP_BtnIcnSR^t", BIND_ZR},  // (a single Joy-Con's for the same button)
    // (the guide balloons; with two players on different devices, the ZR of a balloon the game marks player 2's - its
    // pink ring - is shown in the picture of the Switch held in hand, never shown here (always docked), made player 2's
    // ZR: hle/captain_toad.c point_icon. Owner 2026-12-13: a balloon each, each its player's button)
    {"GuideBalloon", "SKPBalloonIcon_ZR^t", BIND_ZR, NULL, 1},
    {"GuideBalloon", "SKPBalloonIcon_NXTouch^t", BIND_ZR, "SKPBalloonIcon_ZR^t", 2},
    // (... and the A of a player 2's balloon - the picture balloonIcon_A, or the icon font's in its text: always player
    // 1's - in the picture of the Wii U GamePad's screen, made player 2's A: the levels' pull, the pipes')
    {"GuideBalloon", "NyIconDRCTouch^t", BIND_A, "balloonIcon_A^t", 2},
    {"GuideBalloon", "balloonIcon_A^t", BIND_A, NULL, 1},  // (player 2's balloons: NyIconDRCTouch's, below)
    {"GuideBalloon", "SKPBalloonIcon_GenericABtn^t", BIND_A, NULL, 1},  // (the levels' balloons: the diamond)
    // (... and its player 2's, in the picture of the Switch - SKPBalloonIcon_NX, never shown here: owner 2026-12-13,
    // the pull's balloon is this one, its pane GenericRIGHT)
    {"GuideBalloon", "SKPBalloonIcon_NX^t", BIND_A, "SKPBalloonIcon_GenericABtn^t", 2},
    // The tutorials' pictures of the Switch (GuideMessage), with other icons: the Joy-Con become Kenney's picture of
    // the mouse, the DualSense or the Xbox controller (SLOT_PAD_PIC; owner 2026-12-08): the pair's, and the right
    // one's in the pair's place; the left one's empty (pic_apply). The console (the touch screen's tutorials, BC4:
    // the shape alone) becomes the mouse with its left button (the touch's click, hle/ct_texts.c) or the controller
    // (SLOT_CONSOLE_PIC); the dot that lights the button on them hidden.
    {"GuideMessage", "MDT_Icon_joycon_both^t", SLOT_PAD_PIC},
    {"GuideMessage", "MDT_Icon_joycon_left^t", SLOT_PAD_PIC},
    {"GuideMessage", "MDT_Icon_joycon_right^t", SLOT_PAD_PIC},
    {"GuideMessage", "NyIconNX^s", SLOT_CONSOLE_PIC},
    {"GuideMessage", "NyIconNXhand^s", SLOT_CONSOLE_PIC},
    {"GuideMessage", "NyIconGamePad02^s", -1},
    // The cards that choose one or two players: a face for each with its Joy-Con below (owner 2026-12-09)
    {"ButtonPlayModeSelect", "SKP_PlayModeIcon01a^t", SLOT_MODE_PIC},
    {"WindowPlayModeSelect", "SKP_PlayModeIcon02a^t", SLOT_MODE_PIC},
    {"WindowPlayModeSelect", "SKP_PlayModeIcon03a^t", SLOT_MODE_PIC},
    // The title menu's VR page opens the options menu (owner 2026-12-09): its goggles become the word, the Labo logo
    // and its X go.
    {"CourseBookParts", "VRGoggleAssembled2^q", SLOT_OPTIONS_PIC},
    {"CourseBookParts", "VRLABOlogo^t", SLOT_BLANK_PIC},
    {"CourseBookParts", "VRLABOcollaboX^t", SLOT_BLANK_PIC},
};
// Whose icons a texture has: the guide balloons' font and pictures the balloons' player's (ct_balloon_player), the
// pictures with a player that one's
static int texture_for(int which) {
    if (which == NX_WHICH) return FOR_P1;  // (the balloons' icon font: player 2's balloons have pictures instead)
    if (which < 2 || which - 2 >= (int)(sizeof k_pics / sizeof *k_pics)) return FOR_TEXT;
    int k = which - 2;
    return k_pics[k].player ? FOR_P1 + k_pics[k].player - 1 : !strcmp(k_pics[k].arc, "GuideBalloon") ? FOR_BALLOON : FOR_TEXT;
}
// The guide balloons' ZR (point and touch), player 1's: the touch's finger after a touch on a handheld's screen, as the
// tutorials' (owner 2026-12-17: the balloon kept the trigger)
static bool pic_touch(int k) {
    return k >= 0 && k < (int)(sizeof k_pics / sizeof *k_pics) && k_pics[k].player == 1 &&
           !strcmp(k_pics[k].name, "SKPBalloonIcon_ZR^t");
}
// A picture's generation (under its g_style_for): the touch's finger in it too where it has one
static uint32_t pic_generation(int k) { return pic_touch(k) ? sheet_generation() : kbprompts_generation(); }
uint32_t kbprompts_generation_for(int which) {
    g_style_for = texture_for(which);
    // (the text font's sheet and the balloons' ZR: the touch's finger too)
    uint32_t gen = which < 2 ? sheet_generation() : which == NX_WHICH ? kbprompts_generation() : pic_generation(which - 2);
    g_style_for = FOR_TEXT;
    return gen;
}
#define NPICS (int)(sizeof k_pics / sizeof *k_pics)
static struct {
    int state;  // 0 not read yet, 1 read
    uint64_t hash[NPICS];  // (level 0's blocks, deswizzled; 0: not found)
    uint32_t wb[NPICS], hb[NPICS], bpb[NPICS];  // (bpb: 16 BC5, 8 BC4)
    uint32_t w[NPICS], h[NPICS];  // (in pixels: the blocks may hold up to 3 more across and down, never shown)
    uint8_t *like[NPICS];  // (k_pics' like: that picture's blocks, deswizzled)
} pics;
static pthread_mutex_t g_pic_lock = PTHREAD_MUTEX_INITIALIZER;

static uint64_t fnv64(const uint8_t *p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
static uint64_t r64(const uint8_t *p) { return r32(p) | (uint64_t)r32(p + 4) << 32; }

// A picture's level 0 in a BNTX file, deswizzled to rows of blocks (malloc'd); BC5 or BC4 (*bpb 16 or 8)
static uint8_t *bntx_picture(const uint8_t *d, size_t n, const char *name, uint32_t *wb, uint32_t *hb, uint32_t *bpb,
                             uint32_t *pw, uint32_t *ph) {
    size_t len = strlen(name);
    for (size_t i = 0; i + 0x100 <= n; i++) {
        if (memcmp(d + i, "BRTI", 4)) continue;
        const uint8_t *t = d + i;
        uint64_t na = r64(t + 0x60), pa = r64(t + 0x70);
        if (na + 2 + len > n || r16(d + na) != len || memcmp(d + na + 2, name, len)) continue;
        uint32_t fmt = r32(t + 0x1C), w = r32(t + 0x24), h = r32(t + 0x28), bhl = r32(t + 0x34);
        if ((fmt >> 8 != 0x1E && fmt >> 8 != 0x1D && fmt >> 8 != 0x1C) || bhl > 5 || pa + 8 > n) return NULL;
        uint64_t mip0 = r64(d + pa);
        *pw = w, *ph = h, *wb = (w + 3) / 4, *hb = (h + 3) / 4, *bpb = fmt >> 8 == 0x1D ? 8 : 16;  // (BC5 / BC3: 16 bytes a block, BC4 8)
        size_t need = (size_t)(((*wb * *bpb + 63) / 64) * 64) * (((*hb + (8u << bhl) - 1) / (8u << bhl)) * (8u << bhl));
        if (mip0 > n || need > n - mip0) return NULL;
        uint8_t *lin = malloc((size_t)*wb * *hb * *bpb);
        if (lin) tegra_deswizzle(d + mip0, lin, *wb, *hb, 1, *bpb, bhl, 0);
        return lin;
    }
    return NULL;
}

static void load_pics(void) {
    if (pics.state) return;
    pics.state = 1;
    char image[2048] = "extracted/romfs.bin";
    if (g_romfs_dir) {
        const char *slash = strrchr(g_romfs_dir, '/'), *back = strrchr(g_romfs_dir, '\\');
        if (back && (!slash || back > slash)) slash = back;
        if (slash) snprintf(image, sizeof image, "%.*s/romfs.bin", (int)(slash - g_romfs_dir), g_romfs_dir);
    }
    int found = 0;
    for (int k = 0; k < NPICS; k++) {
        char path[128], host[2200];
        snprintf(path, sizeof path, "LayoutData/%s.szs", k_pics[k].arc);
        size_t n = 0, dn = 0, ln = 0, bn = 0;
        uint8_t *raw = NULL;
        if (g_romfs_dir) {
            snprintf(host, sizeof host, "%s/%s", g_romfs_dir, path);
            raw = read_host_file(host, &n);
        }
        if (!raw) raw = romfs_read_file(image, path, &n);
        if (!raw) continue;
        uint8_t *d = yaz0_decode(raw, n, &dn);
        const uint8_t *arc = d ? d : raw, *lyarc = sarc_find(arc, d ? dn : n, "layout.lyarc", &ln);
        const uint8_t *bntx = lyarc ? sarc_find(lyarc, ln, "timg/__Combined.bntx", &bn) : NULL;
        uint32_t wb = 0, hb = 0, bpb = 0, pw = 0, ph = 0;
        uint8_t *lin = bntx ? bntx_picture(bntx, bn, k_pics[k].name, &wb, &hb, &bpb, &pw, &ph) : NULL;
        if (lin) {
            pics.hash[k] = fnv64(lin, (size_t)wb * hb * bpb), pics.wb[k] = wb, pics.hb[k] = hb, pics.bpb[k] = bpb, pics.w[k] = pw, pics.h[k] = ph;
            found++;
            free(lin);
            uint32_t lwb = 0, lhb = 0, lbpb = 0, lw = 0, lh = 0;
            uint8_t *like = k_pics[k].like ? bntx_picture(bntx, bn, k_pics[k].like, &lwb, &lhb, &lbpb, &lw, &lh) : NULL;
            if (like && lwb == wb && lhb == hb && lbpb == bpb) pics.like[k] = like;
            else free(like);
        }
        free(d);
        free(raw);
    }
    LOG("[prompts] the layouts' button pictures: %d of %d found\n", found, NPICS);
}

static int pic_identify(const uint8_t *blocks, uint32_t wb, uint32_t hb, uint32_t bpb) {
    pthread_mutex_lock(&g_pic_lock);
    load_pics();
    pthread_mutex_unlock(&g_pic_lock);
    uint64_t h = 0;
    for (int k = 0; k < NPICS; k++) {
        if (!pics.hash[k] || pics.wb[k] != wb || pics.hb[k] != hb || pics.bpb[k] != bpb) continue;
        if (!h) h = fnv64(blocks, (size_t)wb * hb * bpb);
        if (h == pics.hash[k]) {
            LOG("[prompts] button picture found: %s\n", k_pics[k].name);
            return 2 + k;
        }
    }
    return 0;
}

// The frame of a picture (shade in c, coverage in a): its white parts as wide and tall as most of it (a ring, the
// trigger's outline) kept, the other white inside it (the old mark) black. Gives the box to draw in.
static bool pic_frame(Canvas *c, const float *a, Inner *in) {
    int w = c->w, h = c->h, n = w * h;
    int *lab = calloc((size_t)n, sizeof *lab), *stack = malloc((size_t)n * sizeof *stack);
    if (!lab || !stack) { free(lab); free(stack); return false; }
    int ax0 = w, ay0 = h, ax1 = -1, ay1 = -1;  // (the inside's box)
    for (int i = 0; i < n; i++)
        if (a[i] >= 0.5f) {
            int x = i % w, y = i / w;
            if (x < ax0) ax0 = x;
            if (x > ax1) ax1 = x;
            if (y < ay0) ay0 = y;
            if (y > ay1) ay1 = y;
        }
    if (ax1 < 0) { free(lab); free(stack); return false; }
    int fx0 = w, fy0 = h, fx1 = -1, fy1 = -1, labels = 0;  // (the frame's box)
    bool *keep = calloc((size_t)n + 1, sizeof *keep);
    for (int i = 0; i < n && keep; i++) {
        if (lab[i] || a[i] < 0.5f || c->a[i] < 0.5f) continue;
        int L = ++labels, sp = 0, x0 = w, y0 = h, x1 = -1, y1 = -1;
        lab[i] = L, stack[sp++] = i;
        while (sp) {
            int j = stack[--sp], x = j % w, y = j / w;
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
            int nb[4] = {x > 0 ? j - 1 : -1, x + 1 < w ? j + 1 : -1, y > 0 ? j - w : -1, y + 1 < h ? j + w : -1};
            for (int d = 0; d < 4; d++)
                if (nb[d] >= 0 && !lab[nb[d]] && a[nb[d]] >= 0.5f && c->a[nb[d]] >= 0.5f) lab[nb[d]] = L, stack[sp++] = nb[d];
        }
        if ((x1 - x0 + 1) * 10 >= (ax1 - ax0 + 1) * 7 && (y1 - y0 + 1) * 10 >= (ay1 - ay0 + 1) * 7) {
            keep[L] = true;
            if (x0 < fx0) fx0 = x0;
            if (x1 > fx1) fx1 = x1;
            if (y0 < fy0) fy0 = y0;
            if (y1 > fy1) fy1 = y1;
        }
    }
    if (!keep) { free(lab); free(stack); return false; }
    for (int i = 0; i < n; i++) {
        if (a[i] < 0.5f || (lab[i] && keep[lab[i]])) continue;
        int x = i % w, y = i / w;
        // (the soft edge of the old mark goes too; the frame's own soft edge stays)
        bool by_frame = (x > 0 && lab[i - 1] && keep[lab[i - 1]]) || (x + 1 < w && lab[i + 1] && keep[lab[i + 1]]) ||
                        (y > 0 && lab[i - w] && keep[lab[i - w]]) || (y + 1 < h && lab[i + w] && keep[lab[i + w]]);
        if (!by_frame) c->a[i] = 0;
    }
    free(lab);
    free(stack);
    free(keep);
    float x0 = ax0, y0 = ay0, x1 = ax1 + 1, y1 = ay1 + 1, m = 0.14f;
    if (fx1 >= 0) x0 = fx0, y0 = fy0, x1 = fx1 + 1, y1 = fy1 + 1, m = 0.18f;  // (inside the frame)
    float mx = (x1 - x0) * m, my = (y1 - y0) * m;
    *in = (Inner){x0 + mx, y0 + my, x1 - mx, y1 - my, 1.0f, 0.0f};
    return true;
}

// The keyboard's frame in a picture: its ring (or the trigger's outline) made a key's rounded square, as thick and
// as far in as the ring was across the middle (the dark rim outside it kept), the coverage made that square too.
// The shades stay white / black: the pane gives them the ring's colours.
static void square_frame(Canvas *c, float *a) {
    int w = c->w, h = c->h, x0 = w, y0 = h, x1 = -1, y1 = -1;
    for (int i = 0; i < w * h; i++)
        if (a[i] >= 0.5f) {
            int x = i % w, y = i / w;
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
        }
    if (x1 < 0) return;
    float bw = (float)(x1 + 1 - x0), bh = (float)(y1 + 1 - y0), m = fminf(bw, bh);
    int my = (y0 + y1) / 2, x = x0, rim = 0, ring = 0;  // (across the middle row, from the left)
    while (x <= x1 && a[my * w + x] >= 0.5f && c->a[my * w + x] < 0.5f) rim++, x++;
    while (x <= x1 && c->a[my * w + x] >= 0.5f) ring++, x++;
    if (rim > m * 0.15f) rim = 0;
    if (ring < 2 || ring > m * 0.2f) ring = (int)fmaxf(2.0f, m * 0.09f);
    Canvas cv = {a, w, h};
    memset(a, 0, (size_t)w * h * sizeof *a);
    memset(c->a, 0, (size_t)w * h * sizeof *c->a);
    float r = m * 0.24f, o = (float)rim, t = (float)(rim + ring);
    rrect(&cv, x0, y0, x1 + 1, y1 + 1, r, 1.0f);
    rrect(c, x0 + o, y0 + o, x1 + 1 - o, y1 + 1 - o, fmaxf(r - o, 1.0f), 1.0f);
    rrect(c, x0 + t, y0 + t, x1 + 1 - t, y1 + 1 - t, fmaxf(r - t, 1.0f), 0.0f);
}

// The keyboard's mark inside a picture: the key's name (or its arrow), a mouse for a mouse button
static void key_mark(Canvas *c, Inner in, int sc) {
    float cx = (in.x0 + in.x1) / 2, cy = (in.y0 + in.y1) / 2, w = in.x1 - in.x0, h = in.y1 - in.y0, s = fminf(w, h);
    if (bind_is_mouse(sc)) {  // (white on black: the mouse's dark parts white here)
        float bw = s * 0.5f, bh = s * 0.78f, top = cy - bh / 2, split = top + bh * 0.44f, line = fmaxf(1.5f, bw * 0.12f);
        rrect(c, cx - bw / 2, top, cx + bw / 2, top + bh, bw * 0.48f, in.lv);
        rrect(c, cx - bw / 2 + line, top + line, cx + bw / 2 - line, top + bh - line, bw * 0.4f, in.bg);
        rrect(c, cx - bw / 2, split - line / 2, cx + bw / 2, split + line / 2, 0, in.lv);
        rrect(c, cx - line / 2, top, cx + line / 2, split, 0, in.lv);
        if (sc == BIND_MOUSE_LEFT) rrect(c, cx - bw / 2, top, cx, split, bw * 0.4f, in.lv);
        else if (sc == BIND_MOUSE_RIGHT) rrect(c, cx, top, cx + bw / 2, split, bw * 0.4f, in.lv);
        return;
    }
    char name[16];
    int k = key_name(sc, name, sizeof name);
    float bar = fmaxf(2.0f, s * 0.12f);
    if (k == -5) {
        float rx = cx + s * 0.24f, tp = cy - s * 0.26f, mid = cy + s * 0.1f, lx = cx - s * 0.1f;
        rrect(c, rx - bar / 2, tp, rx + bar / 2, mid + bar / 2, 0, in.lv);
        rrect(c, lx, mid - bar / 2, rx + bar / 2, mid + bar / 2, 0, in.lv);
        arrow(c, lx - s * 0.06f, mid, s * 0.2f, 2, in.lv);
    } else if (k == -6) {
        float lx = cx - s * 0.1f, rx = cx + s * 0.3f;
        rrect(c, lx, cy - bar / 2, rx, cy + bar / 2, 0, in.lv);
        arrow(c, lx - s * 0.08f, cy, s * 0.22f, 2, in.lv);
    } else if (k < 0) arrow(c, cx, cy, s * 0.3f, -k - 1, in.lv);
    else text(c, name, cx, cy, w * 0.92f, h * (strlen(name) > 1 ? 0.42f : 0.62f), in.lv);
}

// The controller's button in a picture: Kenney's (the outlined one), white on black as the ring was, with the dark
// rim the ring had outside it (as thick as across the middle row); the coverage made its silhouette and rim
static bool pic_kenney(Canvas *c, float *a, const char *name) {
    const KPic *k = name ? kenney_pic(name) : NULL;
    if (!k) return false;
    int w = c->w, h = c->h, n = w * h, x0 = w, y0 = h, x1 = -1, y1 = -1;
    for (int i = 0; i < n; i++)
        if (a[i] >= 0.5f) {
            int x = i % w, y = i / w;
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
        }
    if (x1 < 0) return false;
    float m = fminf((float)(x1 + 1 - x0), (float)(y1 + 1 - y0));
    int my = (y0 + y1) / 2, x = x0, rim = 0;  // (across the middle row, from the left: the dark before the ring)
    while (x <= x1 && a[my * w + x] >= 0.5f && c->a[my * w + x] < 0.5f) rim++, x++;
    if (rim > m * 0.15f) rim = 0;
    float *A = malloc((size_t)n * sizeof *A), *L = malloc((size_t)n * sizeof *L);
    bool ok = A && L && kenney_layers(k, w, h, x0 + rim, y0 + rim, x1 + 1 - rim, y1 + 1 - rim, (float)rim, A, L);
    if (ok)
        for (int i = 0; i < n; i++) c->a[i] = A[i], a[i] = fminf(1, A[i] + L[i]);
    free(A);
    free(L);
    return ok;
}

// The tutorials' pictures of the controller or the mouse, drawn `f` times the size of the game's (200x128: on a 1440p
// screen twice enlarged, soft and stepped; owner 2026-12-09). textures.c makes the texture that much larger. From
// Kenney's vector art at 512 px (<name>_hd.png: its 128 px ones are too small for it, and its vector art's circles had
// cut corners, made round). blocks: the game's; out: wb * f x hb * f blocks.
// A Legion Go 2 (diagnostics.c): its own picture, ours in Kenney's manner - its whole outline, the screen, the sticks,
// the d-pad and the four buttons cut out (owner 2026-12-16; from overlay-menu's gamepad-legiongo2-silueta.svg).
static const KPic *console_kpic(int style, bool click) {
    extern bool diagnostics_is_legion_go2(void);
    const char *name = style == STYLE_KEYBOARD ? (click ? "mouse_left_hd" : "mouse_hd") :  // (owner 2026-12-08: the mouse in all of them)
                       style == STYLE_XBOX ? (diagnostics_is_legion_go2() ? "controller_legiongo2_hd" : "controller_xboxseries_hd")
                                           : "controller_playstation5_hd";
    return kenney_pic(name);
}
// The box a picture is fitted in: a controller's shape, 1.45 times as wide as tall; a wider picture (the Legion Go 2's,
// ~2) its own, so that it is as tall as the controllers (owner 2026-12-16: it looked smaller)
static float kpic_ratio(const KPic *kp) {
    float r = kp && kp->h > 0 ? (float)kp->w / kp->h : 0;
    return r > 1.6f ? r : 1.45f;
}
// The console's picture (BC4, its shape): Kenney's mouse (its left button) or controller, as tall as the picture
static bool console_pic(int style, uint32_t wb, uint32_t hb, uint32_t f, uint8_t *out) {
    int W = (int)(wb * f) * 4, H = (int)(hb * f) * 4, n = W * H;
    float *A = malloc((size_t)n * sizeof *A), *L = malloc((size_t)n * sizeof *L);
    pthread_mutex_lock(&g_build_lock);  // (Kenney's pictures' list)
    const KPic *kp = console_kpic(style, true);
    float ww = fminf((float)W, H * kpic_ratio(kp));
    bool ok = A && L && kp && kenney_layers(kp, W, H, W / 2.0f - ww / 2, 0, W / 2.0f + ww / 2, (float)H, 0, A, L);
    pthread_mutex_unlock(&g_build_lock);
    if (ok)
        for (uint32_t by = 0; by < hb * f; by++)
            for (uint32_t bx = 0; bx < wb * f; bx++) {
                uint8_t v[16];
                for (int i = 0; i < 16; i++)
                    v[i] = (uint8_t)lroundf(fminf(fmaxf(A[(by * 4 + i / 4) * W + bx * 4 + i % 4], 0), 1) * 255);
                bc4_encode(v, out + ((size_t)by * wb * f + bx) * 8);
            }
    free(A);
    free(L);
    return ok;
}
// The Joy-Con's (BC5: white silhouettes, the coverage the shape - Kenney's the same way). As the pair's: as tall as the
// Joy-Con, as wide as a controller is, in the middle. The left one's and the right one's pictures (one Joy-Con in the
// middle of each) are shown with the pair's, or together as the pair (the left one dimmed: the pointer's tutorial),
// each moved to its Joy-Con's place in the pair: the right one's has the whole picture, moved by as much, where the
// pair's has it; the left one's nothing (owner 2026-12-08: one picture, of one colour). The pair's right Joy-Con begins
// at x 111 (the game's MDT_Icon_joycon_both).
static bool pad_pic(const char *pn, int style, const uint8_t *blocks, uint32_t wb, uint32_t hb, uint32_t f, uint8_t *out) {
    int x0 = (int)wb * 4, y0 = (int)hb * 4, x1 = -1, y1 = -1;
    for (uint32_t by = 0; by < hb; by++)
        for (uint32_t bx = 0; bx < wb; bx++) {
            uint8_t g[16];
            bc4_decode(blocks + ((size_t)by * wb + bx) * 16 + 8, g);
            for (int i = 0; i < 16; i++)
                if (g[i] >= 128) {
                    int x = (int)bx * 4 + i % 4, y = (int)by * 4 + i / 4;
                    if (x < x0) x0 = x;
                    if (x > x1) x1 = x;
                    if (y < y0) y0 = y;
                    if (y > y1) y1 = y;
                }
        }
    if (x1 < 0) return false;
    // (the right Joy-Con alone, in the middle of its tab - not moved to its place in the pair: the assist mode's player 2
    // cursor tutorials, the game's 2Player_SingleJoyPointer; owner 2026-12-14)
    const bool alone = kb_right_alone();
    int part = strstr(pn, "_left") ? 1 : strstr(pn, "_right") ? 2 : 0, dx = part == 2 && !alone ? (x0 - 111) * (int)f : 0;
    int W = (int)(wb * f) * 4, H = (int)(hb * f) * 4;
    size_t n = (size_t)W * H;
    float *A = NULL, *L = NULL;
    if (part != 1) {
        // (no wider than the pair, 36..163: the right one's picture, moved, holds from the pair's x 37 on)
        float hh = (float)(y1 + 1 - y0), ww, cx = W / 2.0f;
        A = malloc(n * sizeof *A), L = malloc(n * sizeof *L);
        pthread_mutex_lock(&g_build_lock);  // (Kenney's pictures' list)
        const KPic *kp = console_kpic(style, false);
        // (a wide picture - the Legion Go 2's - as wide as allowed, and as tall as that makes it, about the Joy-Con's middle:
        // owner 2026-12-16, larger)
        float r = kpic_ratio(kp), ym = (y0 + y1 + 1) * 0.5f * f, bh = r > 1.6f ? 128.0f * f / r : hh * f;
        ww = (r > 1.6f ? 128.0f : fminf(128.0f, hh * r)) * f;
        bool ok = A && L && kp && kenney_layers(kp, W, H, cx - ww / 2, ym - bh / 2, cx + ww / 2, ym + bh / 2, 0, A, L);
        pthread_mutex_unlock(&g_build_lock);
        free(L);
        if (!ok) { free(A); return false; }
    }
    uint8_t white[16];
    memset(white, 255, sizeof white);
    for (uint32_t by = 0; by < hb * f; by++)
        for (uint32_t bx = 0; bx < wb * f; bx++) {
            uint8_t v[16], *o = out + ((size_t)by * wb * f + bx) * 16;
            for (int i = 0; i < 16; i++) {
                int sx = (int)bx * 4 + i % 4 - dx;  // (in the pair's picture)
                v[i] = A && sx >= 0 && sx < W ? (uint8_t)lroundf(fminf(fmaxf(A[(size_t)(by * 4 + i / 4) * W + sx], 0), 1) * 255) : 0;
            }
            bc4_encode(white, o);
            bc4_encode(v, o + 8);
        }
    free(A);
    return true;
}
// The one / two players cards' pictures (BC5: white, the coverage the shape): a face or a target for each player, kept,
// and its Joy-Con under it (from line 156 on) - the player's own controller or mouse in its place. A player on a
// Nintendo controller keeps the game's.
static bool mode_pic(const char *pn, int style, const uint8_t *blocks, uint32_t wb, uint32_t hb, uint32_t f, uint8_t *out) {
    int w = (int)wb * 4, h = (int)hb * 4, W = w * (int)f, H = h * (int)f, kind = strstr(pn, "01a") ? 1 : strstr(pn, "02a") ? 2 : 3;
    int players = kind == 1 ? 1 : 2, cx[2] = {kind == 1 ? 152 : kind == 2 ? 120 : 80, kind == 2 ? 280 : 224};
    int styles[2] = {players == 2 ? p1_style_two(style) : style, p2_style()};
    float cy = kind == 2 ? 198 : 192, half_w = 46, half_h = 31;
    size_t n = (size_t)W * H;
    float *g = malloc((size_t)w * h * sizeof *g), *c = malloc(n * sizeof *c), *A = malloc(n * sizeof *A), *L = malloc(n * sizeof *L);
    bool ok = g && c && A && L;
    if (ok) {
        for (int by = 0; by < (int)hb; by++)
            for (int bx = 0; bx < (int)wb; bx++) {
                uint8_t v[16];
                bc4_decode(blocks + ((size_t)by * wb + bx) * 16 + 8, v);
                for (int i = 0; i < 16; i++) {
                    int x = bx * 4 + i % 4, y = by * 4 + i / 4, p = players == 2 && x >= w / 2;
                    g[y * w + x] = y >= 156 && styles[p] != STYLE_GAME ? 0 : v[i] / 255.0f;
                }
            }
        for (int y = 0; y < H; y++)  // (the faces, f times as large)
            for (int x = 0; x < W; x++) {
                float sx = fminf(fmaxf((x + 0.5f) / f - 0.5f, 0), w - 1), sy = fminf(fmaxf((y + 0.5f) / f - 0.5f, 0), h - 1);
                int x0 = (int)sx, y0 = (int)sy, x1 = x0 + 1 < w ? x0 + 1 : x0, y1 = y0 + 1 < h ? y0 + 1 : y0;
                float tx = sx - x0, ty = sy - y0;
                c[(size_t)y * W + x] = (g[y0 * w + x0] * (1 - tx) + g[y0 * w + x1] * tx) * (1 - ty) + (g[y1 * w + x0] * (1 - tx) + g[y1 * w + x1] * tx) * ty;
            }
        pthread_mutex_lock(&g_build_lock);  // (Kenney's pictures' list)
        for (int p = 0; p < players && ok; p++) {
            if (styles[p] == STYLE_GAME) continue;
            const KPic *kp = console_kpic(styles[p], false);
            // (worked out in the icon's own box, not in the whole card: 10 times less)
            int bw = (int)(2 * half_w) * (int)f, bh = (int)(2 * half_h) * (int)f, bx = (cx[p] - (int)half_w) * (int)f, by = (int)(cy - half_h) * (int)f;
            ok = kp && bx >= 0 && by >= 0 && bx + bw <= W && by + bh <= H && kenney_layers(kp, bw, bh, 0, 0, bw, bh, 0, A, L);
            for (int y = 0; y < bh && ok; y++)
                for (int x = 0; x < bw; x++) {
                    float *o = &c[(size_t)(by + y) * W + bx + x];
                    *o = fmaxf(*o, A[y * bw + x]);
                }
        }
        pthread_mutex_unlock(&g_build_lock);
    }
    uint8_t white[16];
    memset(white, 255, sizeof white);
    for (uint32_t by = 0; by < hb * f && ok; by++)
        for (uint32_t bx = 0; bx < wb * f; bx++) {
            uint8_t v[16], *o = out + ((size_t)by * wb * f + bx) * 16;
            for (int i = 0; i < 16; i++) v[i] = (uint8_t)lroundf(fminf(fmaxf(c[(size_t)(by * 4 + i / 4) * W + bx * 4 + i % 4], 0), 1) * 255);
            bc4_encode(white, o);
            bc4_encode(v, o + 8);
        }
    free(g);
    free(c);
    free(A);
    free(L);
    return ok;
}
uint32_t kbprompts_scale(int which, uint32_t window_h) {
    int k = which - 2;
    if (which < 2 || k >= NPICS || (k_pics[k].slot != SLOT_PAD_PIC && k_pics[k].slot != SLOT_CONSOLE_PIC && k_pics[k].slot != SLOT_MODE_PIC)) return 1;
    if (!kbprompts_active() || (kbprompts_generation() & 3) == STYLE_GAME) return 1;
    uint32_t f = (window_h + 719) / 720;  // (the game's layouts are 720 lines tall, these pictures a texel a line)
    return f < 1 ? 1 : f > 4 ? 4 : f;
}
// The last drawing of each picture is kept (owner 2026-12-11): the game uploads its layouts' pictures again every time a
// book opens or closes, and drawing the two players' cards took 80 ms of the render thread each - two frozen frames.
static struct { uint8_t *px; uint32_t gen, f; } g_scaled[NPICS];
static pthread_mutex_t g_scaled_lock = PTHREAD_MUTEX_INITIALIZER;
bool kbprompts_draw_scaled(int which, const uint8_t *blocks, uint32_t wb, uint32_t hb, uint32_t f, uint8_t *out) {
    uint32_t gen = kbprompts_generation();
    int k = which - 2, style = (int)(gen & 3);
    if (k < 0 || k >= NPICS || wb != pics.wb[k] || hb != pics.hb[k] || style == STYLE_GAME) return false;
    size_t size = (size_t)wb * hb * pics.bpb[k] * f * f;
    pthread_mutex_lock(&g_scaled_lock);
    bool kept = g_scaled[k].px && g_scaled[k].gen == gen && g_scaled[k].f == f;
    if (kept) memcpy(out, g_scaled[k].px, size);
    pthread_mutex_unlock(&g_scaled_lock);
    if (kept) return true;
    bool ok = k_pics[k].slot == SLOT_PAD_PIC && pics.bpb[k] == 16 ? pad_pic(k_pics[k].name, style, blocks, wb, hb, f, out) :
              k_pics[k].slot == SLOT_CONSOLE_PIC && pics.bpb[k] == 8 ? console_pic(style, wb, hb, f, out) :
              k_pics[k].slot == SLOT_MODE_PIC && pics.bpb[k] == 16 ? mode_pic(k_pics[k].name, style, blocks, wb, hb, f, out) : false;
    if (ok) LOG("[prompts] %s: %s icon drawn (%ux)\n", k_pics[k].name, style == STYLE_KEYBOARD ? "keyboard" :
                style == STYLE_XBOX ? "Xbox" : "PlayStation", f);
    uint8_t *px = ok ? malloc(size) : NULL;
    if (px) {
        memcpy(px, out, size);
        pthread_mutex_lock(&g_scaled_lock);
        free(g_scaled[k].px);
        g_scaled[k].px = px, g_scaled[k].gen = gen, g_scaled[k].f = f;
        pthread_mutex_unlock(&g_scaled_lock);
    }
    return ok;
}

static struct { int which; uint32_t gen; uint8_t *blocks; } g_pic_cache[16];
static unsigned g_pic_next;

// ---------------------------------------------------------------- the title menu's words, in the game's font
// The VR page's word (owner 2026-12-09: in the game's own letters): the title menu's buttons' font as the game
// uploaded it (TitleFont32's sheet, kept by kbprompts_identify), else its text font (MessageFont38's: cur, g_orig) - a
// font's sheet in its file couldn't be decoded the same way (no block height matched its cells). Our own words (never
// the game's text), in capitals; a letter the font hasn't: the English word; no sheet yet: Roboto, redrawn when it
// comes (kbprompts_generation).
typedef struct { FontRef f; uint8_t *px; int state; } SheetFont;  // (px: the sheet's texels, stored orientation)
static uint32_t utf8_next(const char **p) {
    const uint8_t *s = (const uint8_t *)*p;
    uint32_t c = s[0];
    int n = c < 0x80 ? 1 : c >> 5 == 6 ? 2 : c >> 4 == 14 ? 3 : 4;
    if (n > 1) { c &= 0x3F >> (n - 1); for (int i = 1; i < n && s[i]; i++) c = c << 6 | (s[i] & 0x3F); }
    *p += n;
    return c;
}
// The word in the sheet font's letters (as text(): the letters' dark part, capitals level), centred; false: a letter
// it hasn't. Under g_build_lock: orig_at reads cur / g_orig, set to this font meanwhile.
static bool word_in_font(SheetFont *sf, Canvas *c, const char *s, float cx, float cy, float maxw, float maxh, float lv) {
    if (sf->state != 1) return false;
    const FontRef *keep_cur = cur;
    uint8_t *keep_orig = g_orig;
    uint32_t keep_w = g_W, keep_h = g_H;
    cur = &sf->f, g_orig = sf->px, g_W = sf->f.w, g_H = sf->f.h;
    int g[16], bx0[16], by0[16], bx1[16], by1[16], top = 1 << 30, bot = -1, n = 0;
    bool ok = true;
    for (const char *p = s; *p && ok; n++) {
        if (n == 16) { ok = false; break; }
        g[n] = glyph_of(cur, utf8_next(&p));
        if (g[n] < 0) { ok = false; break; }
        letter_box(g[n], &bx0[n], &by0[n], &bx1[n], &by1[n]);
        if (bx1[n] < 0) { ok = false; break; }
        if (by0[n] < top) top = by0[n];
        if (by1[n] > bot) bot = by1[n];
    }
    if (ok && n) {
        float tall = (float)(bot - top + 1), gap = tall * 0.12f, width = 0;
        for (int i = 0; i < n; i++) width += (float)(bx1[i] - bx0[i] + 1) + (i + 1 < n ? gap : 0);
        float k = fminf(maxh / tall, maxw / width), pen = cx - width * k / 2, y0 = cy - tall * k / 2;
        for (int i = 0; i < n; i++) {
            float w = (float)(bx1[i] - bx0[i] + 1) * k;
            for (int y = (int)floorf(y0); y <= (int)ceilf(y0 + tall * k); y++)
                for (int x = (int)floorf(pen); x <= (int)ceilf(pen + w); x++) {
                    float cov = 0;  // (3x3 samples per pixel)
                    for (int j = 0; j < 3; j++)
                        for (int ii = 0; ii < 3; ii++) {
                            float sx = bx0[i] + (x + (ii + 0.5f) / 3 - pen) / k, sy = top + (y + (j + 0.5f) / 3 - y0) / k;
                            if (sx >= bx0[i] - 1 && sx <= bx1[i] + 1) cov += letter_cov(g[i], sx - 0.5f, sy - 0.5f);
                        }
                    put(c, x, y, cov / 9, lv);
                }
            pen += w + gap * k;
        }
    }
    cur = keep_cur, g_orig = keep_orig, g_W = keep_w, g_H = keep_h;
    return ok && n;
}

// The VR page's word picture (BC3, the colour block one colour: its goggles' picture), in the title menu's buttons'
// font and their dark red (owner 2026-12-09)
static void word_pic(uint8_t *blocks, uint32_t wb, uint32_t hb) {
    const char *lang = settings_language();
    static const struct { const char *lang, *word; } words[] = {
        {"es", "OPCIONES"}, {"fr", "OPTIONS"}, {"de", "OPTIONEN"}, {"it", "OPZIONI"}, {"nl", "OPTIES"},
        {"ja", "\xe3\x82\xaa\xe3\x83\x97\xe3\x82\xb7\xe3\x83\xa7\xe3\x83\xb3"},  // (オプション)
    };
    const char *word = "OPTIONS", *english = word;
    for (size_t i = 0; i < sizeof words / sizeof *words; i++)
        if (!strncmp(lang, words[i].lang, 2)) word = words[i].word;
    int W = (int)wb * 4, H = (int)hb * 4;
    float *a = calloc((size_t)W * H, sizeof *a);
    if (!a) return;
    Canvas c = {a, W, H};
    float maxw = W * 0.85f, maxh = H * 0.28f;
    pthread_mutex_lock(&g_build_lock);  // (the font rasterizer's state, and cur / g_orig)
    SheetFont game = {{0}, NULL, 0}, title = {{0}, NULL, 0};
    if (cur && g_orig) game.f = *cur, game.px = g_orig, game.state = 1;
    if (g_title_px) title.f = g_title_font, title.px = g_title_px, title.state = 1;
    const char *how = "the buttons' font";
    if (!word_in_font(&title, &c, word, W / 2.0f, H / 2.0f, maxw, maxh, 1) &&
        !(title.state == 1 && word_in_font(&title, &c, english, W / 2.0f, H / 2.0f, maxw, maxh, 1) && (word = english)) &&
        (how = "the text font") &&
        !word_in_font(&game, &c, word, W / 2.0f, H / 2.0f, maxw, maxh, 1) &&
        !(game.state == 1 && word_in_font(&game, &c, english, W / 2.0f, H / 2.0f, maxw, maxh, 1) && (word = english))) {
        how = "Roboto";  // (until the sheet comes: kbprompts_generation then redraws it; ASCII only)
        for (const char *p = word; *p; p++) if ((unsigned char)*p >= 0x80) { word = english; break; }
        text_roboto(&c, word, W / 2.0f, H / 2.0f, maxw, maxh, 1);
    }
    pthread_mutex_unlock(&g_build_lock);
    for (uint32_t by = 0; by < hb; by++)
        for (uint32_t bx = 0; bx < wb; bx++) {
            uint8_t v[16], *b = blocks + ((size_t)by * wb + bx) * 16;
            for (int i = 0; i < 16; i++)
                v[i] = (uint8_t)lroundf(fminf(fmaxf(a[(by * 4 + i / 4) * W + bx * 4 + i % 4], 0), 1) * 255);
            bc4_encode(v, b);
            b[8] = b[10] = 0x00, b[9] = b[11] = 0x78;  // (colour 0 and 1: #7B0000, the buttons' dark red, as RGB565 0x7800)
            memset(b + 12, 0, 4);                      // (every texel colour 0)
        }
    free(a);
    static int nlog;
    if (nlog++ < 4) LOG("[prompts] the VR page's picture drawn as \"%s\" (%s)\n", word, how);
}

static void pic_apply(int k, uint8_t *blocks, uint32_t wb, uint32_t hb) {
    if (k >= 0 && k < NPICS && (k_pics[k].slot == SLOT_OPTIONS_PIC || k_pics[k].slot == SLOT_BLANK_PIC)) {
        // (with any icons, the game's too)
        if (wb != pics.wb[k] || hb != pics.hb[k]) return;
        if (k_pics[k].slot == SLOT_BLANK_PIC) memset(blocks, 0, (size_t)wb * hb * pics.bpb[k]);
        else word_pic(blocks, wb, hb);
        return;
    }
    if (k < 0 || k >= NPICS || wb != pics.wb[k] || hb != pics.hb[k] || !kbprompts_active()) return;
    if (k_pics[k].like && !pics.like[k]) return;
    uint32_t gen = pic_generation(k);
    int style = (int)(gen & 3);
    if (style == STYLE_GAME) return;  // (the game's bytes, as uploaded)
    if (k_pics[k].slot < 0) {  // (hidden: all of it 0, the coverage too)
        memset(blocks, 0, (size_t)wb * hb * pics.bpb[k]);
        return;
    }
    if (k_pics[k].slot == SLOT_CONSOLE_PIC || k_pics[k].slot == SLOT_PAD_PIC || k_pics[k].slot == SLOT_MODE_PIC) {  // (at the game's size: a 720p window)
        size_t size = (size_t)wb * hb * pics.bpb[k];
        uint8_t *out = malloc(size);
        if (out && kbprompts_draw_scaled(k + 2, blocks, wb, hb, 1, out)) memcpy(blocks, out, size);
        free(out);
        return;
    }
    size_t size = (size_t)wb * hb * 16;
    pthread_mutex_lock(&g_pic_lock);
    for (int i = 0; i < 16; i++)
        if (g_pic_cache[i].blocks && g_pic_cache[i].which == k && g_pic_cache[i].gen == gen) {
            memcpy(blocks, g_pic_cache[i].blocks, size);
            pthread_mutex_unlock(&g_pic_lock);
            return;
        }
    pthread_mutex_unlock(&g_pic_lock);
    uint32_t W = wb * 4, H = hb * 4;
    float *shade = malloc((size_t)W * H * sizeof *shade), *cover = malloc((size_t)W * H * sizeof *cover);
    uint8_t *out = malloc(size);
    if (!shade || !cover || !out) { free(shade); free(cover); free(out); return; }
    if (pics.like[k]) memcpy(blocks, pics.like[k], size);  // (drawn from that picture)
    memcpy(out, blocks, size);
    for (uint32_t by = 0; by < hb; by++)
        for (uint32_t bx = 0; bx < wb; bx++) {
            uint8_t r[16], g[16];
            bc4_decode(blocks + ((size_t)by * wb + bx) * 16, r);
            bc4_decode(blocks + ((size_t)by * wb + bx) * 16 + 8, g);
            for (int i = 0; i < 16; i++) {
                size_t p = (size_t)(by * 4 + i / 4) * W + bx * 4 + i % 4;
                shade[p] = r[i] / 255.0f, cover[p] = g[i] / 255.0f;
            }
        }
    // The new icon fits the coverage's box: what the blocks hold past the picture's edge isn't part of it (the A of the
    // level book and the windows, 74 x 74 in blocks of 76: drawn for 76, its right and bottom were cut flat; owner
    // 2026-12-10), and its last pixel on each side stays clear, so the round edge is soft there too
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++)
            if (!x || !y || x + 1 >= pics.w[k] || y + 1 >= pics.h[k]) cover[(size_t)y * W + x] = 0;
    Canvas c = {shade, (int)W, (int)H};
    Inner in;
    bool drawn = false, kenney = false;  // (kenney: the coverage is the picture's too)
    int slot = k_pics[k].slot;
    pthread_mutex_lock(&g_build_lock);  // (the font rasterizer's state)
    g_roboto = true;
    if (pic_frame(&c, cover, &in)) {
        char name[64];
        // the guide balloons' ZR (point and touch) with the mouse camera: the left click, as the tutorials say
        const char *pic = k_pics[k].like ? k_pics[k].like : k_pics[k].name;
        bool click = style == STYLE_KEYBOARD && !strcmp(pic, "SKPBalloonIcon_ZR^t");
        if (click && pic_kenney(&c, cover, "mouse_left_outline")) drawn = kenney = true;
        // ... and with a touch on a handheld's screen: the finger (pic_touch; ours, outlined from Kenney's filled one)
        else if ((gen & GEN_TOUCH) && pic_kenney(&c, cover, "touch_tap_outline")) drawn = kenney = true;
        // (an exception to the outlined ones) ... and with the DualSense's touchpad moving the cursor: the touchpad coloured, a white hand on it (its press
        // touches; owner 2026-12-09). Made from Kenney's playstation5_touchpad and _touch: the hand cut out, a rim round it
        else if (style == STYLE_PLAYSTATION && ds_touchpad() && !strcmp(pic, "SKPBalloonIcon_ZR^t") &&
                 pic_kenney(&c, cover, "playstation5_touchpad_hand"))
            drawn = kenney = true;
        else if (style == STYLE_KEYBOARD) {
            if (g_bind_key[slot] && pic_kenney(&c, cover, kenney_key_name(g_bind_key[slot], name, sizeof name)))
                drawn = kenney = true;
            else if (g_bind_key[slot]) square_frame(&c, cover), key_mark(&c, in, g_bind_key[slot]), drawn = true;
        } else {
            int host = bind_prompt_host(slot);
            if (host >= 0 && pic_kenney(&c, cover, kenney_name(host, style, name, sizeof name)))
                drawn = kenney = true;
            else if (host >= 0) pad_mark(&c, in, host, style), drawn = true;
        }
    }
    g_roboto = false;
    pthread_mutex_unlock(&g_build_lock);
    if (drawn) {
        for (uint32_t by = 0; by < hb; by++)
            for (uint32_t bx = 0; bx < wb; bx++) {
                uint8_t v[16];
                for (int i = 0; i < 16; i++)
                    v[i] = (uint8_t)lroundf(fminf(fmaxf(shade[(size_t)(by * 4 + i / 4) * W + bx * 4 + i % 4], 0), 1) * 255);
                bc4_encode(v, out + ((size_t)by * wb + bx) * 16);
                if (style == STYLE_KEYBOARD || kenney) {  // (the coverage: the square's, or Kenney's picture's)
                    for (int i = 0; i < 16; i++)
                        v[i] = (uint8_t)lroundf(fminf(fmaxf(cover[(size_t)(by * 4 + i / 4) * W + bx * 4 + i % 4], 0), 1) * 255);
                    bc4_encode(v, out + ((size_t)by * wb + bx) * 16 + 8);
                }
            }
        memcpy(blocks, out, size);
        const char *dump = getenv("CTOAD_DUMP_PROMPTS");  // (tests) <path>.pic<k>.<style>.pgm: shade | coverage
        if (dump) {
            char path[1100];
            snprintf(path, sizeof path, "%s.pic%d.%d.pgm", dump, k, style);
            FILE *f = fopen(path, "wb");
            if (f) {
                fprintf(f, "P5 %u %u 255\n", W * 2, H);
                for (uint32_t y = 0; y < H; y++) {
                    for (uint32_t x = 0; x < W; x++) fputc((int)lroundf(fminf(fmaxf(shade[y * W + x], 0), 1) * 255), f);
                    for (uint32_t x = 0; x < W; x++) fputc((int)lroundf(cover[y * W + x] * 255), f);
                }
                fclose(f);
            }
        }
        LOG("[prompts] %s: %s icon drawn\n", k_pics[k].name, style == STYLE_KEYBOARD ? "keyboard" :
            style == STYLE_XBOX ? "Xbox" : "PlayStation");
    }
    pthread_mutex_lock(&g_pic_lock);
    unsigned slot_i = g_pic_next++ % 16;
    free(g_pic_cache[slot_i].blocks);
    g_pic_cache[slot_i].which = k, g_pic_cache[slot_i].gen = gen, g_pic_cache[slot_i].blocks = drawn ? out : NULL;
    if (!drawn) free(out);
    pthread_mutex_unlock(&g_pic_lock);
    free(shade);
    free(cover);
}
