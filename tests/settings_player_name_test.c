// The account nickname setting (runtime/settings.c settings_player_name, the menu's Mods tab "Player name";
// runtime/services/acc.c serves it as the account's nickname): the 32-byte UTF-8 cut (a character is never split),
// the order CTOAD_PLAYER_NAME > the setting > "Link" (vanilla), and `player_name`'s line in settings.ini - an empty
// value saved empty and loaded back empty, spaces inside a name kept, and the name kept by "Restore defaults". The
// real settings.c runs; what the app is around it is below.
// Run: make test-settings-player-name (tests/settings_player_name_test.c, the Makefile's test-* targets).
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// The real settings.c, with its statics in reach: a new start below reads again what a start reads once
#include "settings.c"
static void settings_test_unload(void) {
    g_settings_loaded = false;
    g_player_name_read = false;
}

// ---- the app around settings.c: nothing loads a controller or a display here
#include "input_bind.h"
int16_t g_bind_pad[BIND_PAD_COUNT], g_bind_key[BIND_KEY_COUNT];
bool bind_settings_load(const char *key, const char *val) { (void)key, (void)val; return false; }
void bind_settings_save(FILE *f) { (void)f; }
uint64_t plat_total_ram(void) { return 16ull << 30; }

// ---- the checks
static char g_dir[1024], g_file[1200];
static Settings g_first;  // (as every start has it: settings_load changes only what the file's lines say)

static void ini(const char *text) {
    FILE *f = fopen(g_file, "w");
    assert(f);
    fputs(text, f);
    fclose(f);
}

// a start on the settings file, as the app's: the first-start settings, then the file's lines
static void start(void) {
    settings_test_unload();
    g_settings = g_first;
    settings_load();
}

// the "player_name =" line settings_save wrote
static void saved_name(char *out, size_t cap) {
    char line[256] = "";
    FILE *f = fopen(g_file, "r");
    assert(f);
    while (fgets(line, sizeof line, f)) if (!strncmp(line, "player_name =", 13)) break;
    fclose(f);
    snprintf(out, cap, "%s", line);
}

// the name as a server sees it, from the setting as if typed (the once-a-start read again: no start here)
static const char *name_now(const char *setting) {
    snprintf(g_settings.player_name, sizeof g_settings.player_name, "%s", setting);
    settings_test_unload();
    return settings_player_name();
}

static void round_trip(void) {
    char line[256];
    // no line at all: empty
    ini("show_fps = 0\n");
    start();
    assert(!strcmp(g_settings.player_name, ""));
    // a name: spaces inside it kept, only the line's ending trimmed
    ini("player_name = Player  One \r\nshow_fps = 0\r\n");
    start();
    assert(!strcmp(g_settings.player_name, "Player  One"));
    // saved as it is, and read back the same
    settings_save();
    saved_name(line, sizeof line);
    assert(!strcmp(line, "player_name = Player  One\n"));
    start();
    assert(!strcmp(g_settings.player_name, "Player  One"));
    // empty: saved empty, read back ""
    snprintf(g_settings.player_name, sizeof g_settings.player_name, "%s", "");
    settings_save();
    saved_name(line, sizeof line);
    assert(!strcmp(line, "player_name = \n"));
    start();
    assert(!strcmp(g_settings.player_name, ""));
    // from the file to a server's view
    ini("player_name = Player  One\n");
    start();
    assert(!strcmp(settings_player_name(), "Player  One"));
}

