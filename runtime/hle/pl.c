// nn::pl shared system fonts. The Switch's system fonts are not part of the game; in order of preference:
//  1. CTOAD_FONT=<file> (.ttf / .otf / .ttc face 0 / .bfttf)
//  2. a dump from the user's own console in fonts/: nintendo_udsg-r_std_003.bfttf (Standard, Morisawa UD Shin Go)
//     and nintendo_ext_003.bfttf (NintendoExt button glyphs); plain .ttf versions of those names also work
//  3. a Japanese gothic like UD Shin Go (much closer to the game's look than Arial): Hiragino Sans W4 on macOS,
//     Yu Gothic Regular / Medium on Windows
//  4. Arial; on Linux DejaVu Sans, Noto Sans or Liberation Sans, whichever the distribution has
//  5. Roboto Medium, shipped next to the app for the menu (Apache 2.0): so a system with none of those fonts still
//     starts (Manjaro, Bazzite: #16)
// .bfttf is the console's obfuscated TTF: 8-byte header (magic, size) then every u32 XORed with a fixed key.
// .ttc collections get face 0 copied out as a standalone font (the game's font engine wants one sfnt).
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "../hle.h"
#include "../paths.h"

typedef struct { uint64_t addr, size; } Font;
static Font fonts[2];  // [0] Standard (every type), [1] NintendoExt when a dump provides it
// Korean and Chinese (types 1-4): their own fonts - the Standard substitute (Yu Gothic, Arial, DejaVu) has no Hangul,
// so every Korean text the game draws in a system font showed "???" (#46: the map's brochure). Loaded when the game
// first asks for that type; one file serves every type that uses it.
static Font cjk[5];
static int cjk_tried[5];
static struct { char path[600]; Font f; } cjk_seen[5];  // (the file each type loaded: another type with it shares it)

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

static uint8_t *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    *len = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *p = malloc(*len + 4);
    if (fread(p, 1, *len, f) != *len) { free(p); p = NULL; }
    fclose(f);
    return p;
}

// .bfttf -> TTF in place (returns the new length, 0 if it isn't one)
static size_t bfttf_decode(uint8_t *d, size_t len) {
    static const uint32_t KEY = 0x49621806;
    if (len < 12) return 0;
    for (int swap = 0; swap < 2; swap++) {  // the key's byte order differs between descriptions; accept both
        uint32_t k = swap ? __builtin_bswap32(KEY) : KEY;
        uint32_t w0, w1, w2;
        memcpy(&w0, d, 4); memcpy(&w1, d + 4, 4); memcpy(&w2, d + 8, 4);
        uint32_t size = w1 ^ k, ver = w2 ^ k;
        if (size == 0 || size > len - 8 || (ver != 0x00000100u && ver != 0x4F54544Fu)) continue;  // sfnt 1.0 / OTTO
        (void)w0;
        for (size_t i = 0; i + 4 <= size; i += 4) {
            uint32_t w;
            memcpy(&w, d + 8 + i, 4);
            w ^= k;
            memcpy(d + i, &w, 4);
        }
        return size;
    }
    return 0;
}

// .ttc -> face 0 as its own sfnt (table data copied, offsets rewritten)
static uint8_t *ttc_face0(const uint8_t *f, size_t len, size_t *out_len) {
    if (len < 16 || memcmp(f, "ttcf", 4)) return NULL;
    uint32_t o = be32(f + 12);
    if (o + 12 > len) return NULL;
    uint32_t nt = (uint32_t)f[o + 4] << 8 | f[o + 5];
    size_t total = 12 + 16 * nt;
    for (uint32_t i = 0; i < nt; i++) total += (be32(f + o + 12 + 16 * i + 12) + 3) & ~3u;
    uint8_t *out = calloc(1, total);
    memcpy(out, f + o, 12);
    size_t pos = 12 + 16 * nt;
    for (uint32_t i = 0; i < nt; i++) {
        const uint8_t *e = f + o + 12 + 16 * i;
        uint32_t off = be32(e + 8), n = be32(e + 12);
        if ((size_t)off + n > len) { free(out); return NULL; }
        memcpy(out + 12 + 16 * i, e, 8);  // tag, checksum
        put32(out + 12 + 16 * i + 8, (uint32_t)pos);
        put32(out + 12 + 16 * i + 12, n);
        memcpy(out + pos, f + off, n);
        pos += (n + 3) & ~3u;
    }
    *out_len = total;
    return out;
}

