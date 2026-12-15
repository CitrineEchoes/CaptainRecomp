// Maxwell (GM20B) shader translation to Metal Shading Language (macOS) or Vulkan GLSL (Windows; compiled to
// SPIR-V at runtime with shaderc). ShaderKey.glsl selects the dialect; the MSL output does not depend on it.
//
// GLSL contract (what the Vulkan renderer binds):
//  - `#version 460`, entry point `main`. Descriptor set: vertex 0, fragment 1, compute 0.
//  - hardware cbuf k -> binding k: `layout(std140, set=S, binding=k) uniform CB<k> { uvec4 cb<k>[N]; };`
//    (anonymous block). N = max(cbuf_size[k] / 16, highest constant-index vec4 + 1), and at least 4096 when
//    cbuf_dynamic has bit k (the renderer binds up to 64 KB). Register-indexed reads are clamped to N - 1.
//  - global memory (LDG/STG) -> binding GMEM_BUFFER_INDEX (17):
//    `layout(std430, set=S, binding=17) [readonly] buffer GMem { uint w[]; } gmem_;`, 32-bit words relative to
//    maxwell_gmem_base. `readonly` unless the shader stores (needs vertexPipeline/fragmentStoresAndAtomics then);
//    byte / short stores are atomicAnd + atomicOr on the containing word.
//  - rscale table -> binding 18: `uniform RScale { vec4 rscale[65]; };` (std140, the MSL buffer 18 contents).
//  - per-draw tint -> binding 19: `uniform Tint { vec4 ltint[2]; };` (fragment, when uses_tint).
//  - texture slot i (ShaderInfo.tex[i]) -> binding 32 + i, a combined image sampler: sampler1D/2D/3D/Cube/
//    1DArray/2DArray/CubeArray, or its *Shadow variant when tex[i].shadow.
//  - vertex inputs `layout(location=i) in vec4 a<i>;` whatever the format (key->attr_kind is MSL only): integer
//    formats are bound as float formats keeping the value (8/16-bit (U/S)SCALED, 32-bit SFLOAT: the raw bits), and
//    the push constant block `uvec4 akind` (vertex stage, offset 0, 16 bytes) holds 4 bits per attribute i (word i/8,
//    bits (i%8)*4): 0 the raw bits (float formats, 32-bit integers), 1 / 2 a signed / unsigned integer converted back
//    from the SCALED float, 3 / 4 a 32-bit unsigned / signed integer the shader converts to float; varyings: location i =
//    generic attribute i, `vec4 v<i>` (fragment side flat / noperspective as in MSL); `invariant gl_Position`;
//    gl_PointSize when writes_point_size. Fragment outputs `layout(location=rt) out vec4|ivec4|uvec4 c<rt>;`,
//    gl_FragDepth when writes_depth.
//  - clip space exactly as the MSL output (key->flip_y / depth_minus_one epilogue unchanged): the renderer uses
//    a negative-height viewport so Vulkan matches Metal's y-up NDC, clip z in [0, 1].
//  - compute: `layout(local_size_x_id = 0, local_size_y_id = 1, local_size_z_id = 2) in;` (spec constants 0..2).
//  - extensions: GL_EXT_shader_explicit_arithmetic_types_int64 (64-bit carry / address math -> shaderInt64),
//    GL_KHR_shader_subgroup_basic/_shuffle/_shuffle_relative (SHFL, FSWZADD lane: fragment/compute subgroup
//    support), GL_EXT_texture_shadow_lod (explicit-LOD array / cube shadow lookups).
//  - not in GLSL: the maxwell_dbg_vs position dump (buffer 29) is MSL only.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { STAGE_VERTEX = 0, STAGE_FRAGMENT = 1, STAGE_GEOMETRY = 2, STAGE_TESS_CTRL = 3, STAGE_TESS_EVAL = 4,
       STAGE_COMPUTE = 5 };

