// GLSL -> SPIR-V (shaderc), descriptor layouts from the SPIR-V itself, translated NVN programs, built-in shaders.
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <pthread.h>
#include <shaderc/shaderc.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "shaders.h"

void vk_shaders_init(void) {  // (compilers are per thread: check shaderc works at all)
    shaderc_compiler_t c = shaderc_compiler_initialize();
    if (!c) FATAL("shaderc_compiler_initialize failed\n");
    shaderc_compiler_release(c);
}

static shaderc_shader_kind kind_of(int stage) {
    return stage == STAGE_VERTEX ? shaderc_vertex_shader : stage == STAGE_FRAGMENT ? shaderc_fragment_shader : shaderc_compute_shader;
}

// SPIR-V disk cache: one file, cache/shaders.pack, so a known shader costs a read instead of a GLSL compile (the
// driver's pipeline cache only covers the step after this one). The design is Odyssey Recomp's (0.2.6,
// github.com/rwwo8/OdysseyRecomp, MIT): records {"SPK1", words, key, packed size, check} each followed by the module
// packed with zstd, appended with one write, so the preparation's processes and the game add to it at the same time; an
// index in memory (key -> where) built by reading the record headers once, and again from where it stopped when a key
// isn't in it (another process may have added it). A record that doesn't check out (a crash mid-write) ends the file's
// usable part. zstd level 9: 4.3x on our modules (level 3: 3.9x, 19: 5.5x but 18 ms a module; decoding ~0.3 ms at
// any level). Windows opens it with append-only access (the C runtime's O_APPEND seeks then writes: two processes
// could overwrite each other). Before: one file per module in cache/spirv (17,000+ files, 919 MB after a few tours) -
// still read when a key isn't in the pack, and moved into it in the background at the game's start
// (vk_shader_cache_migrate), so a player's cache stays valid.
// The key: the stage + GLSL source's hash.
uint64_t vk_spirv_source_key(const char *src, int stage) {
    uint64_t h = (0xcbf29ce484222325ull ^ (uint64_t)stage) + 3;  // + version of the post-processing (no_contraction)
    for (const char *p = src; *p; p++) { h ^= (uint8_t)*p; h *= 0x100000001B3ull; }
    return h;
}

#include <zstd.h>
#include <SDL3/SDL_thread.h>
#include <SDL3/SDL_timer.h>
#ifdef _WIN32
#include <windows.h>
#endif
#define PACK_PATH "cache/shaders.pack"
#define PACK_LEVEL 9
typedef struct { uint32_t magic, words; uint64_t key; uint32_t packed, check; } PackRec;  // 24 bytes
typedef struct { uint64_t key, off; uint32_t packed, words; } PackEnt;
static pthread_mutex_t pk_lock = PTHREAD_MUTEX_INITIALIZER;
static PackEnt *pk_tab;      // (open addressing, key | 1)
static uint32_t pk_cap, pk_n;
static uint64_t pk_scanned;  // (bytes of the file read into the index)
#ifdef _WIN32
static HANDLE pk_out = INVALID_HANDLE_VALUE;
#else
static int pk_out = -1;
#endif

static uint32_t pk_check(const void *d, size_t n) {
    const uint8_t *b = d;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i += 61) h = (h ^ b[i]) * 16777619u;  // (a sample: enough to tell a torn write)
    return h ^ (uint32_t)n;
}

static void pk_put(uint64_t key, uint64_t off, uint32_t packed, uint32_t words) {  // (pk_lock)
    if ((pk_n + 1) * 2 > pk_cap) {
        uint32_t nc = pk_cap ? pk_cap * 2 : 1 << 15;
        PackEnt *t = calloc(nc, sizeof *t);
        if (!t) return;
        for (uint32_t i = 0; i < pk_cap; i++)
            if (pk_tab[i].key) {
                uint32_t j = (uint32_t)(pk_tab[i].key * 0x9E3779B97F4A7C15ull >> 40) & (nc - 1);
                while (t[j].key) j = (j + 1) & (nc - 1);
                t[j] = pk_tab[i];
            }
        free(pk_tab);
        pk_tab = t, pk_cap = nc;
    }
    key |= 1;
    uint32_t j = (uint32_t)(key * 0x9E3779B97F4A7C15ull >> 40) & (pk_cap - 1);
    while (pk_tab[j].key && pk_tab[j].key != key) j = (j + 1) & (pk_cap - 1);
    if (!pk_tab[j].key) pk_n++;
    pk_tab[j] = (PackEnt){key, off, packed, words};
}

static PackEnt *pk_find(uint64_t key) {  // (pk_lock)
    if (!pk_cap) return NULL;
    key |= 1;
    uint32_t j = (uint32_t)(key * 0x9E3779B97F4A7C15ull >> 40) & (pk_cap - 1);
    while (pk_tab[j].key) { if (pk_tab[j].key == key) return &pk_tab[j]; j = (j + 1) & (pk_cap - 1); }
    return NULL;
}

static void pk_scan(void) {  // (pk_lock) records added since the last look (whole ones only: a write in progress waits)
    FILE *f = fopen(PACK_PATH, "rb");
    if (!f) return;
    fseeko(f, 0, SEEK_END);
    uint64_t size = (uint64_t)ftello(f), off = pk_scanned;
    PackRec r;
    while (off + sizeof r <= size && fseeko(f, (off_t)off, SEEK_SET) == 0 && fread(&r, sizeof r, 1, f) == 1 &&
           r.magic == 0x314B5053 /* SPK1 */ && r.packed && r.words && off + sizeof r + r.packed <= size) {
        pk_put(r.key, off + sizeof r, r.packed, r.words);
        off += sizeof r + r.packed;
    }
    pk_scanned = off;
    fclose(f);
}

static PackEnt pk_lookup(uint64_t h) {
    pthread_mutex_lock(&pk_lock);
    PackEnt *e = pk_find(h);
    if (!e) { pk_scan(); e = pk_find(h); }
    PackEnt ent = e ? *e : (PackEnt){0};
    pthread_mutex_unlock(&pk_lock);
    return ent;
}

// Whether words are a whole SPIR-V module: its header, then instructions whose word counts add up to exactly the end.
// (A damaged record - a crash or power loss while the pack was written - can decompress "fine" into other words: zstd
// frames written before 2026-11-27 carry no checksum. Handed to the driver, those crashed it: NVIDIA at the game's
// start, the handheld PC's driver on a pipeline, #180. Refused here, the shader is made again: exec.c prog_modules.)
static bool spirv_whole(const uint32_t *w, size_t n) {
    if (n < 5 || w[0] != 0x07230203 || !w[3]) return false;
    size_t i = 5;
    while (i < n) {
        uint32_t wc = w[i] >> 16;
        if (!wc || wc > n - i) return false;
        i += wc;
    }
    return i == n;
}

static uint32_t *pack_load(uint64_t h, size_t *nwords) {
    PackEnt ent = pk_lookup(h);
    if (!ent.key) return NULL;
    void *z = malloc(ent.packed);
    uint32_t *d = malloc((size_t)ent.words * 4);
    FILE *f = fopen(PACK_PATH, "rb");
    PackRec r;
    bool ok = f && z && d && fseeko(f, (off_t)(ent.off - sizeof r), SEEK_SET) == 0 && fread(&r, sizeof r, 1, f) == 1 &&
              fread(z, 1, ent.packed, f) == ent.packed && r.check == pk_check(z, ent.packed);
    if (f) fclose(f);
    if (ok) {
        size_t got = ZSTD_decompress(d, (size_t)ent.words * 4, z, ent.packed);  // (checks the frame's checksum when it has one)
        ok = !ZSTD_isError(got) && got == (size_t)ent.words * 4 && spirv_whole(d, ent.words);
    }
    if (!ok) {
        static int n;
        if (n++ < 10) LOG("[shader] SPIR-V %016llx in %s is damaged: not used\n", (unsigned long long)h, PACK_PATH);
        // (a damaged record: others may be damaged in ways no check here sees - the next start sets the pack aside and
        // the shaders are prepared again: device.c vk_cache_crash_guard)
        static _Atomic bool marked;
        if (!atomic_exchange(&marked, true)) {
            FILE *m = fopen(PACK_PATH ".damaged", "w");
            if (m) { fputs("set aside at the next start\n", m); fclose(m); }
        }
    }
    free(z);
    if (!ok) { free(d); return NULL; }
    *nwords = ent.words;
    return d;
}

