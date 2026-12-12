// CaptainRecomp's look (runtime/ui): one palette for the start page, the menu, its option rows, the Controls
// page, the on-screen keyboard. Since 0.4.1 (owner 2026-11-17: "same black and red, just more modern and easy to use"):
// solid charcoal panels and surfaces, white text with a calm grey for the secondary, and red as the colour of action -
// the primary button filled red, the selected row and sidebar entry tinted red with a red bar on their left.
// (The icon is the captain's cap, docs/icon: the owner's drawing, 2026-12-09.)
#pragma once
#include "imgui.h"
#include <math.h>
#include <string.h>
#include <float.h>

#define THEME_RGB(r, g, b, a) ImVec4((r) / 255.0f, (g) / 255.0f, (b) / 255.0f, (a))
// the palette
// The palette lives in one place (g_theme, menu.mm), so a game can have its own (theme_captain_toad: the course book's
// cream pages, red cover and gold) - every page reads it through the names below. tint: what the dark theme's
// see-through whites become (hover, the scrollbar, alternate rows); light: dark text on light surfaces. Cover / CoverText: the tab bar and its tabs' names.
struct Theme { ImVec4 Panel, Sidebar, Surface, SurfaceHover, Accent, AccentRest, Box, BoxHot, AccentHot, AccentTint, AccentDeep, AccentSoft, Gold, Text, TextDim, TextOff, Line, Warn, Tint, Cover, CoverText; bool light; };
extern Theme g_theme;
// The book (Captain Toad's menu, menu.mm): the room between its two pages, where the spine is; 0 = no book. The page
// (option_rows.mm) puts the rows on the left page and the picture and the description on the right one.
extern float g_book_gutter;
#define THEME_DEFAULTS {THEME_RGB(0, 0, 0, 1), THEME_RGB(20, 20, 23, 1), THEME_RGB(31, 31, 35, 1), THEME_RGB(46, 46, 52, 1), THEME_RGB(104, 104, 112, 0.95f), THEME_RGB(80, 80, 88, 0.8f), THEME_RGB(44, 44, 50, 1), THEME_RGB(58, 58, 66, 1), THEME_RGB(128, 128, 136, 0.95f), THEME_RGB(255, 255, 255, 0.10f), THEME_RGB(60, 60, 66, 1), THEME_RGB(255, 255, 255, 1), THEME_RGB(228, 0, 25, 1), THEME_RGB(255, 255, 255, 1), THEME_RGB(172, 172, 180, 1), THEME_RGB(96, 96, 104, 1), THEME_RGB(255, 255, 255, 0.10f), THEME_RGB(224, 154, 43, 1), THEME_RGB(255, 255, 255, 1), THEME_RGB(20, 20, 23, 1), THEME_RGB(172, 172, 180, 1), false}
static inline ImVec4 theme_tint(float a) { ImVec4 t = g_theme.Tint; t.w = a; return t; }
// (the game's own HUD colours - a deep navy for panels, Mario's red for the
// values and the primary button, the coins' gold for the cursor - in the layout of the settings menus the owner likes:
// tabs along the top, rows with a filled value box, the picture and the description on the right)
#define kPanelV (g_theme.Panel)              // pitch black (owner 2026-11-20)          // the menu window, the start page's card
#define kSidebarV (g_theme.Sidebar)           // the tab bar, the description card, info boxes
#define kSurfaceV (g_theme.Surface)           // fields, buttons, rows
#define kSurfaceHoverV (g_theme.SurfaceHover)     // ... under the mouse / the cursor
#define kAccentV (g_theme.Accent)   // (owner 2026-11-23: black / grey / white - was Mario red)           // Mario red: value boxes, the primary button
#define kAccentRestV (g_theme.AccentRest)       // value boxes of the rows the cursor isn't on
#define kBoxV (g_theme.Box)              // value boxes: a lighter charcoal than the rows
#define kBoxHotV (g_theme.BoxHot)           // ... on the row the cursor is on
#define kAccentHotV (g_theme.AccentHot)       // ... the selected row's / under the mouse
#define kAccentTintV (g_theme.AccentTint)    // the selected tab
#define kAccentDeepV (g_theme.AccentDeep)        // pressed; a value box's inactive half
#define kAccentSoftV (g_theme.AccentSoft)     // a value that isn't the default (white)
#define kGoldV (g_theme.Gold)            // the cursor's outline: Mario red (owner 2026-11-23; was coin gold)            // coin gold: the cursor's outline, the selected tab
#define kTextV (g_theme.Text)
#define kTextDimV (g_theme.TextDim)        // secondary text, tabs not shown
#define kTextOffV (g_theme.TextOff)         // greyed out
#define kLineV (g_theme.Line)       // separators
#define kWarnV (g_theme.Warn)            // a conflict (one key bound twice)