static int load_one(const char *path, Font *ft) {
    size_t len;
    uint8_t *d = read_file(path, &len);
    if (!d) return 0;
    size_t n = strlen(path);
    if (n > 6 && !strcasecmp(path + n - 6, ".bfttf")) {
        len = bfttf_decode(d, len);
        if (!len) { LOG("[pl] %s: not a valid .bfttf\n", path); free(d); return 0; }
    } else if (len >= 4 && !memcmp(d, "ttcf", 4)) {
        size_t l2;
        uint8_t *f0 = ttc_face0(d, len, &l2);
        free(d);
        if (!f0) { LOG("[pl] %s: bad font collection\n", path); return 0; }
        d = f0;
        len = l2;
    }
    void *p = hle_alloc(len + 16);
    memcpy(p, d, len);
    free(d);
    ft->addr = (uint64_t)p;
    ft->size = len;
    LOG("[pl] system font %s (%zu bytes)\n", path, len);
    return 1;
}

static int g_fonts_loaded;
RT_ON_RESET(pl_reset) {
    g_fonts_loaded = 0;
    memset(fonts, 0, sizeof fonts);
    memset(cjk, 0, sizeof cjk), memset(cjk_tried, 0, sizeof cjk_tried), memset(cjk_seen, 0, sizeof cjk_seen);
}  // (they were in the HLE heap)

static void load_fonts(void) {
    if (g_fonts_loaded) return;
    g_fonts_loaded = 1;
    const char *env = getenv("CTOAD_FONT");
    const char *std[] = {env, "fonts/nintendo_udsg-r_std_003.bfttf", "fonts/nintendo_udsg-r_std_003.ttf",
                         "fonts/nintendo_udsgr_std_003.ttf", "fonts/nintendo_udsgr_std_003.bfttf",
                         "/System/Library/Fonts/ヒラギノ角ゴシック W4.ttc", "C:/Windows/Fonts/YuGothR.ttc",
                         "C:/Windows/Fonts/YuGothM.ttc", "/System/Library/Fonts/Supplemental/Arial.ttf",
                         "C:/Windows/Fonts/arial.ttf",
                         // Linux: first a TrueType Japanese gothic where the distribution has one - the console's
                         // font is one (UD Shin Go): the map's brochure in DejaVu read as "a wrong font" (#146) -
                         // IPAex Gothic, VL Gothic, Takao Gothic; then DejaVu Sans (Debian / Ubuntu, Arch, Fedora).
                         // Not Noto Sans CJK: CFF outlines, which the game's font engine crashes on (it wants TrueType)
                         "/usr/share/fonts/OTF/ipaexg.ttf", "/usr/share/fonts/TTF/ipaexg.ttf",
                         "/usr/share/fonts/opentype/ipaexfont-gothic/ipaexg.ttf", "/usr/share/fonts/ipa-ex-gothic/ipaexg.ttf",
                         "/usr/share/fonts/truetype/vlgothic/VL-Gothic-Regular.ttf", "/usr/share/fonts/vl-gothic/VL-Gothic-Regular.ttf",
                         "/usr/share/fonts/TTF/VL-Gothic-Regular.ttf",
                         "/usr/share/fonts/truetype/takao-gothic/TakaoGothic.ttf", "/usr/share/fonts/TTF/TakaoGothic.ttf",
                         "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/usr/share/fonts/TTF/DejaVuSans.ttf",
                         "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf", "/usr/share/fonts/dejavu/DejaVuSans.ttf",
                         // Noto Sans' static TrueType (Arch, Debian / Ubuntu, Fedora), Liberation Sans (Fedora, Debian)
                         "/usr/share/fonts/noto/NotoSans-Regular.ttf", "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
                         "/usr/share/fonts/google-noto/NotoSans-Regular.ttf",
                         "/usr/share/fonts/liberation-sans/LiberationSans-Regular.ttf",
                         "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
                         "/usr/share/fonts/TTF/LiberationSans-Regular.ttf"};
    for (size_t i = 0; i < sizeof std / sizeof *std && !fonts[0].addr; i++)
        if (std[i]) load_one(std[i], &fonts[0]);
    char shipped[1100];  // (the menu's font, next to the app: always there in a release)
    if (!fonts[0].addr && rt_resource("Roboto-Medium.ttf", "third_party/imgui/misc/fonts/Roboto-Medium.ttf", shipped,
                                      sizeof shipped))
        load_one(shipped, &fonts[0]);
    if (!fonts[0].addr) FATAL("no usable system font substitute (and Roboto-Medium.ttf is missing next to the app)\n");
    if (!load_one("fonts/nintendo_ext_003.bfttf", &fonts[1])) load_one("fonts/nintendo_ext_003.ttf", &fonts[1]);
}

