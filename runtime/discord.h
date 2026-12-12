// Discord Rich Presence (runtime/discord.c): "Playing CaptainRecomp" on the player's profile.
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
// Starts the presence thread (once; a no-op with CTOAD_DISCORD=0). It never blocks the caller.
void discord_start(void);
#ifdef __cplusplus
}
#endif
