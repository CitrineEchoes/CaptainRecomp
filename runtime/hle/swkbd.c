// Software keyboard (naming Link on a new file, ...). On the Switch nn::swkbd::ShowKeyboard launches the keyboard
// library applet; our am service has no applets, so the game crashed. ShowKeyboard is replaced here: the overlay
// (runtime/ui/menu.mm menu_keyboard_run) asks for the text - typed directly with a keyboard, an on-screen keyboard
// with a controller - while this (game) thread keeps re-presenting the last frame.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../settings.h"

int menu_keyboard_run(const char *initial, int max_len, char *out, int cap);  // runtime/ui/menu.mm

// The keyboard's header text as UTF-8, from the config's UTF-16 field (a few 16-bit units at most: one line).
static void utf16_to_utf8(const uint16_t *s, int units, char *out, size_t cap) {
    if (!out || !cap) return;
    size_t k = 0;
    for (int i = 0; i < units && s[i]; i++) {
        unsigned c = s[i];
        if (c >= 0xd800 && c <= 0xdbff && i + 1 < units && s[i + 1] >= 0xdc00 && s[i + 1] <= 0xdfff)
            c = 0x10000u + ((c - 0xd800u) << 10) + (s[++i] - 0xdc00u);
        unsigned char b[4];
        int n = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
        if (n == 1) b[0] = (unsigned char)c;
        else if (n == 2) b[0] = 0xc0 | (unsigned char)(c >> 6), b[1] = 0x80 | (unsigned char)(c & 0x3f);
        else if (n == 3) b[0] = 0xe0 | (unsigned char)(c >> 12), b[1] = 0x80 | (unsigned char)((c >> 6) & 0x3f),
                         b[2] = 0x80 | (unsigned char)(c & 0x3f);
        else b[0] = 0xf0 | (unsigned char)(c >> 18), b[1] = 0x80 | (unsigned char)((c >> 12) & 0x3f),
             b[2] = 0x80 | (unsigned char)((c >> 6) & 0x3f), b[3] = 0x80 | (unsigned char)(c & 0x3f);
        for (int q = 0; q < n; q++)
            if (k + 1 < cap) out[k++] = (char)b[q];
    }
    out[k] = 0;
}

// nn::swkbd::ShowKeyboard(nn::swkbd::String *out, const nn::swkbd::ShowKeyboardArg &arg) -> nn::Result
// String = {void *ptr; size_t bufSize}
// ShowKeyboardArg (probed 2026-10-08, naming Link): +0x3ac text max length, +0x3b0 min length, +0x3c0 / +0x3c4
// initial text offset / length (UTF-16) in the work buffer at +0x4d0. The game reads the answer as UTF-8.
// The arg starts with libnx's SwkbdArgCommon (checked against .refs/libnx-swkbd/libnx_swkbd.h): type u32 at 0x0,
// okButtonText u16[9] at 0x4, left / right at 0x16 / 0x18, dicFlag / pad at 0x1a / 0x1b, keySetDisableBitmask 0x1c,
// initialCursorPos 0x20, headerText u16[65] at 0x24, subText u16[129] at 0xa6, guideText u16[257] at 0x1a8, pad
// 0x3aa, stringLenMax 0x3ac (the field this HLE already reads), stringLenMin 0x3b0, ..., initialStringOffset 0x3c0,
// initialStringSize 0x3c4. The 0x3ac / 0x3c0 anchors pin the layout to that struct, so the header is at 0x24 (65
// units).
HLE_FUNC("_ZN2nn5swkbd12ShowKeyboardEPNS0_6StringERKNS0_15ShowKeyboardArgE", swkbd_show) {
    uint64_t out = c->x[0], arg = c->x[1];
    uint64_t ptr = LD64(out), size = LD64(out + 8);
    int max_len = (int)*(const int32_t *)(uintptr_t)(arg + 0x3ac);
    uint32_t off = *(const uint32_t *)(uintptr_t)(arg + 0x3c0), n = *(const uint32_t *)(uintptr_t)(arg + 0x3c4);
    uint64_t wb = LD64(arg + 0x4d0);
    char initial[96] = "";
    for (uint32_t i = 0; wb && i < n && i < sizeof initial - 1; i++) {
        uint16_t ch = *(const uint16_t *)(uintptr_t)(wb + off + 2 * i);
        initial[i] = ch < 0x80 ? (char)ch : '?';
    }
    char text[96];
    // (scripted runs: CTOAD_SWKBD_TEXT="a;b;..." answers the keyboards in order, without showing one)
    static const char *script;
    static int script_init;
    if (!script_init) { script_init = 1; script = getenv("CTOAD_SWKBD_TEXT"); }
    int ok;
    if (script && *script) {
        const char *end = strchr(script, ';');
        size_t len = end ? (size_t)(end - script) : strlen(script);
        snprintf(text, sizeof text, "%.*s", (int)(len < sizeof text ? len : sizeof text - 1), script);
        script = end ? end + 1 : script + len;
        ok = 1;
    } else {
        const char *start = initial;
        ok = menu_keyboard_run(start, max_len, text, sizeof text);
    }
    if (!ok) snprintf(text, sizeof text, "%s", initial);  // cancelled: keep what was there
    LOG("[swkbd] name entry (max %d, initial \"%s\"): %s \"%s\"\n", max_len, initial, ok ? "entered" : "cancelled", text);
    if (ptr && size) {
        memset((void *)(uintptr_t)ptr, 0, size);
        snprintf((char *)(uintptr_t)ptr, size, "%s", text);
    }
    c->x[0] = 0;
}