static inline ImU32 theme_u32(ImVec4 c, float alpha = -1) {
    if (alpha >= 0) c.w = alpha;
    return ImGui::ColorConvertFloat4ToU32(c);
}
#define kAccent theme_u32(kAccentV)
#define kAccentDim theme_u32(kAccentV, 0.43f)
#define kText theme_u32(kTextV)
#define kTextDim theme_u32(kTextDimV)
#define kTextOff theme_u32(kTextOffV)
#define kGold theme_u32(kGoldV)

// The old icon's pipe (no longer the icon) in a square of `size` at p: a green pipe with its wider lip, a light stripe and
// a dark shade, and a small gold star above it. bg: the colour behind it (unused, kept for the callers).
static inline void theme_logo(ImDrawList *dl, ImVec2 p, float size, ImU32 col, ImU32 bg) {
    (void)bg;
    float u = size / 16;  // the icon's 16-pixel grid
    auto r = [&](float x, float y, float w, float h, ImU32 c) {
        dl->AddRectFilled(ImVec2(p.x + x * u, p.y + y * u), ImVec2(p.x + (x + w) * u, p.y + (y + h) * u), c);
    };
    ImU32 dark = IM_COL32(16, 80, 36, 255), light = IM_COL32(150, 236, 130, 255), edge = IM_COL32(8, 40, 18, 255);
    ImU32 gold = IM_COL32(245, 197, 66, 255);
    r(4, 9, 8, 7, edge), r(5, 9, 6, 7, col), r(6, 9, 1, 7, light), r(9, 9, 2, 7, dark);  // the body
    r(3, 6, 10, 4, edge), r(3.5f, 6.5f, 9, 3, col), r(4.5f, 6.5f, 1, 3, light), r(10, 6.5f, 2.5f, 3, dark);  // the lip
    r(7, 1, 2, 4, gold), r(6, 2, 4, 2, gold), r(5, 2.5f, 6, 1, gold);  // the star
}