static uint32_t *legacy_load(uint64_t h, size_t *nwords) {  // (cache/spirv: one file per module, before the pack)
    char path[64];
    snprintf(path, sizeof path, "cache/spirv/%016llx.spv", (unsigned long long)h);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint32_t *d = n > 20 && n % 4 == 0 ? malloc((size_t)n) : NULL;
    if (d && fread(d, 1, (size_t)n, f) != (size_t)n) { free(d); d = NULL; }
    fclose(f);
    if (d && !spirv_whole(d, (size_t)n / 4)) { free(d); d = NULL; }
    if (d) *nwords = (size_t)n / 4;
    return d;
}

static uint32_t *cache_load(uint64_t h, size_t *nwords) {
    uint32_t *d = pack_load(h, nwords);
    if (!d) d = legacy_load(h, nwords);
    if (!d) d = pack_load(h, nwords);  // (moved into the pack meanwhile: vk_shader_cache_migrate stores, then deletes)
    return d;
}

bool vk_spirv_cache_available(void) {
    struct stat st;
    if (stat(PACK_PATH, &st) == 0 && st.st_size > (long long)sizeof(PackRec)) return true;
    DIR *dir = opendir("cache/spirv");
    if (!dir) return false;
    bool found = false;
    for (int i = 0; i < 64 && !found; i++) {
        const struct dirent *entry = readdir(dir);
        if (!entry) break;
        found = strlen(entry->d_name) == 20 && !strcmp(entry->d_name + 16, ".spv");
    }
    closedir(dir);
    return found;
}

_Atomic bool vk_spirv_cache_failed;  // a SPIR-V couldn't be written: what is stored can't be counted on (exec.c modules)
static void cache_store_at(uint64_t h, const uint32_t *spv, size_t nwords, int level) {
    size_t cap = ZSTD_compressBound(nwords * 4) + 16;  // (+ the frame checksum)
    uint8_t *buf = malloc(sizeof(PackRec) + cap);
    if (!buf) { vk_spirv_cache_failed = true; return; }
    // (with the frame's checksum: a damaged record is then refused by ZSTD_decompress itself)
    ZSTD_CCtx *cc = ZSTD_createCCtx();
    size_t packed = cc && !ZSTD_isError(ZSTD_CCtx_setParameter(cc, ZSTD_c_compressionLevel, level)) &&
                    !ZSTD_isError(ZSTD_CCtx_setParameter(cc, ZSTD_c_checksumFlag, 1))
                    ? ZSTD_compress2(cc, buf + sizeof(PackRec), cap, spv, nwords * 4) : (size_t)-1;
    ZSTD_freeCCtx(cc);
    if (ZSTD_isError(packed)) { free(buf); vk_spirv_cache_failed = true; return; }
    PackRec r = {0x314B5053, (uint32_t)nwords, h, (uint32_t)packed, 0};
    r.check = pk_check(buf + sizeof(PackRec), packed);
    memcpy(buf, &r, sizeof r);
    size_t total = sizeof(PackRec) + packed;
    bool ok = false;
    pthread_mutex_lock(&pk_lock);
#ifdef _WIN32
    if (pk_out == INVALID_HANDLE_VALUE) {
        CreateDirectoryA("cache", NULL);
        // FILE_APPEND_DATA without FILE_WRITE_DATA: every write goes to the end, atomically between processes
        pk_out = CreateFileA(PACK_PATH, FILE_APPEND_DATA | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    }
    DWORD wrote = 0;
    if (pk_out != INVALID_HANDLE_VALUE) ok = WriteFile(pk_out, buf, (DWORD)total, &wrote, NULL) && wrote == total;
#else
    if (pk_out < 0) { mkdir("cache", 0755); pk_out = open(PACK_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644); }
    if (pk_out >= 0) ok = write(pk_out, buf, total) == (ssize_t)total;
#endif
    pthread_mutex_unlock(&pk_lock);
    free(buf);  // (the index learns it at its next scan: its offset is the file's)
    if (!ok) vk_spirv_cache_failed = true;
}
static void cache_store(uint64_t h, const uint32_t *spv, size_t nwords) { cache_store_at(h, spv, nwords, PACK_LEVEL); }

// (game process, once, in the background) the modules of cache/spirv moved into the pack, the folder removed: a cache
// from before the pack stays valid and shrinks ~4x. A module is in the pack before its file goes (cache_load).
// (low priority, a pause between files and zstd level 3 - 3.9x instead of 4.3x for a third of the CPU time: on a handheld
// PC the move at full speed beside the game cost frames of 26-51 ms)
static void *migrate_thread(void *a) {
    (void)a;
    SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_LOW);
    DIR *dir = opendir("cache/spirv");
    if (!dir) return NULL;
    unsigned moved = 0;
    uint64_t t0 = plat_now_ns();
    const struct dirent *e;
    while ((e = readdir(dir))) {
        if (strlen(e->d_name) != 20 || strcmp(e->d_name + 16, ".spv")) continue;
        unsigned long long key = strtoull(e->d_name, NULL, 16);
        char path[64];
        snprintf(path, sizeof path, "cache/spirv/%s", e->d_name);
        if (!pk_lookup(key).key) {
            size_t n;
            uint32_t *d = legacy_load(key, &n);
            if (!d) continue;
            cache_store_at(key, d, n, 3);
            free(d);
            SDL_Delay(2);
            if (vk_spirv_cache_failed || !pk_lookup(key).key) break;  // (couldn't write: the files stay)
            moved++;
        }
        remove(path);
    }
    closedir(dir);
    rmdir("cache/spirv");
    LOG("[shader] %u SPIR-V modules moved into %s in %.1f s\n", moved, PACK_PATH, (plat_now_ns() - t0) / 1e9);
    return NULL;
}
void vk_shader_cache_migrate(void) {
    static bool started;
    struct stat st;
    if (started || stat("cache/spirv", &st) != 0 || getenv("CTOAD_NO_PACK_MIGRATE")) return;
    started = true;
    pthread_t t;
    if (pthread_create(&t, NULL, migrate_thread, NULL) == 0) pthread_detach(t);
}

// Vertex shaders: every float add/sub/mul/div/fma gets NoContraction, so no compiler fuses or splits them. Depth
// pre-pass and colour pass are different shaders computing the same position, and the colour pass tests EQUAL:
// any difference in fusing leaves holes (foliage flickered black). GLSL's `precise gl_Position` only covers what
// glslang traces back from the position, which the translated register code defeats.
static bool float_arith(const uint32_t *w, uint32_t wc, uint32_t op) {
    switch (op) {
    case 127: case 129: case 131: case 133: case 136:  // FNegate FAdd FSub FMul FDiv
    case 142: case 143: case 144: case 145: case 146: case 148:  // vector/matrix products, Dot
        return true;
    case 12: return wc >= 5 && w[4] == 50;  // ExtInst GLSL.std.450 Fma
    default: return false;
    }
}

static uint32_t *no_contraction(uint32_t *spv, size_t *nwords) {
    enum { OP_DECORATE = 71, DEC_NO_CONTRACTION = 42 };
    size_t n = *nwords, insert = 0, count = 0;
    uint32_t bound = spv[3];
    uint8_t *done = calloc(bound, 1);  // already decorated (glslang does it for what it traces from precise)
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (!wc) break;
        if (!insert && op >= 19 && op <= 39) insert = i;  // first type declaration: end of the annotations
        if (op == OP_DECORATE && wc >= 3 && spv[i + 2] == DEC_NO_CONTRACTION && spv[i + 1] < bound) done[spv[i + 1]] = 1;
        i += wc;
    }
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (!wc) break;
        if (float_arith(spv + i, wc, op) && spv[i + 2] < bound && !done[spv[i + 2]]) count++;
        i += wc;
    }
    if (!insert || !count) { free(done); return spv; }
    uint32_t *out = malloc((n + count * 3) * 4);
    memcpy(out, spv, insert * 4);
    size_t o = insert;
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (!wc) break;
        if (float_arith(spv + i, wc, op) && spv[i + 2] < bound && !done[spv[i + 2]]) {
            done[spv[i + 2]] = 1;
            out[o++] = 3u << 16 | OP_DECORATE;
            out[o++] = spv[i + 2];  // result id
            out[o++] = DEC_NO_CONTRACTION;
        }
        i += wc;
    }
    memcpy(out + o, spv + insert, (n - insert) * 4);
    *nwords = o + (n - insert);
    free(done);
    free(spv);
    return out;
}

