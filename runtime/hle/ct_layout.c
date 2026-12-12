// Captain Toad: the title menu's eShop button as a text button (owner 2026-12-09: "copy the other buttons, the ones
// with text, where the eShop one goes"). Its button closes the game (hle/captain_toad.c eshop_welcome); the eShop's
// own button (ButtonEshopParts) is a picture of the shop's logo, no text box. The menu's layout (SeasonSelect.bflyt,
// in LayoutData/SeasonSelect.szs) gets its eShop slot (the part ParButtonEshop) made as the EXTRA button's
// (ParButtonSp: a ButtonSeasonParts, as PARTE 1...): that part's properties, the eShop slot's own place and size. Its
// text box's text: our word, in the layout itself - no message id, so the game's messages don't change it. The states
// the game gives the season buttons only (no "NEW", no gold face): hle/captain_toad.c season_appear.
//
// Made from the player's own file when the game opens its RomFS (services/fs.c rom_index), served in its place.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../romfs_read.h"
#include "../rt.h"
#include "../settings.h"

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8), p[2] = (uint8_t)(v >> 16), p[3] = (uint8_t)(v >> 24); }
static void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }

// The word, our own, in letters every region's button font has (the Americas' lacks Q and Y: no QUIT)
static const char *quit_word(void) {
    const char *l = settings_language();
    static const struct { const char *lang, *word; } words[] = {
        {"es", "SALIR"}, {"fr", "SORTIR"}, {"de", "Beenden"}, {"it", "ESCI"}, {"nl", "Afsluiten"},
        {"ja", "\xe3\x81\x8a\xe3\x82\x8f\xe3\x82\x8b"},  // (おわる)
    };
    for (size_t i = 0; i < sizeof words / sizeof *words; i++)
        if (!strncmp(l, words[i].lang, 2)) return words[i].word;
    return "EXIT";
}

static size_t utf16(const char *s, uint16_t *out, size_t cap) {
    size_t n = 0;
    for (const uint8_t *p = (const uint8_t *)s; *p && n < cap;) {
        uint32_t c = *p;
        int k = c < 0x80 ? 1 : c >> 5 == 6 ? 2 : c >> 4 == 14 ? 3 : 4;
        if (k > 1) { c &= 0x3Fu >> (k - 1); for (int i = 1; i < k && p[i]; i++) c = c << 6 | (p[i] & 0x3F); }
        p += k;
        out[n++] = (uint16_t)c;
    }
    return n;
}

// A section of the layout: its offset by magic and pane name (a pane's name at +0x0C); 0 none
static size_t find_pane(const uint8_t *f, size_t n, const char *magic, const char *name) {
    size_t i = f[6] | f[7] << 8;
    while (i + 8 <= n) {
        uint32_t sz = rd32(f + i + 4);
        if (!memcmp(f + i, magic, 4) && i + 0x24 <= n && !strncmp((const char *)f + i + 0xC, name, 24)) return i;
        if (sz < 8) break;
        i += sz;
    }
    return 0;
}

// The layout f (n bytes) with a copy of its material k added at the end of its material list (mat1: a count, the
// materials' offsets, the materials), its colour the text's (a material's white colour, +0x28: its text drawn in it)
// rgba; *idx: the copy's index. NULL: no such material.
static uint8_t *add_material(const uint8_t *f, size_t n, uint32_t k, uint32_t rgba, uint32_t *idx, size_t *out_n) {
    size_t m = 0, i = f[6] | f[7] << 8;
    while (i + 8 <= n && !m) {
        uint32_t sz = rd32(f + i + 4);
        if (!memcmp(f + i, "mat1", 4)) m = i;
        if (sz < 8) break;
        i += sz;
    }
    if (!m) return NULL;
    uint32_t m_n = rd32(f + m + 4), count = f[m + 8] | f[m + 9] << 8;
    if (k >= count || m + 0xC + (count + 1) * 4 > n || m + m_n > n) return NULL;
    uint32_t at = rd32(f + m + 0xC + k * 4), end = k + 1 < count ? rd32(f + m + 0xC + (k + 1) * 4) : m_n;
    if (at < 0xC + count * 4 || end <= at || end > m_n || end - at < 0x2C) return NULL;
    uint32_t len = end - at, new_n = m_n + 4 + len;
    *out_n = n + 4 + len;
    uint8_t *o = calloc(1, *out_n), *q = o + m;
    if (!o) return NULL;
    memcpy(o, f, m);
    memcpy(q, f + m, 0xC);
    for (uint32_t j = 0; j < count; j++) wr32(q + 0xC + j * 4, rd32(f + m + 0xC + j * 4) + 4);  // (the list: 4 bytes more)
    wr32(q + 0xC + count * 4, m_n + 4);
    memcpy(q + 0xC + (count + 1) * 4, f + m + 0xC + count * 4, m_n - 0xC - count * 4);
    memcpy(q + m_n + 4, f + m + at, len);
    q[m_n + 4 + 0x28] = (uint8_t)(rgba >> 24), q[m_n + 4 + 0x29] = (uint8_t)(rgba >> 16);
    q[m_n + 4 + 0x2A] = (uint8_t)(rgba >> 8), q[m_n + 4 + 0x2B] = (uint8_t)rgba;
    wr32(q + 4, new_n), wr16(q + 8, count + 1);
    memcpy(o + m + new_n, f + m + m_n, n - m - m_n);
    wr32(o + 0xC, (uint32_t)*out_n);
    *idx = count;
    return o;
}