// A font for Korean / Chinese: a dump from the user's console in fonts/, else a system font with the script in TrueType
// outlines (the game's font engine crashes on CFF - Noto Sans CJK): Windows' Malgun Gothic / YaHei / JhengHei, the
// Go Noto Kurrent that Steam ships (Linux: Hangul, CJK and kana), Nanum Gothic.
static void load_cjk(int type) {
    if (cjk_tried[type]) return;
    cjk_tried[type] = 1;
    char steam1[600] = "", steam2[600] = "";
    const char *home = getenv("HOME");
    if (home) {
        snprintf(steam1, sizeof steam1, "%s/.local/share/Steam/clientui/fonts/GoNotoKurrent-Regular.ttf", home);
        snprintf(steam2, sizeof steam2, "%s/.steam/steam/clientui/fonts/GoNotoKurrent-Regular.ttf", home);
    }
    const char *ko[] = {"fonts/nintendo_udsg-r_ko_003.bfttf", "fonts/nintendo_udsg-r_ko_003.ttf", "C:/Windows/Fonts/malgun.ttf",
                        steam1, steam2, "/usr/share/fonts/nanum/NanumGothic.ttf", "/usr/share/fonts/truetype/nanum/NanumGothic.ttf",
                        "/usr/share/fonts/naver-nanum/NanumGothic.ttf", "/System/Library/Fonts/AppleSDGothicNeo.ttc"};
    const char *cn[] = {"fonts/nintendo_udjxh-db_zh-cn_003.bfttf", "fonts/nintendo_udjxh-db_zh-cn_003.ttf", "C:/Windows/Fonts/msyh.ttc",
                        steam1, steam2, "/System/Library/Fonts/PingFang.ttc"};
    const char *tw[] = {"fonts/nintendo_udjxh-db_zh-tw_003.bfttf", "fonts/nintendo_udjxh-db_zh-tw_003.ttf", "C:/Windows/Fonts/msjh.ttc",
                        steam1, steam2, "/System/Library/Fonts/PingFang.ttc"};
    const char **list = type == 4 ? ko : type == 3 ? tw : cn;
    size_t n = type == 4 ? sizeof ko / sizeof *ko : type == 3 ? sizeof tw / sizeof *tw : sizeof cn / sizeof *cn;
    for (size_t i = 0; i < n && !cjk[type].addr; i++) {
        if (!list[i] || !*list[i]) continue;
        FILE *f = fopen(list[i], "rb");
        if (!f) continue;
        fclose(f);
        for (int t = 1; t <= 4; t++) if (cjk_seen[t].f.addr && !strcmp(cjk_seen[t].path, list[i])) cjk[type] = cjk_seen[t].f;
        if (!cjk[type].addr && load_one(list[i], &cjk[type])) {
            snprintf(cjk_seen[type].path, sizeof cjk_seen[type].path, "%s", list[i]);
            cjk_seen[type].f = cjk[type];
        }
    }
    if (!cjk[type].addr) LOG("[pl] no %s font found: that text uses the standard font (dump yours into fonts/)\n",
                             type == 4 ? "Korean" : "Chinese");
}

// SharedFontType: 0 Standard, 1 ChineseSimple, 2 ChineseSimpleExt, 3 ChineseTraditional, 4 Korean, 5 NintendoExt
// (one lock: these are called on the game's own threads, and load_fonts / load_cjk mark a font loaded before they read
// it - a second thread asking at that moment got address 0 and size 0, and the game drew no text that run, as #235 and
// #193 look)
static pthread_mutex_t font_lock = PTHREAD_MUTEX_INITIALIZER;
static const Font *font_for(uint64_t type) {
    pthread_mutex_lock(&font_lock);
    load_fonts();
    const Font *f = type == 5 && fonts[1].addr ? &fonts[1] : &fonts[0];
    if (type >= 1 && type <= 4) {
        load_cjk((int)type);
        if (cjk[type].addr) f = &cjk[type];
    }
    pthread_mutex_unlock(&font_lock);
    return f;
}

HLE_FUNC("_ZN2nn2pl22GetSharedFontLoadStateENS0_14SharedFontTypeE", pl_get_load_state) { c->x[0] = 1; }
HLE_FUNC("_ZN2nn2pl20GetSharedFontAddressENS0_14SharedFontTypeE", pl_get_address) { c->x[0] = font_for(c->x[0])->addr; }
HLE_FUNC("_ZN2nn2pl17GetSharedFontSizeENS0_14SharedFontTypeE", pl_get_size) { c->x[0] = font_for(c->x[0])->size; }