// Calls of one-instruction helpers made direct (all stages): the translated code wraps every register reinterpretation
// in as_f() / as_u() (translate.c), and glslang at -O0 makes each a call - a temporary variable, a store, the call, a
// load inside: ~1,250 calls in a median vertex shader, about half its instructions. The driver inlines and cleans them
// up for every library it builds; here the call becomes the one instruction the helper holds (its Bitcast / conversion,
// or the value itself), taking the value its argument variable was given just before. Deterministic and local: the
// depth pre-pass and colour pass shaders still compute the same position the same way. CTOAD_SPV_INLINE=0: off.
static bool unary_op(uint32_t op) {
    switch (op) {
    case 83: case 124:                                   // CopyObject Bitcast
    case 109: case 110: case 111: case 112: case 113: case 114: case 115:  // ConvertFToU FToS SToF UToF UConvert SConvert FConvert
        return true;
    default: return false;
    }
}
static uint32_t *inline_trivial(uint32_t *spv, size_t *nwords) {
    enum { OP_FUNCTION = 54, OP_PARAM = 55, OP_FEND = 56, OP_CALL = 57, OP_LOAD = 61, OP_STORE = 62, OP_LABEL = 248,
           OP_RETVAL = 254, OP_COPY = 83 };
    size_t n = *nwords;
    uint32_t bound = spv[3];
    uint32_t *tmpl = calloc(bound, sizeof *tmpl);  // function id -> the opcode its call becomes (0: not trivial)
    uint32_t *stored = calloc(bound, sizeof *stored);  // variable id -> the value stored in it last (this block)
    if (!tmpl || !stored) { free(tmpl); free(stored); return spv; }
    // 1. trivial helpers: one parameter; Label, Load param, [unary op on it,] ReturnValue
    size_t ntrivial = 0;
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16;
        if (!wc) break;
        if ((spv[i] & 0xFFFF) == OP_FUNCTION && wc == 5 && spv[i + 2] < bound) {
            uint32_t fn = spv[i + 2];
            size_t j = i + wc;
            uint32_t w[6][8] = {{0}};
            int k = 0;
            for (; j < n && k < 6; k++) {  // (the next instructions, up to OpFunctionEnd)
                uint32_t c = spv[j] >> 16;
                if (!c || c > 8) break;
                memcpy(w[k], spv + j, c * 4);
                j += c;
                if ((w[k][0] & 0xFFFF) == OP_FEND) { k++; break; }
            }
            #define OPC(x) ((x)[0] & 0xFFFFu)
            #define WC(x) ((x)[0] >> 16)
            uint32_t param = OPC(w[0]) == OP_PARAM ? w[0][2] : 0;
            if (param && k >= 5 && OPC(w[1]) == OP_LABEL && OPC(w[2]) == OP_LOAD && WC(w[2]) == 4 && w[2][3] == param) {
                uint32_t v = w[2][2];
                if (k == 5 && OPC(w[3]) == OP_RETVAL && w[3][1] == v && OPC(w[4]) == OP_FEND) tmpl[fn] = OP_COPY;
                else if (k == 6 && unary_op(OPC(w[3])) && WC(w[3]) == 4 && w[3][3] == v && OPC(w[4]) == OP_RETVAL &&
                         w[4][1] == w[3][2] && OPC(w[5]) == OP_FEND)
                    tmpl[fn] = OPC(w[3]);
                if (tmpl[fn]) ntrivial++;
            }
            #undef OPC
            #undef WC
        }
        i += wc;
    }
    static int on = -1;
    if (on < 0) on = !getenv("CTOAD_SPV_INLINE") || atoi(getenv("CTOAD_SPV_INLINE"));
    if (!ntrivial || !on) { free(tmpl); free(stored); return spv; }
    // 2. their calls: [5 words] Call type result fn arg -> [4 words] op type result value
    uint32_t *out = malloc(n * 4);
    if (!out) { free(tmpl); free(stored); return spv; }
    memcpy(out, spv, 5 * 4);
    size_t o = 5;
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (!wc || i + wc > n) { memcpy(out + o, spv + i, (n - i) * 4); o += n - i; break; }
        if (op == OP_LABEL || op == OP_FUNCTION) memset(stored, 0, bound * sizeof *stored);  // (only this block's stores)
        if (op == OP_STORE && wc == 3 && spv[i + 1] < bound) stored[spv[i + 1]] = spv[i + 2];
        if (op == OP_CALL && wc == 5 && spv[i + 3] < bound && tmpl[spv[i + 3]] && spv[i + 4] < bound && stored[spv[i + 4]]) {
            out[o++] = 4u << 16 | tmpl[spv[i + 3]];
            out[o++] = spv[i + 1];
            out[o++] = spv[i + 2];
            out[o++] = stored[spv[i + 4]];
        } else {
            if (op == OP_CALL)  // (a variable passed to another function may be written there: not known any more)
                for (uint32_t a = 4; a < wc; a++) if (spv[i + a] < bound) stored[spv[i + a]] = 0;
            memcpy(out + o, spv + i, wc * 4);
            o += wc;
        }
        i += wc;
    }
    *nwords = o;
    free(tmpl);
    free(stored);
    free(spv);
    return out;
}

// ... then what nothing reads: debug instructions (names, source, lines - ~1,750 names in a median vertex shader) and
// function-local variables that are only stored to (the calls' argument copies, after inline_trivial), with their
// stores and decorations. Less for the driver to read in for every library built from the module.
static uint32_t *spv_slim(uint32_t *spv, size_t *nwords) {
    enum { OP_NAME = 5, OP_MEMBER_NAME = 6, OP_STRING = 7, OP_LINE = 8, OP_SOURCE_CONT = 2, OP_SOURCE = 3,
           OP_SOURCE_EXT = 4, OP_NO_LINE = 317, OP_MODULE_PROCESSED = 330, OP_VARIABLE = 59, OP_STORE = 62,
           OP_DECORATE = 71, OP_MEMBER_DECORATE = 72, SC_FUNCTION = 7 };
    size_t n = *nwords;
    uint32_t bound = spv[3];
    uint8_t *local = calloc(bound, 1);  // 1: a function-local variable; 2: and read somewhere
    if (!local) return spv;
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (!wc || i + wc > n) { free(local); return spv; }
        if (op == OP_VARIABLE && wc >= 4 && spv[i + 3] == SC_FUNCTION && spv[i + 2] < bound) local[spv[i + 2]] |= 1;
        i += wc;
    }
    for (size_t i = 5; i < n;) {  // (every other word that names a local counts as a read: literals too - kept then)
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        bool skip = op == OP_NAME || op == OP_MEMBER_NAME || op == OP_DECORATE || op == OP_MEMBER_DECORATE;
        for (uint32_t a = 1; a < wc && !skip; a++) {
            if (op == OP_VARIABLE && a == 2) continue;  // (its own id)
            if (op == OP_STORE && a == 1) continue;     // (stored to)
            uint32_t id = spv[i + a];
            if (id < bound && local[id]) local[id] |= 2;
        }
        i += wc;
    }
    uint32_t *out = malloc(n * 4);
    if (!out) { free(local); return spv; }
    memcpy(out, spv, 5 * 4);
    size_t o = 5;
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        bool drop = op == OP_NAME || op == OP_MEMBER_NAME || op == OP_STRING || op == OP_LINE || op == OP_NO_LINE ||
                    op == OP_SOURCE || op == OP_SOURCE_CONT || op == OP_SOURCE_EXT || op == OP_MODULE_PROCESSED;
        uint32_t target = op == OP_VARIABLE && wc >= 3 ? spv[i + 2] : (op == OP_STORE || op == OP_DECORATE) && wc >= 2 ? spv[i + 1] : 0;
        if (target && target < bound && local[target] == 1) drop = true;  // (a local nothing reads: gone with its stores)
        if (!drop) { memcpy(out + o, spv + i, wc * 4); o += wc; }
        i += wc;
    }
    *nwords = o;
    free(local);
    free(spv);
    return out;
}

