// Real settings parser/serializer fixture. No game files or controller required.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "settings.h"
#include "input_bind.h"

uint64_t plat_total_ram(void) { return 16ull << 30; }
bool bind_settings_load(const char *key, const char *value) { (void)key; (void)value; return false; }
void bind_settings_save(FILE *f) { (void)f; }
int16_t g_bind_key[BIND_KEY_COUNT];

int main(int argc, char **argv) {
    if (argc != 2) return 2;
#ifdef _WIN32
    _putenv_s("CTOAD_SETTINGS", argv[1]);
#else
    setenv("CTOAD_SETTINGS", argv[1], 1);
#endif
    settings_load();
    printf("{\"mouse\":[%d,%d,%d,%d],\"motion\":%d}\n",
        g_settings.mouse_sensitivity, g_settings.mouse_sensitivity_y,
        g_settings.mouse_invert_x, g_settings.mouse_invert_y, g_settings.motion);
    settings_save();
    return 0;
}