// The DLC button's pane drawn before the VR one's (OPCIONES): a button pressed jumps over the one above it, which the
// game draws first - and the DLC's, now above OPCIONES, came after it and covered it (owner 2026-12-10). Its sections
// (the pane and its children, pas1 ... pae1) moved before the VR pane's, among the other buttons; the panes it leaves
// and the ones it joins are at 0, 0 at full size, so it stays where it is. In place, the same size.
static void dlc_under_options(uint8_t *f, size_t n) {
    size_t vr = find_pane(f, n, "pan1", "VR"), dlc = find_pane(f, n, "pan1", "DLC"), end = dlc;
    if (!vr || !dlc || dlc < vr) return;
    int depth = 0;
    while (end + 8 <= n) {
        uint32_t sz = rd32(f + end + 4);
        if (sz < 8 || end + sz > n) return;
        bool in = !memcmp(f + end, "pas1", 4), out = !memcmp(f + end, "pae1", 4);
        end += sz, depth += in - out;
        if (out && !depth) break;
        if (out && depth < 0) return;
    }
    if (depth) return;
    size_t len = end - dlc;
    uint8_t *t = malloc(len);
    if (!t) return;
    memcpy(t, f + dlc, len);
    memmove(f + vr + len, f + vr, dlc - vr);
    memcpy(f + vr, t, len);
    free(t);
}

// SeasonSelect.bflyt with its eShop slot as a text button; NULL: not the layout this was made for
static uint8_t *new_layout(const uint8_t *f, size_t n, size_t *out_n) {
    if (n < 0x14 || memcmp(f, "FLYT", 4) || f[4] != 0xFF || f[5] != 0xFE) return NULL;
    size_t tpl = find_pane(f, n, "prt1", "ParButtonSp"), es = find_pane(f, n, "prt1", "ParButtonEshop");
    if (!tpl || !es) return NULL;
    uint32_t tpl_n = rd32(f + tpl + 4), es_n = rd32(f + es + 4);
    if (tpl_n < 0x60 || es_n < 0x54 || tpl + tpl_n > n || es + es_n > n) return NULL;
    // the EXTRA part's properties: 0x28 bytes each from +0x60 (a name, usage flags, then the overriding pane's offset);
    // TxtSeason's text box the last thing in the part (its text, then its message id, at the end)
    uint32_t props = rd32(f + tpl + 0x54), txt = 0;
    for (uint32_t k = 0; k < props && 0x60 + (k + 1) * 0x28 <= tpl_n; k++) {
        const uint8_t *e = f + tpl + 0x60 + k * 0x28;
        if (!strncmp((const char *)e, "TxtSeason", 24)) txt = rd32(e + 0x1C);
    }
    if (!txt || txt + 0x84 > tpl_n || memcmp(f + tpl + txt, "txt1", 4) || txt + rd32(f + tpl + txt + 4) != tpl_n) return NULL;
    uint32_t text_at = rd32(f + tpl + txt + 0x64);
    if (text_at < 0x84 || txt + text_at > tpl_n) return NULL;
    uint16_t word[24];
    size_t wn = utf16(quit_word(), word, 23);
    word[wn++] = 0;
    size_t tbytes = (wn * 2 + 3) & ~(size_t)3;
    size_t part_n = txt + text_at + tbytes;  // (the eShop slot's own pane - its name, place and size - then EXTRA's part)
    *out_n = n - es_n + part_n;
    uint8_t *o = calloc(1, *out_n), *p = o + es;
    if (!o) return NULL;
    memcpy(o, f, es);
    memcpy(p, f + es, 0x54);
    memcpy(p + 0x54, f + tpl + 0x54, txt + text_at - 0x54);
    memcpy(p + txt + text_at, word, wn * 2);
    wr32(p + 4, (uint32_t)part_n);
    uint8_t *t = p + txt;
    wr32(t + 4, text_at + (uint32_t)tbytes);
    wr16(t + 0x54, (uint32_t)wn * 2), wr16(t + 0x56, (uint32_t)wn * 2);  // (its buffer and its text, in bytes)
    wr32(t + 0x80, 0);                                                    // (no message id)
    memcpy(o + es + part_n, f + es + es_n, n - es - es_n);
    wr32(o + 0xC, (uint32_t)*out_n);
    // the VR button's word (ours, longer: hle/ct_texts.c k_always): room for 16 letters in its text box - the layout has
    // room for "VR" alone, and in Japanese, where the game's message is that too, 3 letters of ours showed
    size_t vr = find_pane(o, *out_n, "prt1", "ParButtonVR");
    for (uint32_t k = 0, vn = vr ? rd32(o + vr + 4) : 0; vr && k < rd32(o + vr + 0x54) && 0x60 + (k + 1) * 0x28 <= vn; k++) {
        const uint8_t *e = o + vr + 0x60 + k * 0x28;
        uint32_t at = rd32(e + 0x1C);
        if (!strncmp((const char *)e, "TxtSeason", 24) && at && at + 0x84 <= vn && !memcmp(o + vr + at, "txt1", 4))
            wr16(o + vr + at + 0x54, 34);
    }
    // its letters dark grey (owner 2026-12-09: the others' dark red, a colour of the game's own - the "2 players" text's
    // grey; the layout's colours linear, 0x17 about 85 on screen): its own material, a copy of its text's
    uint32_t mat = t[0x58] | t[0x59] << 8, idx = 0;
    size_t gn = 0;
    uint8_t *g = add_material(o, *out_n, mat, 0x171717FFu, &idx, &gn);
    if (!g) return o;  // (the game's colour)
    free(o);
    size_t e2 = find_pane(g, gn, "prt1", "ParButtonEshop");
    if (!e2) { free(g); return NULL; }
    wr16(g + e2 + txt + 0x58, idx);
    for (uint32_t k = 0; k < props; k++)  // (its property's material flag: the material used - as the DLC button's)
        if (!strncmp((const char *)g + e2 + 0x60 + k * 0x28, "TxtSeason", 24)) g[e2 + 0x60 + k * 0x28 + 0x1A] |= 1;
    *out_n = gn;
    return g;
}