// SPIR-V words of src, or NULL (error logged with the source). *nwords set on success. Thread-safe: one shaderc
// compiler per thread (a shared one behind a lock serialised all the pipeline workers).
// No spirv-opt by default: it rewrote the depth pre-pass and colour-pass vertex shaders differently enough that
// their depths stopped matching (EQUAL test: black holes in foliage), and it was most of the compile time; the
// driver optimises anyway. CTOAD_VK_OPT=1 turns it back on (experiments).
static uint32_t *vk_glsl_to_spirv_(const char *src, int stage, const char *name, size_t *nwords);
uint32_t *vk_glsl_to_spirv(const char *src, int stage, const char *name, size_t *nwords) {
    // CTOAD_SHADER_SALT=<n> (tests): every graphics shader gets a never-taken branch with n in it, so neither the
    // SPIR-V cache nor the driver's own cache knows it - each first use compiles as on a fresh install
    static int salt = -1;
    if (salt < 0) salt = getenv("CTOAD_SHADER_SALT") ? atoi(getenv("CTOAD_SHADER_SALT")) : 0;
    char *salted = NULL;
    if (salt && stage != STAGE_COMPUTE) {
        const char *end = strrchr(src, '}');
        size_t n = strlen(src);
        salted = malloc(n + 128);
        if (end) {
            size_t k = (size_t)(end - src);
            memcpy(salted, src, k);
            k += (size_t)sprintf(salted + k, stage == STAGE_VERTEX ? "  if (gl_VertexIndex == -%d) gl_Position = vec4(0.0);\n"
                                                                   : "  if (gl_FragCoord.x < -%d.0) discard;\n", salt);
            strcpy(salted + k, end);
            src = salted;
        }
    }
    uint32_t *r = vk_glsl_to_spirv_(src, stage, name, nwords);
    free(salted);
    return r;
}

__thread uint64_t vk_spirv_last_key;
uint32_t *vk_spirv_by_key(uint64_t key, size_t *nwords) { return cache_load(key, nwords); }
bool vk_spirv_has_key(uint64_t key) {
    if (pk_lookup(key).key) return true;
    char path[64];
    snprintf(path, sizeof path, "cache/spirv/%016llx.spv", (unsigned long long)key);
    struct stat st;
    return (stat(path, &st) == 0 && st.st_size > 20 && st.st_size % 4 == 0) || pk_lookup(key).key;
}

static uint32_t *vk_glsl_to_spirv_(const char *src, int stage, const char *name, size_t *nwords) {
    uint64_t h = vk_spirv_source_key(src, stage);
    vk_spirv_last_key = h;
    static int nocache = -1;
    if (nocache < 0) nocache = getenv("CTOAD_VK_NO_SPIRV_CACHE") != NULL;
    uint32_t *out = nocache ? NULL : cache_load(h, nwords);
    if (out) return out;
    {   // CTOAD_DUMP_GLSL=<folder> (diagnostics): each source compiled here (not from the cache) as <key>.glsl
        static const char *dump = (const char *)1;
        if (dump == (const char *)1) dump = getenv("CTOAD_DUMP_GLSL");
        if (dump) {
            char path[1024];
            snprintf(path, sizeof path, "%s/%016llx.glsl", dump, (unsigned long long)h);
            FILE *df = fopen(path, "w");
            if (df) { fputs(src, df); fclose(df); }
        }
    }
    static __thread shaderc_compiler_t comp;
    if (!comp) comp = shaderc_compiler_initialize();
    shaderc_compile_options_t o = shaderc_compile_options_initialize();
    shaderc_compile_options_set_target_env(o, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
    shaderc_compile_options_set_optimization_level(o, getenv("CTOAD_VK_OPT") ? shaderc_optimization_level_performance
                                                                                  : shaderc_optimization_level_zero);
    shaderc_compilation_result_t r = shaderc_compile_into_spv(comp, src, strlen(src), kind_of(stage), name, "main", o);
    shaderc_compile_options_release(o);
    if (shaderc_result_get_compilation_status(r) != shaderc_compilation_status_success) {
        static int nlog;
        if (nlog++ < 20) LOG("[shader] %s: GLSL compile failed:\n%s\n%s\n", name, shaderc_result_get_error_message(r), src);
    } else {
        size_t n = shaderc_result_get_length(r);
        out = malloc(n);
        memcpy(out, shaderc_result_get_bytes(r), n);
        *nwords = n / 4;
        out = inline_trivial(out, nwords);
        if (!getenv("CTOAD_SPV_SLIM") || atoi(getenv("CTOAD_SPV_SLIM"))) out = spv_slim(out, nwords);
        if (stage == STAGE_VERTEX) out = no_contraction(out, nwords);
        if (!nocache) cache_store(h, out, *nwords);
    }
    shaderc_result_release(r);
    return out;
}

VkShaderModule vk_module(const uint32_t *spv, size_t nwords) {
    VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = nwords * 4, .pCode = spv};
    VkShaderModule m;
    return vkCreateShaderModule(g_vk.dev, &ci, NULL, &m) == VK_SUCCESS ? m : VK_NULL_HANDLE;
}

VkShaderModule vk_compile_glsl(const char *src, int stage, const char *name) {
    size_t n;
    uint32_t *spv = vk_glsl_to_spirv(src, stage, name, &n);
    if (!spv) return VK_NULL_HANDLE;
    VkShaderModule m = vk_module(spv, n);
    free(spv);
    return m;
}

// ================================================================== reflection
// Just enough SPIR-V parsing to list the descriptor bindings a module declares (set, binding, type).
enum { OP_TYPE_IMAGE = 25, OP_TYPE_SAMPLER = 26, OP_TYPE_SAMPLED_IMAGE = 27, OP_TYPE_ARRAY = 28, OP_TYPE_RUNTIME_ARRAY = 29,
       OP_TYPE_STRUCT = 30, OP_TYPE_POINTER = 32, OP_VARIABLE = 59, OP_DECORATE = 71 };
enum { DEC_BLOCK = 2, DEC_BUFFER_BLOCK = 3, DEC_BINDING = 33, DEC_SET = 34 };
enum { SC_UNIFORM_CONSTANT = 0, SC_UNIFORM = 2, SC_STORAGE_BUFFER = 12 };

int vk_reflect(const uint32_t *spv, size_t n, VkBindingInfo *out, int max) {
    if (n < 5 || spv[0] != 0x07230203) return 0;
    uint32_t bound = spv[3];
    int32_t *binding = malloc(bound * sizeof *binding), *set = malloc(bound * sizeof *set);
    uint8_t *flags = calloc(bound, 1);    // 1 Block, 2 BufferBlock
    uint32_t *op = calloc(bound, sizeof *op), *ref = calloc(bound, sizeof *ref), *sc = calloc(bound, sizeof *sc);
    for (uint32_t i = 0; i < bound; i++) binding[i] = set[i] = -1;
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, o = spv[i] & 0xFFFF;
        if (!wc) break;
        const uint32_t *w = spv + i;
        if (o == OP_DECORATE && wc >= 3 && w[1] < bound) {
            if (w[2] == DEC_BINDING && wc >= 4) binding[w[1]] = (int32_t)w[3];
            else if (w[2] == DEC_SET && wc >= 4) set[w[1]] = (int32_t)w[3];
            else if (w[2] == DEC_BLOCK) flags[w[1]] |= 1;
            else if (w[2] == DEC_BUFFER_BLOCK) flags[w[1]] |= 2;
        } else if ((o == OP_TYPE_IMAGE || o == OP_TYPE_SAMPLER || o == OP_TYPE_SAMPLED_IMAGE || o == OP_TYPE_STRUCT) && wc >= 2 && w[1] < bound) {
            op[w[1]] = o;
            if (o == OP_TYPE_IMAGE && wc >= 9) ref[w[1]] = w[7];  // Sampled = 2 denotes a storage image.
        } else if ((o == OP_TYPE_ARRAY || o == OP_TYPE_RUNTIME_ARRAY) && wc >= 3 && w[1] < bound) {
            op[w[1]] = o;
            ref[w[1]] = w[2];
        } else if (o == OP_TYPE_POINTER && wc >= 4 && w[1] < bound) {
            op[w[1]] = o;
            sc[w[1]] = w[2];
            ref[w[1]] = w[3];
        } else if (o == OP_VARIABLE && wc >= 4 && w[2] < bound && w[1] < bound) {
            op[w[2]] = o;
            ref[w[2]] = w[1];  // pointer type
            sc[w[2]] = w[3];
        }
        i += wc;
    }
    int cnt = 0;
    for (uint32_t id = 0; id < bound && cnt < max; id++) {
        if (op[id] != OP_VARIABLE || binding[id] < 0) continue;
        uint32_t t = ref[ref[id]];  // pointee
        while (t < bound && (op[t] == OP_TYPE_ARRAY || op[t] == OP_TYPE_RUNTIME_ARRAY)) t = ref[t];
        VkDescriptorType dt;
        if (t >= bound) continue;
        if (op[t] == OP_TYPE_SAMPLED_IMAGE) dt = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        else if (op[t] == OP_TYPE_IMAGE) dt = ref[t] == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        else if (op[t] == OP_TYPE_SAMPLER) dt = VK_DESCRIPTOR_TYPE_SAMPLER;
        else if (op[t] == OP_TYPE_STRUCT && (sc[id] == SC_STORAGE_BUFFER || (flags[t] & 2))) dt = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        else if (op[t] == OP_TYPE_STRUCT && sc[id] == SC_UNIFORM) dt = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        else continue;
        out[cnt++] = (VkBindingInfo){(uint32_t)(set[id] < 0 ? 0 : set[id]), (uint32_t)binding[id], dt};
    }
    free(binding); free(set); free(flags); free(op); free(ref); free(sc);
    return cnt;
}