// ---- The in-game menu's look (owner 2026-12-06: the HTML / CSS mockup "Options - Audio Menu-updated.html"): black,
// grey text, a gold accent (the title's: owner 2026-12-09, was the mockup's orange), tabs in capitals along a hairline, rows divided by hairlines, the selected row
// tinted gold with a gold bar on its left, sliders as a tick track, choices as < value > over segments, the
// description on the right with the live picture under it, the key hints centred at the bottom. g_ov is true while
// the in-game menu is drawn (the start page keeps its own look). Sizes are the mockup's CSS pixels times ov_unit():
// its 13 px text is the menu font's size.
extern bool g_ov;
static inline float ov_unit(void) { return ImGui::GetFontSize() / 13.0f; }
// A value sliding to its new place (the tab bars): about 0.15 s; snap: there at once
static inline void ov_ease(float &v, float to, bool snap) {
    float d = to - v;
    v = snap || fabsf(d) < 0.002f ? to : v + d * (1 - expf(-20 * fminf(ImGui::GetIO().DeltaTime, 0.05f)));
}
static inline ImU32 ov_col(int r, int g, int b, float a = 1) { return IM_COL32(r, g, b, (int)(a * 255 + 0.5f)); }
static inline float ov_line(float u) { return fmaxf(1.0f, roundf(u)); }  // (a CSS 1px line)
#define OV_ACCENT 245, 184, 28
#define OV_ACCENT_BRIGHT 255, 210, 77
// text with CSS letter-spacing (em: of the size): its width, and drawn (bold: drawn twice, a hair apart - weight 600)
static inline float ov_text_w(ImFont *f, float size, const char *s, float em) {
    float w = 0;
    int n = 0;
    for (const char *p = s; *p;) {
        int len = (*p & 0x80) == 0 ? 1 : (*p & 0xe0) == 0xc0 ? 2 : (*p & 0xf0) == 0xe0 ? 3 : 4;
        w += f->CalcTextSizeA(size, FLT_MAX, 0, p, p + len).x;
        p += len, n++;
    }
    return w + (n > 1 ? (n - 1) * em * size : 0);
}
static inline void ov_text(ImDrawList *dl, ImFont *f, float size, ImVec2 at, ImU32 col, const char *s, float em = 0,
                           bool bold = false) {
    if (em == 0) {
        dl->AddText(f, size, at, col, s);
        if (bold) dl->AddText(f, size, ImVec2(at.x + fmaxf(0.5f, size * 0.035f), at.y), col, s);
        return;
    }
    for (const char *p = s; *p;) {
        int len = (*p & 0x80) == 0 ? 1 : (*p & 0xe0) == 0xc0 ? 2 : (*p & 0xf0) == 0xe0 ? 3 : 4;
        dl->AddText(f, size, at, col, p, p + len);
        if (bold) dl->AddText(f, size, ImVec2(at.x + fmaxf(0.5f, size * 0.035f), at.y), col, p, p + len);
        at.x += f->CalcTextSizeA(size, FLT_MAX, 0, p, p + len).x + em * size;
        p += len;
    }
}
// a light key cap (.keycap: 17 px high, at least 17 wide, #e6e6e6, dark bold 11 px; .wide for words: 10.5 px), its
// top-left at `at`; arrows ("Left" / "Right" / "Up" / "Down") drawn as triangles. Returns its width.
// menu.mm: a button prompt picture (runtime/ui/prompts, Kenney's Input Prompts, CC0) for a hint token ("A", "Cross",
// "LB", "Q", "Enter", "Left"...) - fam -1 the keyboard, else input_pad_family's - `h` high with its top-left at `at`
// (dl NULL: measured only). Returns its width, 0 when there's no picture for it (the drawn one is used instead).
float menu_prompt_icon(ImDrawList *dl, ImVec2 at, float h, const char *tok, int fam);
// the same for one picture by its file name ("xbox_lt": runtime/ui/prompts/xbox_lt.png), tinted (alpha: dimmed)
float menu_prompt_png(ImDrawList *dl, ImVec2 at, float h, const char *name, ImU32 tint = IM_COL32_WHITE);
static inline float ov_keycap(ImDrawList *dl, ImVec2 at, const char *tok, float u) {
    if (float pw = menu_prompt_icon(dl, at, 17 * u, tok, -1)) return pw;  // (Kenney's key caps: owner 2026-12-06)
    ImFont *f = ImGui::GetFont();
    int arrow = !strcmp(tok, "Left") ? 0 : !strcmp(tok, "Right") ? 1 : !strcmp(tok, "Up") ? 2 : !strcmp(tok, "Down") ? 3 : -1;
    bool wide = arrow < 0 && strlen(tok) > 1;
    float h = 17 * u, fs = (wide ? 10.5f : 11) * u, pad = (wide ? 6 : 4) * u;
    float tw = arrow >= 0 ? 0 : f->CalcTextSizeA(fs, FLT_MAX, 0, tok).x, w = fmaxf(h, tw + 2 * pad);
    if (!dl) return w;  // (measured only)
    ImU32 ink = ov_col(11, 11, 11);
    dl->AddRectFilled(at, ImVec2(at.x + w, at.y + h), ov_col(230, 230, 230), 2 * u);
    ImVec2 m(at.x + w * 0.5f, at.y + h * 0.5f);
    if (arrow >= 0) {
        float q = h * 0.22f, k = q * 0.75f;
        if (arrow == 0) dl->AddTriangleFilled(ImVec2(m.x - q, m.y), ImVec2(m.x + k, m.y - q), ImVec2(m.x + k, m.y + q), ink);
        else if (arrow == 1) dl->AddTriangleFilled(ImVec2(m.x + q, m.y), ImVec2(m.x - k, m.y + q), ImVec2(m.x - k, m.y - q), ink);
        else if (arrow == 2) dl->AddTriangleFilled(ImVec2(m.x, m.y - q), ImVec2(m.x + q, m.y + k), ImVec2(m.x - q, m.y + k), ink);
        else dl->AddTriangleFilled(ImVec2(m.x, m.y + q), ImVec2(m.x - q, m.y - k), ImVec2(m.x + q, m.y - k), ink);
    } else {
        ov_text(dl, f, fs, ImVec2(m.x - tw * 0.5f, m.y - fs * 0.5f), ink, tok, 0, true);
    }
    return w;
}