// With the DLC the game puts its button (ESPECIAL) where the eShop's goes, and our Quit with it was gone. Both instead
// (owner 2026-12-10): the DLC's in the list, after the parts, Quit at the bottom as without it. Which buttons there are
// and where the pad goes from each is a BYML of the menu's archive for each state of the save (InitButtonGroupS1...:
// the parts open, Bonus: EXTRA too): the DLC's made again with the two. Their places: captain_toad.c season_dlc_places.
typedef struct { const char *down, *left, *name, *parts, *right, *up; } MenuButton;

static size_t byml_strings(uint8_t *o, const char *const *s, int n) {  // (a string table: sorted, its offsets, the text)
    size_t at = 4 + 4 * (size_t)(n + 1);
    wr32(o, 0xC2 | (uint32_t)n << 8);
    for (int i = 0; i < n; i++) {
        wr32(o + 4 + 4 * i, (uint32_t)at);
        memcpy(o + at, s[i], strlen(s[i]) + 1), at += strlen(s[i]) + 1;
    }
    wr32(o + 4 + 4 * n, (uint32_t)at);
    return (at + 3) & ~(size_t)3;
}
static int str_cmp(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

static uint8_t *dlc_buttons(const uint8_t *old, size_t old_n, int parts, bool extra, size_t *out_n) {
    static const char *const season[] = {CT_SEASON "1", CT_SEASON "2", CT_SEASON "3"};
    static const char *const part[] = {"ParButton1", "ParButton2", "ParButton3"};
    static const char trick[] = CT_SEASON "TrickArt";
    if (old_n < 0x10 || old[0] != 'Y' || old[1] != 'B') return NULL;
    MenuButton b[9] = {{.name = "\xe3\x83\x9c\xe3\x82\xbf\xe3\x83\xb3\xe3\x82\xab\xe3\x83\xbc\xe3\x82\xbd\xe3\x83\xab", .parts = "ParCursor"}};
    int n = 1;
    for (int k = 0; k < parts; k++) b[n++] = (MenuButton){.name = season[k], .parts = parts == 1 ? "ParButton0" : part[k]};
    if (extra) b[n++] = (MenuButton){.name = CT_SEASON "4", .parts = "ParButtonSp"};
    b[n++] = (MenuButton){.name = CT_SEASON "5", .parts = "ParButtonDLC"};
    b[n++] = (MenuButton){.name = "VR", .parts = "ParButtonVR"};
    b[n++] = (MenuButton){.name = "eShop", .parts = "ParButtonEshop", .left = trick};
    for (int k = 1; k < n; k++) b[k].up = k > 1 ? b[k - 1].name : NULL, b[k].down = k + 1 < n ? b[k + 1].name : NULL;
    b[n++] = (MenuButton){.name = trick, .parts = "ParButtonTrickArt", .right = "eShop"};

    static const char *const keys[6] = {"Down", "Left", "Name", "PartsName", "Right", "Up"};  // (MenuButton's order)
    const char *vals[64];
    int vn = 0, un = 0;
    for (int k = 0; k < n; k++)
        for (int f = 0; f < 6; f++)
            if (((const char *const *)&b[k])[f]) vals[vn++] = ((const char *const *)&b[k])[f];
    qsort(vals, (size_t)vn, sizeof *vals, str_cmp);
    for (int k = 0; k < vn; k++)
        if (!un || strcmp(vals[un - 1], vals[k])) vals[un++] = vals[k];
    uint8_t *o = calloc(1, 4096);  // (some 700 bytes)
    if (!o) return NULL;
    memcpy(o, old, 4);  // (its magic and version)
    size_t at = 0x10;
    wr32(o + 4, (uint32_t)at), at += byml_strings(o + at, keys, 6);
    wr32(o + 8, (uint32_t)at), at += byml_strings(o + at, vals, un);
    wr32(o + 12, (uint32_t)at);
    uint8_t *list = o + at, *dest = list + 4 + ((n + 3) & ~3);
    wr32(list, 0xC0 | (uint32_t)n << 8);
    at += 4 + ((size_t)(n + 3) & ~(size_t)3) + 4 * (size_t)n;
    for (int k = 0; k < n; k++) {
        uint32_t cnt = 0;
        list[4 + k] = 0xC1, wr32(dest + 4 * k, (uint32_t)at);
        for (uint32_t f = 0; f < 6; f++) {
            const char *v = ((const char *const *)&b[k])[f];
            if (!v) continue;
            const char **hit = bsearch(&v, vals, (size_t)un, sizeof *vals, str_cmp);
            uint8_t *e = o + at + 4 + 8 * cnt++;
            wr32(e, f | 0xA0u << 24), wr32(e + 4, (uint32_t)(hit - vals));
        }
        wr32(o + at, 0xC1 | cnt << 8);
        at += 4 + 8 * (size_t)cnt;
    }
    *out_n = at;
    return o;
}

// The menu's archive (n bytes, malloc'd: freed when replaced) with those lists; all six or none
static uint8_t *with_dlc_buttons(uint8_t *arc, size_t n, size_t *out_n) {
    uint8_t *cur = arc;
    size_t cn = n;
    for (int k = 0; k < 6; k++) {
        char name[40];
        snprintf(name, sizeof name, "InitButtonGroupS%d%s.byml", k % 3 + 1, k >= 3 ? "Bonus" : "");
        size_t on = 0, bn = 0, nn = 0;
        const uint8_t *old = sarc_find(cur, cn, name, &on);
        uint8_t *b = old ? dlc_buttons(old, on, k % 3 + 1, k >= 3, &bn) : NULL;
        uint8_t *next = b ? sarc_replace_file(cur, cn, name, b, bn, &nn) : NULL;
        free(b);
        if (cur != arc) free(cur);
        if (!next) {
            LOG("[ct] title menu: %s not as expected - the DLC's button in Quit's place\n", name);
            return NULL;
        }
        cur = next, cn = nn;
    }
    *out_n = cn;
    return cur;
}

uint8_t *ct_title_layout(const uint8_t *szs, size_t n, size_t *out_n) {
    size_t dn = 0, ln = 0, bn = 0, new_n = 0, inner_n = 0, outer_n = 0;
    uint8_t *d = yaz0_decode(szs, n, &dn), *lay = NULL, *inner = NULL, *outer = NULL, *res = NULL;
    const uint8_t *arc = d ? sarc_find(d, dn, "layout.lyarc", &ln) : NULL;
    const uint8_t *blyt = arc ? sarc_find(arc, ln, "blyt/SeasonSelect.bflyt", &bn) : NULL;
    if (blyt && (lay = new_layout(blyt, bn, &new_n))) dlc_under_options(lay, new_n);
    if (lay &&
        (inner = sarc_replace_file(arc, ln, "blyt/SeasonSelect.bflyt", lay, new_n, &inner_n)) &&
        (outer = sarc_replace_file(d, dn, "layout.lyarc", inner, inner_n, &outer_n)))
    {
        size_t both_n = 0;
        uint8_t *both = with_dlc_buttons(outer, outer_n, &both_n);
        if (both) free(outer), outer = both, outer_n = both_n;
        res = yaz0_store(outer, outer_n, szs, out_n);
    }
    LOG("[ct] title menu: the eShop button %s\n", res ? "made a text button (\"Quit\")" : "left as it is (its layout not as expected)");
    free(d), free(lay), free(inner), free(outer);
    return res;
}