VkDescriptorSetLayout vk_set_layout(const VkBindingInfo *b, int n, uint32_t set, VkShaderStageFlags stages) {
    VkDescriptorSetLayoutBinding lb[96];
    uint32_t k = 0;
    for (int i = 0; i < n && k < 96; i++)
        if (b[i].set == set) lb[k++] = (VkDescriptorSetLayoutBinding){b[i].binding, b[i].type, 1, stages, NULL};
    VkDescriptorSetLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = k, .pBindings = lb};
    VkDescriptorSetLayout l;
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &ci, NULL, &l));
    return l;
}

// ================================================================== built-in shaders
static const char *builtin_src(const char *name, int *stage) {
    if (!strcmp(name, "present.vert")) {
        *stage = STAGE_VERTEX;
        // pv[0].x: flip (lower-left origin), pv[1]: uv crop (origin, size). Fullscreen triangle; Vulkan NDC y points down.
        return "#version 450\n"
               "layout(push_constant) uniform P { vec4 a; vec4 crop; } pc;\n"
               "layout(location = 0) out vec2 uv;\n"
               "void main() {\n"
               "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
               "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
               "  vec2 u = vec2(p.x, pc.a.x > 0.5 ? 1.0 - p.y : p.y);\n"
               "  uv = pc.crop.xy + u * pc.crop.zw;\n"
               "}\n";
    }
    if (!strcmp(name, "present.frag")) {
        *stage = STAGE_FRAGMENT;
        // The picture into the window (exec.c present_colour fills the constants). Its values are sRGB-encoded: 0..1
        // as the game's 8-bit window, or above 1 for highlights when HDR keeps them (the window texture in half
        // floats, translate.c rt_kind 4). c.y: 0 = SDR bytes (as before), 1 = HDR10 (decoded, x UI brightness in nits,
        // BT.709 -> BT.2020, PQ), 2 = as it is (an already presented window image drawn again). c.w = 1: decoded with
        // gamma 2.2 (what an SDR display does with the game's sRGB values) instead of the sRGB curve. e.x = UI
        // brightness (nits).
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { layout(offset = 32) vec4 c; vec4 d; vec4 e; vec4 f; } pc;\n"
               "layout(location = 0) in vec2 uv;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 dec(vec3 c) { return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c)); }\n"
               "vec3 enc(vec3 c) { return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), c)); }\n"
               "vec3 pq(vec3 nits) {\n"
               "  vec3 y = pow(clamp(nits / 10000.0, 0.0, 1.0), vec3(0.1593017578125));\n"
               "  return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), vec3(78.84375));\n"
               "}\n"
               "void main() {\n"
               "  vec4 s4 = texture(t, uv);\n"
               "  if (pc.c.y > 1.5) { o = s4; return; }\n"
               "  vec3 s = max(s4.rgb, vec3(0.0));\n"
               "  if (pc.c.y < 0.5) { o = vec4(min(s, vec3(1.0)), 1.0); return; }\n"
               "  vec3 l = pc.c.w > 0.5 ? mix(pow(s, vec3(2.2)), dec(s), step(vec3(1.0), s)) : dec(s);\n"
               "  vec3 n = l * pc.e.x;\n"
               "  n = mat3(0.6274040, 0.0690970, 0.0163916, 0.3292820, 0.9195400, 0.0880132, 0.0433136, 0.0113612, 0.8955950) * n;\n"
               "  o = vec4(pq(n), 1.0);\n"
               "}\n";
    }
    // HDR output: the menu and overlays (ImGui, drawn into an SDR image of their own: premultiplied sRGB colour, alpha
    // = coverage) over the HDR10 window, at UI brightness (a.x, nits; b.x = 1: gamma 2.2), blended in PQ (device.c
    // overlay_draw; the "flush" blend: out = src + window x src.a, so src = (PQ x coverage, 1 - coverage)).
    if (!strcmp(name, "ui_hdr.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(binding=0) uniform sampler2D ui;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; vec4 r0; vec4 r1; } pc;\n"
               "layout(location=0) out vec4 o;\n"
               "vec3 dec(vec3 c) { return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c)); }\n"
               "bool inside(vec4 r, vec2 p) { return r.z > r.x && p.x >= r.x && p.y >= r.y && p.x < r.z && p.y < r.w; }\n"
               "void main() {\n"
               "  vec4 u = texelFetch(ui, ivec2(gl_FragCoord.xy), 0);\n"
               "  if (u.a <= 0.0) discard;\n"
               "  vec3 n = (pc.b.x > 0.5 ? pow(clamp(u.rgb / u.a, 0.0, 1.0), vec3(2.2)) : dec(clamp(u.rgb / u.a, 0.0, 1.0))) * pc.a.x;\n"
               // (the HDR calibration, menu.mm hdr_cal: in r0 its pattern - white at a.y nits, black at a.z, grey
               // between; in r1 a card - white at a.w nits: the game's white. Elsewhere the menu at UI brightness)
               "  bool i0 = inside(pc.r0, gl_FragCoord.xy), i1 = inside(pc.r1, gl_FragCoord.xy);\n"
               "  if (i0 || i1) {\n"
               "    float g = clamp(dot(u.rgb / u.a, vec3(1.0 / 3.0)), 0.0, 1.0);\n"
               "    n = vec3(i0 ? mix(pc.a.z, pc.a.y, g) : pc.a.w * g);\n"
               "  }\n"
               "  n = mat3(0.6274040, 0.0690970, 0.0163916, 0.3292820, 0.9195400, 0.0880132, 0.0433136, 0.0113612, 0.8955950) * n;\n"
               "  vec3 y = pow(clamp(n / 10000.0, 0.0, 1.0), vec3(0.1593017578125));\n"
               "  o = vec4(pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), vec3(78.84375)) * u.a, 1.0 - u.a);\n"
               "}\n";
    }
    // ---- post passes before the present (Video tab "Anti-aliasing" / "Upscaler"): exec.c vk_present_draw.
    // Each draws a fullscreen triangle into an image the size of its output; push constants: two vec4.
    if (!strcmp(name, "post.vert")) {
        *stage = STAGE_VERTEX;
        return "#version 450\n"
               "void main() {\n"
               "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
               "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
               "}\n";
    }
    // SMAA 1x (third_party/smaa, runtime/nvn/smaa_data.c): the reference SMAA.hlsl in its GLSL mode, High preset,
    // with an entry point per pass. a = SMAA_RT_METRICS (1 / size, size). The vertex-stage offset helpers run per
    // pixel here. Luma edges (t0 = colour) -> blending weights (t0 = edges, t1 = area, t2 = search) -> neighbourhood
    // blending (t0 = colour, t1 = weights). Vulkan's texture origin is top-left, as SMAA expects (no flips).
    if (!strncmp(name, "smaa_", 5)) {
        *stage = STAGE_FRAGMENT;
        static char *src[3];
        int k = !strcmp(name, "smaa_edge.frag") ? 0 : !strcmp(name, "smaa_weight.frag") ? 1 : !strcmp(name, "smaa_blend.frag") ? 2 : -1;
        if (k < 0) return NULL;
        if (!src[k]) {
            extern const char smaa_hlsl_src[];
            static const char *head =
                "#version 450\n"
                "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
                "#define SMAA_RT_METRICS pc.a\n"
                "#define SMAA_GLSL_4\n"
                "#define SMAA_PRESET_HIGH\n";
            static const char *mains[3] = {
                "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
                "layout(location = 0) out vec4 o;\n"
                "void main() {\n"
                "  vec2 uv = gl_FragCoord.xy * SMAA_RT_METRICS.xy;\n"
                "  vec4 off[3];\n"
                "  SMAAEdgeDetectionVS(uv, off);\n"
                "  o = vec4(SMAALumaEdgeDetectionPS(uv, off, t0), 0.0, 0.0);\n"
                "}\n",
                "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
                "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
                "layout(set = 0, binding = 2) uniform sampler2D t2;\n"
                "layout(location = 0) out vec4 o;\n"
                "void main() {\n"
                "  vec2 uv = gl_FragCoord.xy * SMAA_RT_METRICS.xy, pix;\n"
                "  vec4 off[3];\n"
                "  SMAABlendingWeightCalculationVS(uv, pix, off);\n"
                "  o = SMAABlendingWeightCalculationPS(uv, pix, off, t0, t1, t2, vec4(0.0));\n"
                "}\n",
                "layout(set = 0, binding = 0) uniform sampler2D t0;\n"
                "layout(set = 0, binding = 1) uniform sampler2D t1;\n"
                "layout(location = 0) out vec4 o;\n"
                "void main() {\n"
                "  vec2 uv = gl_FragCoord.xy * SMAA_RT_METRICS.xy;\n"
                "  vec4 off;\n"
                "  SMAANeighborhoodBlendingVS(uv, off);\n"
                "  o = vec4(SMAANeighborhoodBlendingPS(uv, off, t0, t1).rgb, 1.0);\n"
                "}\n"};
            size_t n = strlen(head) + strlen(smaa_hlsl_src) + strlen(mains[k]) + 1;
            src[k] = malloc(n);
            snprintf(src[k], n, "%s%s%s", head, smaa_hlsl_src, mains[k]);
        }
        return src[k];
    }
    // AMD FidelityFX Super Resolution 1 (MIT), EASU: edge-adaptive upscale. a = (in / out scale xy, offset zw),
    // b.xy = input size. 12 taps around the source pixel, direction / edge length from luma, Lanczos-2-like
    // weights stretched along the edge, clamped to the nearest 4 (no ringing).
    if (!strcmp(name, "easu.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 tap(ivec2 p) { return texelFetch(t, clamp(p, ivec2(0), ivec2(pc.b.xy) - 1), 0).rgb; }\n"
               "float lum(vec3 c) { return c.g + 0.5 * (c.r + c.b); }\n"
               "void setf(inout vec2 dir, inout float len, float w, float lA, float lB, float lC, float lD, float lE) {\n"
               "  float dx = lD - lB, dy = lE - lA;\n"
               "  float lx = clamp(abs(dx) / max(max(abs(lD - lC), abs(lC - lB)), 1.0 / 65536.0), 0.0, 1.0);\n"
               "  float ly = clamp(abs(dy) / max(max(abs(lE - lC), abs(lC - lA)), 1.0 / 65536.0), 0.0, 1.0);\n"
               "  dir += vec2(dx, dy) * w;\n"
               "  len += (lx * lx + ly * ly) * w;\n"
               "}\n"
               "void tapf(inout vec3 ac, inout float aw, vec2 off, vec2 dir, vec2 len2, float lob, float clp, vec3 c) {\n"
               "  vec2 v = vec2(dot(off, dir), dot(off, vec2(-dir.y, dir.x))) * len2;\n"
               "  float d2 = min(dot(v, v), clp);\n"
               "  float wb = 0.4 * d2 - 1.0, wa = lob * d2 - 1.0;\n"
               "  wb *= wb; wa *= wa;\n"
               "  float w = (1.5625 * wb - 0.5625) * wa;\n"
               "  ac += c * w; aw += w;\n"
               "}\n"
               "void main() {\n"
               "  vec2 pp = floor(gl_FragCoord.xy) * pc.a.xy + pc.a.zw;\n"
               "  vec2 fpf = floor(pp); pp -= fpf;\n"
               "  ivec2 fp = ivec2(fpf);\n"
               "  //    b c\n"
               "  //  e f g h\n"
               "  //  i j k l\n"
               "  //    n o\n"
               "  vec3 bC = tap(fp + ivec2(0, -1)), cC = tap(fp + ivec2(1, -1));\n"
               "  vec3 eC = tap(fp + ivec2(-1, 0)), fC = tap(fp), gC = tap(fp + ivec2(1, 0)), hC = tap(fp + ivec2(2, 0));\n"
               "  vec3 iC = tap(fp + ivec2(-1, 1)), jC = tap(fp + ivec2(0, 1)), kC = tap(fp + ivec2(1, 1)), lC = tap(fp + ivec2(2, 1));\n"
               "  vec3 nC = tap(fp + ivec2(0, 2)), oC = tap(fp + ivec2(1, 2));\n"
               "  float bL = lum(bC), cL = lum(cC), eL = lum(eC), fL = lum(fC), gL = lum(gC), hL = lum(hC);\n"
               "  float iL = lum(iC), jL = lum(jC), kL = lum(kC), lL = lum(lC), nL = lum(nC), oL = lum(oC);\n"
               "  vec2 dir = vec2(0.0);\n"
               "  float len = 0.0;\n"
               "  setf(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bL, eL, fL, gL, jL);\n"
               "  setf(dir, len, pp.x * (1.0 - pp.y), cL, fL, gL, hL, kL);\n"
               "  setf(dir, len, (1.0 - pp.x) * pp.y, fL, iL, jL, kL, nL);\n"
               "  setf(dir, len, pp.x * pp.y, gL, jL, kL, lL, oL);\n"
               "  float dr = dot(dir, dir);\n"
               "  bool zro = dr < 1.0 / 32768.0;\n"
               "  dir = zro ? vec2(1.0, 0.0) : dir * inversesqrt(dr);\n"
               "  len = len * 0.5; len *= len;\n"
               "  float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));\n"
               "  vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);\n"
               "  float lob = 0.5 - 0.29 * len, clp = 1.0 / lob;\n"
               "  vec3 mn = min(min(fC, gC), min(jC, kC)), mx = max(max(fC, gC), max(jC, kC));\n"
               "  vec3 ac = vec3(0.0);\n"
               "  float aw = 0.0;\n"
               "  tapf(ac, aw, vec2(0.0, -1.0) - pp, dir, len2, lob, clp, bC);\n"
               "  tapf(ac, aw, vec2(1.0, -1.0) - pp, dir, len2, lob, clp, cC);\n"
               "  tapf(ac, aw, vec2(-1.0, 1.0) - pp, dir, len2, lob, clp, iC);\n"
               "  tapf(ac, aw, vec2(0.0, 1.0) - pp, dir, len2, lob, clp, jC);\n"
               "  tapf(ac, aw, vec2(0.0, 0.0) - pp, dir, len2, lob, clp, fC);\n"
               "  tapf(ac, aw, vec2(-1.0, 0.0) - pp, dir, len2, lob, clp, eC);\n"
               "  tapf(ac, aw, vec2(1.0, 1.0) - pp, dir, len2, lob, clp, kC);\n"
               "  tapf(ac, aw, vec2(2.0, 1.0) - pp, dir, len2, lob, clp, lC);\n"
               "  tapf(ac, aw, vec2(2.0, 0.0) - pp, dir, len2, lob, clp, hC);\n"
               "  tapf(ac, aw, vec2(1.0, 0.0) - pp, dir, len2, lob, clp, gC);\n"
               "  tapf(ac, aw, vec2(1.0, 2.0) - pp, dir, len2, lob, clp, oC);\n"
               "  tapf(ac, aw, vec2(0.0, 2.0) - pp, dir, len2, lob, clp, nC);\n"
               "  o = vec4(min(mx, max(mn, ac / aw)), 1.0);\n"
               "}\n";
    }
    // The HUD layer over the picture (exec.c hud_composite): t0 the picture (sRGB-encoded bytes), t1 the layer (linear
    // HUD over black, alpha: how much of the picture shows through). a.xy = 1 / the output size.
    // The HUD layer into the game's picture (exec.c hud_flush; blended: rgb + picture x alpha). a.xy = 1 / its size.
    if (!strcmp(name, "hud_flush.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(binding=0) uniform sampler2D hud;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location=0) out vec4 o;\n"
               "void main() { vec4 h = texture(hud, gl_FragCoord.xy * pc.a.xy); o = vec4(h.rgb, clamp(h.a, 0.0, 1.0)); }\n";
    }
    if (!strcmp(name, "hud_over.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(binding=0) uniform sampler2D src;\n"
               "layout(binding=1) uniform sampler2D hud;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location=0) out vec4 o;\n"
               "vec3 dec(vec3 c) { return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c)); }\n"
               "vec3 enc(vec3 c) { return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), c)); }\n"
               "void main() {\n"
               "  vec2 uv = gl_FragCoord.xy * pc.a.xy;\n"
               "  vec4 h = texture(hud, uv);\n"
               "  vec3 s = dec(max(texture(src, uv).rgb, vec3(0.0)));\n"  // (HDR: highlights above 1 stay)
               "  o = vec4(enc(max(s * clamp(h.a, 0.0, 1.0) + h.rgb, vec3(0.0))), 1.0);\n"
               "}\n";
    }
    // AMD FidelityFX CAS (MIT), sharpening only. Soften the local extrema with the diagonals,
    // then adapt the cross filter to the contrast per channel. pc.a.x is the strength from 0 to 1.
    if (!strcmp(name, "cas.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(binding=0) uniform sampler2D src;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location=0) out vec4 o;\n"
               "vec3 sampleLinear(ivec2 p) {\n"
               "  vec3 c = clamp(texelFetch(src, clamp(p, ivec2(0), textureSize(src,0)-1), 0).rgb, 0.0, 1.0);\n"
               "  return c;\n"  // The final SDR signal is already display-referred, like the RCAS input.
               "}\n"
               "void main() {\n"
               "  ivec2 p = ivec2(gl_FragCoord.xy);\n"
               "  vec3 e=sampleLinear(p), n=sampleLinear(p+ivec2(0,-1)), s=sampleLinear(p+ivec2(0,1));\n"
               "  vec3 w=sampleLinear(p+ivec2(-1,0)), r=sampleLinear(p+ivec2(1,0));\n"
               "  vec3 nw=sampleLinear(p+ivec2(-1,-1)), ne=sampleLinear(p+ivec2(1,-1));\n"
               "  vec3 sw=sampleLinear(p+ivec2(-1,1)), se=sampleLinear(p+ivec2(1,1));\n"
               "  vec3 lo=min(e,min(min(n,s),min(w,r))), hi=max(e,max(max(n,s),max(w,r)));\n"
               "  lo += min(lo,min(min(nw,ne),min(sw,se)));\n"
               "  hi += max(hi,max(max(nw,ne),max(sw,se)));\n"
               "  vec3 amp=sqrt(clamp(min(lo,2.0-hi)/max(hi,vec3(1e-6)),0.0,1.0));\n"
               "  vec3 weight=-amp/mix(8.0,5.0,pc.a.x);\n"
               "  vec3 sharp=clamp((e+weight*(n+s+w+r))/(1.0+4.0*weight),0.0,1.0);\n"
               "  o=vec4(sharp,1);\n"
               "}\n";
    }
    // FXAA (Graphics > Anti-aliasing): one pass over the game image, in the manner of FXAA 3.11's quality path - the
    // luma contrast around the pixel (skipped below a threshold), the edge's orientation from second derivatives, a
    // search along the edge both ways in growing steps for where it ends, a blend across it by the pixel's position
    // on that span, and a sub-pixel term for single-pixel features. a.xy = 1 / image size. (Our own code.)
    if (!strcmp(name, "fxaa.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(binding=0) uniform sampler2D src;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location=0) out vec4 o;\n"
               "float L(vec3 c) { return dot(clamp(c, 0.0, 1.0), vec3(0.299, 0.587, 0.114)); }\n"
               "float Lat(vec2 uv) { return L(textureLod(src, uv, 0.0).rgb); }\n"
               "void main() {\n"
               "  vec2 r = pc.a.xy, uv = gl_FragCoord.xy * r;\n"
               "  vec3 cm = textureLod(src, uv, 0.0).rgb;\n"
               "  float m = L(cm), n = Lat(uv + vec2(0, -r.y)), s = Lat(uv + vec2(0, r.y));\n"
               "  float w = Lat(uv + vec2(-r.x, 0)), e = Lat(uv + vec2(r.x, 0));\n"
               "  float hi = max(m, max(max(n, s), max(w, e))), lo = min(m, min(min(n, s), min(w, e)));\n"
               "  float range = hi - lo;\n"
               "  if (range < max(0.0312, hi * 0.125)) { o = vec4(cm, 1); return; }\n"
               "  float nw = Lat(uv + vec2(-r.x, -r.y)), ne = Lat(uv + vec2(r.x, -r.y));\n"
               "  float sw = Lat(uv + vec2(-r.x, r.y)), se = Lat(uv + vec2(r.x, r.y));\n"
               "  float eh = abs(nw + sw - 2.0 * w) + 2.0 * abs(n + s - 2.0 * m) + abs(ne + se - 2.0 * e);\n"
               "  float ev = abs(nw + ne - 2.0 * n) + 2.0 * abs(w + e - 2.0 * m) + abs(sw + se - 2.0 * s);\n"
               "  bool horz = eh >= ev;\n"  // (a horizontal edge: the luma changes up / down)
               "  float l1 = horz ? n : w, l2 = horz ? s : e;\n"
               "  float g1 = l1 - m, g2 = l2 - m;\n"
               "  bool steep1 = abs(g1) >= abs(g2);\n"
               "  float grad = 0.25 * max(abs(g1), abs(g2));\n"
               "  float stp = horz ? r.y : r.x;\n"
               "  float avg;\n"
               "  if (steep1) { stp = -stp; avg = 0.5 * (l1 + m); } else avg = 0.5 * (l2 + m);\n"
               "  vec2 c = uv; if (horz) c.y += 0.5 * stp; else c.x += 0.5 * stp;\n"
               "  vec2 off = horz ? vec2(r.x, 0) : vec2(0, r.y);\n"
               "  vec2 u1 = c - off, u2 = c + off;\n"
               "  float e1 = Lat(u1) - avg, e2 = Lat(u2) - avg;\n"
               "  bool d1 = abs(e1) >= grad, d2 = abs(e2) >= grad;\n"
               "  const float q[11] = float[](1.0, 1.0, 1.0, 1.0, 1.5, 2.0, 2.0, 2.0, 2.0, 4.0, 8.0);\n"
               "  for (int i = 0; i < 11 && !(d1 && d2); i++) {\n"
               "    if (!d1) { u1 -= off * q[i]; e1 = Lat(u1) - avg; d1 = abs(e1) >= grad; }\n"
               "    if (!d2) { u2 += off * q[i]; e2 = Lat(u2) - avg; d2 = abs(e2) >= grad; }\n"
               "  }\n"
               "  float dist1 = horz ? uv.x - u1.x : uv.y - u1.y, dist2 = horz ? u2.x - uv.x : u2.y - uv.y;\n"
               "  bool near1 = dist1 < dist2;\n"
               "  float span = dist1 + dist2, pix = -min(dist1, dist2) / max(span, 1e-6) + 0.5;\n"
               "  bool ok = ((near1 ? e1 : e2) < 0.0) != (m < avg);\n"
               "  float f = ok ? pix : 0.0;\n"
               "  float la = (2.0 * (n + s + w + e) + nw + ne + sw + se) / 12.0;\n"
               "  float s1 = clamp(abs(la - m) / range, 0.0, 1.0), s2 = (-2.0 * s1 + 3.0) * s1 * s1;\n"
               "  f = max(f, s2 * s2 * 0.75);\n"
               "  vec2 fu = uv; if (horz) fu.y += f * stp; else fu.x += f * stp;\n"
               "  o = vec4(textureLod(src, fu, 0.0).rgb, 1);\n"
               "}\n";
    }
    // The Mitchell-Netravali filter (B = C = 1/3; "Reconstruction Filters in Computer Graphics", 1988): a bicubic upscale,
    // each pixel the weighted 4 x 4 around it - smooth, without FSR 1's edge search or sharpening. The push constants are
    // EASU's: a.xy = input / output size, a.zw = the first pixel's place, b.xy = the input's size. The weights add up to 1.
    if (!strcmp(name, "mitchell.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec4 weights(float f) {\n"  // (of the pixels at -1, 0, 1, 2; f: from 0 towards 1)
               "  vec2 n = vec2(f, 1.0 - f), d = vec2(1.0 + f, 2.0 - f);\n"
               "  vec2 wn = (7.0 * n * n * n - 12.0 * n * n + 16.0 / 3.0) / 6.0;\n"
               "  vec2 wd = (-7.0 / 3.0 * d * d * d + 12.0 * d * d - 20.0 * d + 32.0 / 3.0) / 6.0;\n"
               "  return vec4(wd.x, wn.x, wn.y, wd.y);\n"
               "}\n"
               "void main() {\n"
               "  vec2 p = floor(gl_FragCoord.xy) * pc.a.xy + pc.a.zw, f = fract(p);\n"
               "  ivec2 ip = ivec2(floor(p)), hi = ivec2(pc.b.xy) - 1;\n"
               "  vec4 wx = weights(f.x), wy = weights(f.y);\n"
               "  vec3 c = vec3(0.0);\n"
               "  for (int y = 0; y < 4; y++)\n"
               "    for (int x = 0; x < 4; x++)\n"
               "      c += wx[x] * wy[y] * texelFetch(t, clamp(ip + ivec2(x - 1, y - 1), ivec2(0), hi), 0).rgb;\n"
               "  o = vec4(max(c, vec3(0.0)), 1.0);\n"
               "}\n";
    }
    // FSR 1 RCAS: contrast-adaptive sharpening of the EASU output (same size). a.x = sharpness (exp2(-stops)),
    // b.xy = image size. The lobe is limited so the result stays inside the neighbours' range; noise is damped.
    if (!strcmp(name, "rcas.frag") || !strcmp(name, "dlss_rcas.frag")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\n"
               "layout(set = 0, binding = 0) uniform sampler2D t;\n"
               "layout(push_constant) uniform P { vec4 a; vec4 b; } pc;\n"
               "layout(location = 0) out vec4 o;\n"
               "vec3 tap(ivec2 p) { return texelFetch(t, clamp(p, ivec2(0), ivec2(pc.b.xy) - 1), 0).rgb; }\n"
               "float lum(vec3 c) { return c.g + 0.5 * (c.r + c.b); }\n"
               "void main() {\n"
               "  ivec2 ip = ivec2(gl_FragCoord.xy);\n"
               "  //    b\n"
               "  //  d e f\n"
               "  //    h\n"
               "  vec3 b = tap(ip + ivec2(0, -1)), d = tap(ip + ivec2(-1, 0)), e = tap(ip), f = tap(ip + ivec2(1, 0)), h = tap(ip + ivec2(0, 1));\n"
               "  float bL = lum(b), dL = lum(d), eL = lum(e), fL = lum(f), hL = lum(h);\n"
               "  float nz = 0.25 * (bL + dL + fL + hL) - eL;\n"
               "  float rng = max(max(max(bL, dL), max(eL, fL)), hL) - min(min(min(bL, dL), min(eL, fL)), hL);\n"
               "  nz = 1.0 - 0.5 * clamp(abs(nz) / max(rng, 1.0 / 65536.0), 0.0, 1.0);\n"
               "  vec3 mn4 = min(min(b, d), min(f, h)), mx4 = max(max(b, d), max(f, h));\n"
               "  vec3 hitMin = min(mn4, e) / max(4.0 * mx4, vec3(1.0 / 65536.0));\n"
               "  vec3 hitMax = (1.0 - max(mx4, e)) / min(4.0 * mn4 - 4.0, vec3(-1.0 / 65536.0));\n"
               "  vec3 lobeRGB = max(-hitMin, hitMax);\n"
               "  float lobe = max(-(0.25 - 1.0 / 16.0), min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * pc.a.x * nz;\n"
               "  o = vec4((lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0), 1.0);\n"
               "}\n";
    }
    if (!strcmp(name, "clear.vert")) {
        *stage = STAGE_VERTEX;
        return "#version 450\n"
               "layout(push_constant) uniform P { vec4 c; vec4 d; } pc;\n"
               "void main() {\n"
               "  vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
               "  gl_Position = vec4(p * 2.0 - 1.0, pc.d.x, 1.0);\n"
               "}\n";
    }
    // clear.frag.<f|i|u><index>: writes the push-constant colour to colour target <index>
    if (!strncmp(name, "clear.frag.", 11)) {
        *stage = STAGE_FRAGMENT;
        static __thread char buf[512];
        char k = name[11];
        int idx = atoi(name + 12);
        const char *ty = k == 'i' ? "ivec4" : k == 'u' ? "uvec4" : "vec4";
        const char *cv = k == 'i' ? "floatBitsToInt(pc.c)" : k == 'u' ? "floatBitsToUint(pc.c)" : "pc.c";
        snprintf(buf, sizeof buf,
                 "#version 450\n"
                 "layout(push_constant) uniform P { vec4 c; vec4 d; } pc;\n"
                 "layout(location = %d) out %s o;\n"
                 "void main() { o = %s; }\n", idx, ty, cv);
        return buf;
    }
    if (!strcmp(name, "clear.frag.none")) {
        *stage = STAGE_FRAGMENT;
        return "#version 450\nvoid main() {}\n";
    }
    return NULL;
}

VkShaderModule vk_builtin_shader(const char *name) {
    static struct { char name[32]; VkShaderModule m; } cache[64];
    static int n;
    for (int i = 0; i < n; i++) if (!strcmp(cache[i].name, name)) return cache[i].m;
    int stage = 0;
    const char *src = builtin_src(name, &stage);
    if (!src) FATAL("no built-in shader %s\n", name);
    VkShaderModule m = vk_compile_glsl(src, stage, name);
    if (!m) FATAL("built-in shader %s failed to compile\n", name);
    if (n < 64) { snprintf(cache[n].name, sizeof cache[n].name, "%s", name); cache[n++].m = m; }
    return m;
}

// A release's pipeline seed is zstd-compressed (pipeline-seed.bin.zst; none ships now). Unpacked into cache/graphics-pipelines.bin before a full preparation (device.c prep_seed),
// and by `CaptainToadRecomp --unpack-seed <out>`.
bool vk_seed_unpack(const char *src, const char *dst) {
    FILE *f = fopen(src, "rb");
    if (!f) return false;
    fseeko(f, 0, SEEK_END);
    long long n = ftello(f);
    fseeko(f, 0, SEEK_SET);
    void *z = n > 0 && n < (64ll << 20) ? malloc((size_t)n) : NULL;
    bool ok = z && fread(z, 1, (size_t)n, f) == (size_t)n;
    fclose(f);
    unsigned long long size = ok ? ZSTD_getFrameContentSize(z, (size_t)n) : 0;
    ok = ok && size != ZSTD_CONTENTSIZE_UNKNOWN && size != ZSTD_CONTENTSIZE_ERROR && size < (256ull << 20);
    void *d = ok ? malloc((size_t)size) : NULL;
    if (d) {
        size_t got = ZSTD_decompress(d, (size_t)size, z, (size_t)n);
        ok = !ZSTD_isError(got) && got == size;
    } else ok = false;
    free(z);
    if (ok) {
        char tmp[1100];
        snprintf(tmp, sizeof tmp, "%s.tmp", dst);
        FILE *o = fopen(tmp, "wb");
        ok = o && fwrite(d, 1, (size_t)size, o) == (size_t)size;
        if (o) ok = fclose(o) == 0 && ok;
        if (ok) remove(dst);  // (Windows: rename doesn't replace)
        ok = ok && rename(tmp, dst) == 0;
        if (!ok) remove(tmp);
    }
    free(d);
    return ok;
}