enum { TEXTYPE_1D, TEXTYPE_2D, TEXTYPE_3D, TEXTYPE_CUBE, TEXTYPE_2D_ARRAY, TEXTYPE_CUBE_ARRAY, TEXTYPE_1D_ARRAY,
       TEXTYPE_BUFFER, TEXTYPE_2D_MS };

typedef struct {
    uint8_t attr_kind[32];  // vertex inputs: 0 float, 1 signed int, 2 unsigned int
    uint8_t rt_kind[8];     // fragment outputs: 0 float, 1 signed int, 2 unsigned int, 3 float dithered for 8-bit sRGB
    bool depth_minus_one;   // NVN depth mode [-1,1]: remap clip z
    bool flip_y;            // lower-left window origin
    bool flip_x;            // mirror the image left to right (mirror mode's scene composite). (In the padding
                            // after flip_y: keys without it hash as before - shader caches stay valid.)
    uint32_t vs_out_mask;   // fragment: varyings the vertex shader provides
    uint8_t glsl;           // emit Vulkan GLSL (see the contract above) instead of MSL
    uint8_t split_compute_x;  // one 1536-thread guest group mapped to three 512-thread Vulkan groups
    uint8_t hud_filter;     // (fragment, GLSL) a layout's draw with HUD quality High: its enlarged 2D textures read
                            // through hudSample (translate.c). In the padding: keys without it hash as before.
    uint8_t glow_comp;      // (fragment, GLSL) the game's HDR composite (exec.c draw_: scene + glow into the picture
                            // and its luma): its 2D textures read through bloomUp, which the draw's rscale steers per
                            // texture (translate.c). In the padding, as hud_filter.
    uint8_t glow_chain;     // (fragment, GLSL) a draw into one of the glow chain's targets drawn larger than the game's
                            // (#102): its 2D textures read through glowTap - the area of one game texel - so the
                            // game's blur keeps its shape at the larger size (translate.c). In the padding, as above.
    uint8_t soft_shadow;    // (fragment, GLSL) Shadow edges Soft: each 2D (array) shadow-map compare averaged over a
                            // small disc (translate.c softShadow). In the padding, as above.
    uint8_t alpha_func;     // (fragment, GLSL) NVN's alpha test (nvnColorStateSetAlphaTest, 1 NEVER .. 7 GEQUAL; 0 and
                            // 8 ALWAYS = none): colour target 0's alpha against the draw's alpha reference (the Tint
                            // uniform's ltint[2].x), a failing fragment discarded. A layout's alpha compare (the title's
                            // dot wipe) uses it. In the padding, as above.
    uint8_t shadow_sharp;   // (fragment, GLSL; Captain Toad) Shadow quality High / Ultra: the light pass without its
                            // normal offset (the shadow map drawn with a depth bias instead: exec.c) and each
                            // shadow-map compare a disc (translate.c cbuf_ref, sharpShadow). In the padding, as above.
    uint8_t wipe_mask;      // (fragment, GLSL; with alpha_func) the title's dot wipe in a picture of another shape: its
                            // 2D textures' alpha read where the Tint uniform's ltint[3..4] say (translate.c wipeSample;
                            // exec.c title_pic). In the padding, as above.
} ShaderKey;

typedef struct {
    uint32_t handle_offset;  // byte offset of the texture handle in the bound texture cbuf
    uint8_t type;            // TEXTYPE_*
    bool shadow, is_array, is_image, bindless;
    uint32_t bindless_cbuf, bindless_offset;
} ShaderTexture;

enum { SHADER_IMAGE_READ, SHADER_IMAGE_WRITE, SHADER_IMAGE_ATOMIC };
typedef struct {
    uint8_t slot, type;
    uint8_t access;
} ShaderImage;

#define SHADER_IMAGE_BINDING 64
#define SHADER_IMAGE_LIMIT 16

