// The game's add-on content (the DLC "Special Episode"): the player's own copy, as an extracted folder, made into the
// one file the game reads (services/fs.c): <data root>/dlc/1.bin. It is only data - the code for it is in the game
// itself - so it can be added at any time, with a restart and nothing recompiled (runtime/dlc.c).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define DLC_FILE "dlc/1.bin"  // (in the data root, the working directory)

bool dlc_is_folder(const char *dir);                  // this very folder (or its romfs) is the DLC
bool dlc_find(const char *dir, char *out, size_t n);  // the DLC's folder: dir, or a few levels below it
bool dlc_installed(void);
// the DLC's folder (from dlc_find) into DLC_FILE; a file that was there stays if it fails
bool dlc_install(const char *dir, void (*progress)(uint64_t done, uint64_t total), char *why, size_t why_size);

// the menu's "Add": dlc_find and dlc_install on their own thread
enum { DLC_NONE, DLC_BUSY, DLC_BAD, DLC_FAILED, DLC_RESTART, DLC_ON };  // (BAD: not the DLC; RESTART: there from the next start)
void dlc_add(const char *dir);
int dlc_state(float *frac);
void dlc_restart(void);    // the game closed and started again
#ifdef __cplusplus
}
#endif