static void names(void) {
    // vanilla: no variable, empty setting: Link
    unsetenv("CTOAD_PLAYER_NAME");
    assert(!strcmp(name_now(""), "Link"));
    // the setting, as typed
    assert(!strcmp(name_now("Player One"), "Player One"));
    // exactly 32 bytes: kept whole
    assert(!strcmp(name_now("0123456789abcdef0123456789abcdef"), "0123456789abcdef0123456789abcdef"));
    // 33 bytes: cut to 32
    assert(!strcmp(name_now("0123456789abcdef0123456789abcdefZ"), "0123456789abcdef0123456789abcdef"));
    // past 32 bytes: the setting's own buffer keeps 32, never a half of a character
    snprintf(g_settings.player_name, sizeof g_settings.player_name, "%s",
             "ABCDEFGHIJKLMNOPQRSTUVWX\xc3\x81\xc3\x81\xc3\x81\xc3\x81");  // 24 + 8 = 32 exactly
    assert(strlen(g_settings.player_name) == 32 && !memcmp(g_settings.player_name + 30, "\xc3\x81", 2));
    // a 32-byte name whose last character is 4 bytes: kept whole
    assert(!strcmp(name_now("ABCDEFGHIJKLMNOPQRSTUVWXYZ\xc3\x81\xf0\x9f\x98\x80"),
                   "ABCDEFGHIJKLMNOPQRSTUVWXYZ\xc3\x81\xf0\x9f\x98\x80"));
    // a 36-byte one (30 ASCII + U+00C1 + U+1F600), kept to 32 by the setting's buffer: 30 + 2, the emoji out whole
    assert(!strcmp(name_now("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123\xc3\x81\xf0\x9f\x98\x80"),
                   "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123\xc3\x81"));
    // a 34-byte one (32 ASCII + U+00C1): the setting keeps the 32 ASCII alone, the character out whole
    assert(!strcmp(name_now("ABCDEFGHIJKLMNOPQRSTUVWXYZ012345\xc3\x81"), "ABCDEFGHIJKLMNOPQRSTUVWXYZ012345"));
    // the variable first, for one run, when it isn't empty
    setenv("CTOAD_PLAYER_NAME", "From Env", 1);
    assert(!strcmp(name_now("From Setting"), "From Env"));
    // the variable's too: 32 bytes at most, never splitting a UTF-8 character (the cut used to leave a lone \xc3):
    // 31 ASCII + U+00C1 (33): the character is left out whole, 31 bytes
    setenv("CTOAD_PLAYER_NAME", "ABCDEFGHIJKLMNOPQRSTUVWXYZ01234\xc3\x81", 1);  // 31 + 2 = 33
    {   // (the first 31 bytes, and not the lone lead byte a straight 32-byte cut left)
        char got[64];
        snprintf(got, sizeof got, "%s", name_now(""));
        size_t n = strlen(got);
        assert(!strncmp(got, "ABCDEFGHIJKLMNOPQRSTUVWXYZ01234", 31));
        assert(n <= 32 && (unsigned char)got[n - 1] != 0xc3);
    }
    // 30 ASCII + U+00C1 + U+1F600 (36): the emoji doesn't fit (30 + 2 = 32 is whole), so 32
    setenv("CTOAD_PLAYER_NAME", "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123\xc3\x81\xf0\x9f\x98\x80", 1);
    assert(!strcmp(name_now(""), "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123\xc3\x81"));
    // 29 ASCII + U+1F600 (33): the emoji is left out whole, 29 bytes
    setenv("CTOAD_PLAYER_NAME", "ABCDEFGHIJKLMNOPQRSTUVWXYZ012\xf0\x9f\x98\x80", 1);
    assert(!strcmp(name_now(""), "ABCDEFGHIJKLMNOPQRSTUVWXYZ012"));
    // 28 ASCII + U+1F600 (32): whole
    setenv("CTOAD_PLAYER_NAME", "ABCDEFGHIJKLMNOPQRSTUVWXYZ01\xf0\x9f\x98\x80", 1);
    assert(!strcmp(name_now(""), "ABCDEFGHIJKLMNOPQRSTUVWXYZ01\xf0\x9f\x98\x80"));
    // three ASCII + 31 U+00C1 (65): 3 + 14 x 2 = 31 (the 15th ends at 33)
    setenv("CTOAD_PLAYER_NAME", "ABC\xc3\x81\xc3\x81\xc3\x81\xc3\x81\xc3\x81\xc3\x81\xc3\x81\xc3\x81\xc3\x81\xc3\x81\xc3\x81"
                                  "\xc3\x81\xc3\x81\xc3\x81\xc3\x81\xc3\x81\xc3\x81\xc3\x81\xc3\x81\xc3\x81\xc3\x81\xc3\x81"
                                  "\xc3\x81\xc3\x81\xc3\x81\xc3\x81\xc3\x81\xc3\x81\xc3\x81\xc3\x81\xc3\x81", 1);
    {   // (3 ASCII + 14 x 2 bytes: the 15th character would end at 33, so nothing of it)
        char got[64];
        snprintf(got, sizeof got, "%s", name_now(""));
        size_t gl = strlen(got);
        assert(gl == 31 && !strncmp(got, "ABC", 3));
        for (size_t q = 3; q < gl; q += 2) assert((unsigned char)got[q] == 0xc3 && (unsigned char)got[q + 1] == 0x81);
    }
    // longer than 32 bytes: 32
    setenv("CTOAD_PLAYER_NAME", "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789xyz", 1);
    assert(!strcmp(name_now(""), "ABCDEFGHIJKLMNOPQRSTUVWXYZ012345"));
    // an empty variable: the setting's
    setenv("CTOAD_PLAYER_NAME", "", 1);
    assert(!strcmp(name_now("From Setting"), "From Setting"));
    // no variable, empty setting: Link
    unsetenv("CTOAD_PLAYER_NAME");
    assert(!strcmp(name_now(""), "Link"));
    // vanilla: the console has no network (the name says nothing of it)
    assert(!settings_online());
}

static void restore(void) {
    char line[256], backup[1200];
    ini("player_name = Kept Name\ngpu = auto\n");
    start();
    assert(!strcmp(g_settings.player_name, "Kept Name"));
    assert(settings_restore_switch(backup, sizeof backup));
    assert(!strcmp(g_settings.player_name, "Kept Name"));  // (the player's own, as the graphics card: kept)
    // and the file it wrote keeps it
    settings_save();
    saved_name(line, sizeof line);
    assert(!strcmp(line, "player_name = Kept Name\n"));
    start();
    assert(!strcmp(g_settings.player_name, "Kept Name"));
    unlink(backup);
}

int main(void) {
    snprintf(g_dir, sizeof g_dir, "/tmp/sopr-settings-name-XXXXXX");
    assert(mkdtemp(g_dir));
    snprintf(g_file, sizeof g_file, "%s/settings.ini", g_dir);
    setenv("CTOAD_SETTINGS", g_file, 1);
    unsetenv("CTOAD_PLAYER_NAME");
    unsetenv("CTOAD_ONLINE");
    g_first = g_settings;
    round_trip();
    names();
    restore();
    unlink(g_file);
    rmdir(g_dir);
    puts("settings player name: ok");
    return 0;
}