typedef struct {
    int stage;
    char *msl;              // complete MSL or GLSL source (MSL entry "main0", GLSL "main"); NULL on failure
    uint32_t cbuf_mask;     // hardware constant buffers read
    uint32_t cbuf_size[18];
    uint32_t cbuf_dynamic;  // cbufs indexed with a register: bind the whole buffer
    int ntex;
    ShaderTexture tex[64];
    int nimages;
    ShaderImage images[SHADER_IMAGE_LIMIT];
    uint32_t attr_mask;     // vertex: input attributes; fragment: input varyings
    uint32_t out_mask;      // vertex: output varyings; fragment: render targets written
    bool writes_depth, uses_discard, writes_point_size;
    bool uses_gmem;         // global memory access: bind the guest heap at GMEM_BUFFER_INDEX
    bool uses_gmem_map;     // (GLSL compute only) gmem loads look their address up in GMap (uniform, binding
                            // GMAP_BUFFER_INDEX) and read GFast (storage, GFAST_BUFFER_INDEX) - a device-local copy of the
                            // dispatch's storage buffers - when found, stores too (copied back after the dispatch).
                            // runtime/nvn/vulkan/exec.c
    bool uses_gmem_store;   // writes global memory (STG)
    bool uses_tint;        // fragment: reads the per-draw tint (buffer 19, float4[2]) applied to color target 0
    bool uses_rscale;       // reads the resolution-scale table (fragment/compute buffer 18): float4 [0] = render
                            // target scale, [1 + i] = allocation scale of texture i
    bool brx_table;         // (GLSL) a bounded BRX through its table (translate.c brx_table): exec.c logs its first draw
    uint32_t local_mem;     // bytes of local memory
    uint32_t num_insts;
    char error[256];        // set when translation fails
} ShaderInfo;

// Global memory (LDG/STG) is addressed through one buffer that wraps the guest heap.
#define GMEM_BUFFER_INDEX 17
// (GLSL compute, Vulkan) the fast copy of a dispatch's storage buffers: its address table and its data
#define GMAP_BUFFER_INDEX 20
#define GFAST_BUFFER_INDEX 21
// (GLSL fragment, Vulkan) the HDR composite's settings: translate.c comp_main, exec.c comp_hdr_params
#define HDRC_BUFFER_INDEX 22
#define GMAP_MAX 16  // ranges in the table (GMap { uvec4 gmap[GMAP_MAX + 1]; }: [i] = addr lo, addr hi, size, word offset;
                     // [GMAP_MAX].x = count)
extern uint64_t maxwell_gmem_base, maxwell_gmem_size;
// Debug: when translating the shader whose code starts at maxwell_dbg_code, output register
// maxwell_dbg_reg as captured after the instruction at maxwell_dbg_pc (greyscale, all targets).
extern const uint8_t *maxwell_dbg_code;
extern uint32_t maxwell_dbg_pc;
extern int maxwell_dbg_reg;
// Debug: the vertex shader at maxwell_dbg_vs writes each vertex's position to buffer 18 (slot iid*8+vid).
extern const uint8_t *maxwell_dbg_vs;
#define DBG_VS_BUFFER_INDEX 29

// code: shader binary (with the 0x50-byte SPH header for graphics stages)
ShaderInfo *maxwell_translate(const uint8_t *code, size_t max_size, int stage, const ShaderKey *key);
void maxwell_free(ShaderInfo *s);
size_t maxwell_code_extent(const uint8_t *blob, size_t max_size, int stage);  // the bytes a translation reads
uint64_t maxwell_translator_stamp(void);  // differs between builds of the translator
extern bool maxwell_switch_break;  // (translate.c: set by the Vulkan device, before any translation)
extern bool maxwell_brx_table;  // (translate.c brx_table: on unless CTOAD_BRX_TABLE=0, before any translation)
void maxwell_consts(const uint8_t *p, size_t n);  // this thread's next translations: the program's compiler constants (c1)
// Disassemble for debugging (writes text to f).
void maxwell_disassemble(const uint8_t *code, size_t max_size, int stage, void *file);
