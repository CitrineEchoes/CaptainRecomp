// Button prompts for the controller in use (runtime/nvn/kbprompts.c): the game's button icons (its text font's glyph
// sheet, and the button pictures of its layouts) show the Xbox / PlayStation controller's buttons or key caps with the
// keys bound in the Controls tab. The Vulkan texture upload (vulkan/textures.c) asks for them.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Icons other than the game's have been wanted at all this run (the keyboard / mouse used, or the setting): until then nothing
// here runs - no texture is looked at or uploaded again - so a controller player's game is as it was without them
bool kbprompts_active(void);
// A texture of w x h texels in 4x4 blocks of bpb bytes, of so many layers, could hold button icons (its shape)
bool kbprompts_candidate(uint32_t w, uint32_t h, uint32_t bw, uint32_t bh, uint32_t bpb, uint32_t layers);
// Which icons such a texture's level 0, deswizzled to rows of blocks (wb x hb), holds (compared with the game's files):
// 0 none, else what kbprompts_apply takes. Its layers one after another (the Japanese font's two sheets)
int kbprompts_identify(const uint8_t *blocks, uint32_t wb, uint32_t hb, uint32_t bpb, uint32_t layers);
// The icons shown now, as a PROMPTS_* value (settings.h; the menu's Auto)
int kbprompts_resolved(void);
// What the icons show now: changes when the player switches between keyboard and controller or rebinds a key
// (an identified texture is uploaded again then)
uint32_t kbprompts_generation(void);
// A texture's (which: kbprompts_identify's): the guide balloons' follow their own player
uint32_t kbprompts_generation_for(int which);
// Level lv, layer `layer` of texture `which` (kbprompts_identify), deswizzled to rows of blocks (wb x hb): the icons due drawn in
void kbprompts_apply(int which, uint32_t lv, uint32_t layer, uint8_t *blocks, uint32_t wb, uint32_t hb);
// How many times larger than the game's texture `which`'s picture is drawn in a window window_h pixels tall (1: its own
// size, by kbprompts_apply): the tutorials' pictures of the controller. Then kbprompts_draw_scaled draws its level 0,
// from the game's (blocks, wb x hb), into out (wb * f x hb * f blocks); false: not drawn
uint32_t kbprompts_scale(int which, uint32_t window_h);
bool kbprompts_draw_scaled(int which, const uint8_t *blocks, uint32_t wb, uint32_t hb, uint32_t f, uint8_t *out);
// The input device the player used last (runtime/hle/input.c): true keyboard / mouse, false controller
void kbprompts_note_device(bool keyboard);
// The touch screen used (runtime/hle/input.c: SDL's mouse made from a touch); then true while player 1's tutorials and
// icons are a controller's with the touch's finger (hle/ct_texts.c)
void kbprompts_note_touch(void);
bool kbprompts_touch(void);
bool kbprompts_touch_p1(void);  // (player 1's, whoever the tutorial's turn is: hle/captain_toad.c)

#ifdef __cplusplus
}
#endif
