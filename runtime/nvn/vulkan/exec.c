// Executes recorded NVN command lists with Vulkan (port of renderer.m; same structure, same behaviour).
#include <SDL3/SDL_cpuinfo.h>
#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_timer.h>
#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>

#include "../../kernel.h"
#include "../../paths.h"
#include "shaders.h"
#include "vk.h"
#include "dlss_probe.h"
#include "gtao.h"
#include "../output_scale.h"
// (the preparation's threads: every core but one, up to this - CTOAD_PREP_THREADS=<n> for measurements)
#define NT_MAX 64
#include "../interp.h"
#include "../rqueue.h"

// The pipeline cache has something new to save (device.c pcache_autosave) only when the driver compiled: a cache hit
// (creation feedback) adds nothing - before, every library looked up counted, and the whole cache (267 MB) was written
// every 30 s of play with nothing new in it: ~830 ms of a core and the disk each time.
extern _Atomic unsigned g_pcache_dirty, g_lists_dirty;  // (g_lists_dirty: recipes, drawn and first-scene lists)
#define PCACHE_FEEDBACK(name) \
    VkPipelineCreationFeedback name = {0}; \
    VkPipelineCreationFeedbackCreateInfo name##_ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, \
                                                     .pPipelineCreationFeedback = &name}
static void pcache_note(const VkPipelineCreationFeedback *fb) {
    if ((fb->flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT) &&
        (fb->flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT))
        return;
    atomic_fetch_add(&g_pcache_dirty, 1);
}
#include "../renderer.h"
#include "../linear_texture.h"
#include "../../romfs_read.h"
#include "../../settings.h"
#include "../../ui/performance.h"

// ---- Recording thread (CTOAD_VK_RECORD_THREAD=1; dq_*): a draw's Vulkan calls - pipeline, dynamic state, descriptor
// sets (allocated and written there), vertex / index buffers, the draw - are queued (D_vkCmd* in draw_, stage_set)
// and made by a second thread, so the driver's recording time (~30% of this thread's in busy views, NVIDIA) runs
// beside the next draws' translation. Every other Vulkan recording call in this file - the macros below - and
// vk_cmd() / vk_alloc_set() for other files first wait until that thread has caught up (dq_sync): only one thread
// records into a command buffer at a time, in order. The main command buffers come from a pool of their own (dq_pool)
// so the upload one can be recorded meanwhile.
static void dq_sync(void);
#define DQ_SYNCED(call) (dq_sync(), call)
#define vkCmdBeginRendering(...) DQ_SYNCED(vkCmdBeginRendering(__VA_ARGS__))
#define vkCmdEndRendering(...) DQ_SYNCED(vkCmdEndRendering(__VA_ARGS__))
#define vkCmdBindDescriptorSets(...) DQ_SYNCED(vkCmdBindDescriptorSets(__VA_ARGS__))
#define vkCmdBindIndexBuffer(...) DQ_SYNCED(vkCmdBindIndexBuffer(__VA_ARGS__))
#define vkCmdBindPipeline(...) DQ_SYNCED(vkCmdBindPipeline(__VA_ARGS__))
#define vkCmdBindVertexBuffers(...) DQ_SYNCED(vkCmdBindVertexBuffers(__VA_ARGS__))
#define vkCmdBlitImage(...) DQ_SYNCED(vkCmdBlitImage(__VA_ARGS__))
#define vkCmdClearAttachments(...) DQ_SYNCED(vkCmdClearAttachments(__VA_ARGS__))
#define vkCmdClearColorImage(...) DQ_SYNCED(vkCmdClearColorImage(__VA_ARGS__))
#define vkCmdCopyBuffer(...) DQ_SYNCED(vkCmdCopyBuffer(__VA_ARGS__))
#define vkCmdCopyBufferToImage(...) DQ_SYNCED(vkCmdCopyBufferToImage(__VA_ARGS__))
#define vkCmdCopyImage(...) DQ_SYNCED(vkCmdCopyImage(__VA_ARGS__))
#define vkCmdCopyImageToBuffer(...) DQ_SYNCED(vkCmdCopyImageToBuffer(__VA_ARGS__))
#define vkCmdDispatch(...) DQ_SYNCED(vkCmdDispatch(__VA_ARGS__))
#define vkCmdDraw(...) DQ_SYNCED(vkCmdDraw(__VA_ARGS__))
#define vkCmdDrawIndexed(...) DQ_SYNCED(vkCmdDrawIndexed(__VA_ARGS__))
#define vkCmdFillBuffer(...) DQ_SYNCED(vkCmdFillBuffer(__VA_ARGS__))
#define vkCmdPipelineBarrier2(...) DQ_SYNCED(vkCmdPipelineBarrier2(__VA_ARGS__))
#define vkCmdPushConstants(...) DQ_SYNCED(vkCmdPushConstants(__VA_ARGS__))
#define vkCmdResetQueryPool(...) DQ_SYNCED(vkCmdResetQueryPool(__VA_ARGS__))
#define vkCmdResolveImage(...) DQ_SYNCED(vkCmdResolveImage(__VA_ARGS__))
#define vkCmdSetBlendConstants(...) DQ_SYNCED(vkCmdSetBlendConstants(__VA_ARGS__))
#define vkCmdSetCullMode(...) DQ_SYNCED(vkCmdSetCullMode(__VA_ARGS__))
#define vkCmdSetDepthBias(...) DQ_SYNCED(vkCmdSetDepthBias(__VA_ARGS__))
#define vkCmdSetDepthBiasEnable(...) DQ_SYNCED(vkCmdSetDepthBiasEnable(__VA_ARGS__))
#define vkCmdSetDepthCompareOp(...) DQ_SYNCED(vkCmdSetDepthCompareOp(__VA_ARGS__))
#define vkCmdSetDepthTestEnable(...) DQ_SYNCED(vkCmdSetDepthTestEnable(__VA_ARGS__))
#define vkCmdSetDepthWriteEnable(...) DQ_SYNCED(vkCmdSetDepthWriteEnable(__VA_ARGS__))
#define vkCmdSetFrontFace(...) DQ_SYNCED(vkCmdSetFrontFace(__VA_ARGS__))
#define vkCmdSetPrimitiveRestartEnable(...) DQ_SYNCED(vkCmdSetPrimitiveRestartEnable(__VA_ARGS__))
#define vkCmdSetPrimitiveTopology(...) DQ_SYNCED(vkCmdSetPrimitiveTopology(__VA_ARGS__))
#define vkCmdSetScissor(...) DQ_SYNCED(vkCmdSetScissor(__VA_ARGS__))
#define vkCmdSetStencilCompareMask(...) DQ_SYNCED(vkCmdSetStencilCompareMask(__VA_ARGS__))
#define vkCmdSetStencilOp(...) DQ_SYNCED(vkCmdSetStencilOp(__VA_ARGS__))
#define vkCmdSetStencilReference(...) DQ_SYNCED(vkCmdSetStencilReference(__VA_ARGS__))
#define vkCmdSetStencilTestEnable(...) DQ_SYNCED(vkCmdSetStencilTestEnable(__VA_ARGS__))
#define vkCmdSetStencilWriteMask(...) DQ_SYNCED(vkCmdSetStencilWriteMask(__VA_ARGS__))
#define vkCmdSetViewport(...) DQ_SYNCED(vkCmdSetViewport(__VA_ARGS__))
#define vkCmdWriteTimestamp2(...) DQ_SYNCED(vkCmdWriteTimestamp2(__VA_ARGS__))
#define vkUpdateDescriptorSets(...) DQ_SYNCED(vkUpdateDescriptorSets(__VA_ARGS__))
#define vkEndCommandBuffer(...) DQ_SYNCED(vkEndCommandBuffer(__VA_ARGS__))
#define vkBeginCommandBuffer(...) DQ_SYNCED(vkBeginCommandBuffer(__VA_ARGS__))
#define vkQueueSubmit2(...) DQ_SYNCED(vkQueueSubmit2(__VA_ARGS__))
#define vkResetDescriptorPool(...) DQ_SYNCED(vkResetDescriptorPool(__VA_ARGS__))
static bool dq_mode;  // (render thread) inside draw_'s recording: D_* calls are queued
static VkCommandPool dq_pool;  // (main command buffers while the recording thread runs)

static uint64_t stat_draws, stat_skipped, stat_passes, stat_dispatches, stat_wait_ns, stat_flushes, stat_feedback_copies;
static uint64_t stat_upload_bytes;
// CTOAD_VK_PROF=1: render-thread time per category in the fps log (exec = whole command lists, draw = draw(),
// sets = descriptor sets incl. cbuf copies, vtx = index scan + vertex copies, submit = vkQueueSubmit2)
static int prof = -1;
static uint64_t prof_exec, prof_draw, prof_sets, prof_vtx, prof_submit, prof_pre, prof_key, prof_dyn, prof_tex, prof_up, prof_gpu;
static VkQueryPool prof_qp;
static uint64_t cum_exec, cum_wait, cum_draws, cum_submits;  // (profiling) never reset: hitch log
static uint32_t prof_end_line[4096];  // passes ended, by the exec.c line that ended them (0: submit / present)
uint64_t prof_views_created;  // textures.c vk_image_view cache misses
uint64_t prof_up_ns = ~0ull;  // textures.c upload checks (~0: profiling off)
#define PROF_T0() uint64_t prof_t0_ = prof ? SDL_GetTicksNS() : 0
#define PROF_ADD(v) do { if (prof) v += SDL_GetTicksNS() - prof_t0_; } while (0)
static _Atomic int stat_compiles, stat_links;  // (links: pipelines made from libraries, g_vk.gpl)
static _Atomic int stat_bin_loads, stat_bin_saves, stat_bin_refused, stat_bin_absent;  // (g_vk.pbin: libraries from
// saved data / saved / data the driver refused / none saved)
// CTOAD_LOG_SHADER_TIME=<ms>: shader / pipeline build steps that took longer (where first-use hitches go)
static double shader_time_ms(void) {
    static double v = -2;
    if (v == -2) v = getenv("CTOAD_LOG_SHADER_TIME") ? atof(getenv("CTOAD_LOG_SHADER_TIME")) : -1;
    return v;
}
// (Linux) this thread's CPU time, ns: a build's own work, apart from its waits for a core
static uint64_t thread_cpu_ns(void) {
#ifdef __linux__
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#else
    return 0;
#endif
}
static __thread uint64_t t_lib_cpu0;  // (shader_lib_make: the thread's CPU time at its start)
static void shader_time_log(const char *what, uint64_t addr, uint64_t t0) {
    double lim = shader_time_ms(), ms = (plat_now_ns() - t0) / 1e6;
    if (lim >= 0 && ms >= lim) {
        bool lib = strstr(what, "library") != NULL;
        double cpu = lib && t_lib_cpu0 ? (thread_cpu_ns() - t_lib_cpu0) / 1e6 : -1;
        if (cpu >= 0) LOG("[shtime] %s %llx: %.1f ms (cpu %.1f, ram %llu MB)\n", what, (unsigned long long)addr, ms, cpu,
                          (unsigned long long)(plat_private_bytes() >> 20));
        else LOG("[shtime] %s %llx: %.1f ms (ram %llu MB)\n", what, (unsigned long long)addr, ms,
                 (unsigned long long)(plat_private_bytes() >> 20));
    }
}
static uint64_t op_counts[CMD_COUNT];
bool g_debug_frame;
static char stats_text[2048];
// CTOAD_DEBUG_EXP=1 (diagnostics, Captain Toad's white edges 2026-12-07): F8 (runtime/hle/input.c) steps through
// switches of the feedback copies and the composite one at a time, logged: 1 no feedback copies, 2 no glow composite,
// 3 no snapshot reuse, 4 a snapshot per draw, 5 depth feedback always copied, 6 feedback of the same level copied
_Atomic int g_dbg_exp;
extern _Atomic uint64_t vk_view_mismatches;  // (textures.c vk_view: a texture read as another type, black instead)
static bool log_linear(void);
void vk_collect_dead(void);

// ================================================================== submissions
// A submission = optional upload command buffer + the main one, signalling the timeline with its number.
#define SUBS 24  // (24: with early fences a frame is split after each GPU write into game memory - several submissions a frame)
typedef struct {
    VkCommandBuffer main, upload;
    bool main_begun, upload_begun, ts;  // ts: GPU timestamps written (profiling)
    uint64_t seq;
    VkDescriptorPool pools[64];
    int npools, cur_pool;
} Sub;
static Sub subs[SUBS];
static int cur_sub;
static void ss_forget(void);
static uint64_t submit_seq;  // last submitted
static pthread_mutex_t seq_lock = PTHREAD_MUTEX_INITIALIZER;
static bool in_pass;
// (direct depth reads: resolve_feedback) this pass wrote depth / stencil (draws, clears); it sampled its depth buffer
static bool pass_depth_written, pass_depth_sampled, pass_depth_written_next;
static uint64_t stat_depth_direct;  // (stats) depth reads in place
static uint64_t stat_color_direct;  // (stats) copies left out: nothing would read them (resolve_feedback)
static uint64_t stat_feedback_disjoint;  // (stats) attachments sampled at other levels / layers: no copy

uint64_t vk_completed_seq(void) {
    uint64_t v = 0;
    vkGetSemaphoreCounterValue(g_vk.dev, g_vk.timeline, &v);
    return v;
}

// (CTOAD_VK_PROF) waits on the GPU by cause: the caller names it in wait_why just before waiting
static __thread const char *wait_why;
static struct { const char *why; uint64_t ns, n; } wait_tab[12];
static pthread_mutex_t wait_tab_lock = PTHREAD_MUTEX_INITIALIZER;
static void wait_account(uint64_t ns) {
    const char *why = wait_why ? wait_why : "other";
    wait_why = NULL;
    pthread_mutex_lock(&wait_tab_lock);
    for (int i = 0; i < 12; i++)
        if (!wait_tab[i].why || wait_tab[i].why == why) { wait_tab[i].why = why; wait_tab[i].ns += ns; wait_tab[i].n++; break; }
    pthread_mutex_unlock(&wait_tab_lock);
}

static void cq_resolve_done(uint64_t done);

void vk_wait_seq(uint64_t seq) {
    if (!seq) { wait_why = NULL; return; }
    kernel_block_begin();  // (a guest thread waiting for the GPU: its core's other threads run meanwhile)
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_vk.timeline,
                              .pValues = &seq};
    uint64_t t0 = SDL_GetTicksNS();
    VkResult r = vkWaitSemaphores(g_vk.dev, &wi, 10ull * 1000000000ull);
    stat_wait_ns += SDL_GetTicksNS() - t0;
    cum_wait += SDL_GetTicksNS() - t0;
    wait_account(SDL_GetTicksNS() - t0);
    if (r == VK_TIMEOUT) LOG("[vk] GPU did not finish submission %llu within 10 s (device lost?)\n", (unsigned long long)seq);
    else if (r == VK_SUCCESS) cq_resolve_done(seq);  // (the game reads its timing counters after waiting)
    else {
        extern void vk_devlost_dump(void);
        vk_devlost_dump();
        vk_device_fault_report();
        FATAL("vkWaitSemaphores: %d (device lost)\n", r);
    }
}

uint64_t vk_pending_seq(void) { return submit_seq + 1; }

// One thread at a time in the renderer: Odyssey submits command lists, finalizes textures and presents from several
// threads at once (simpler games do it all from one), and the command buffer being recorded, the descriptor and
// view caches and the deferred-destruction list are shared - a texture finalized on a loading thread had its views
// destroyed under the list being recorded (an invalid command buffer, then device lost). Recursive: the entry points
// call each other. Waiting for the GPU (vk_wait_seq) happens outside it.
static pthread_mutex_t g_render_lock;
static void render_lock_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_render_lock, &a);
}
// The queue: submissions and presents come from the render lock's holder and from frame interpolation's presenter
// (device.c), which presents without the render lock; ImGui's font upload submits too (menu_render, first frame).
static pthread_mutex_t g_queue_lock;
static void queue_lock_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_queue_lock, &a);
}
// Asynchronous submission: the render thread hands each finished submission to a submitter thread, which makes the
// vkQueueSubmit2 call. On a handheld PC the amdgpu kernel driver takes ~4.3 ms in every submission that references the
// imported guest heap (it re-checks the 3.1 GB of user memory page by page), 45% of the render thread's time; on its
// own thread that wait overlaps the recording of the next submission. Order is kept (one queue, one thread), the
// timeline values are assigned when handed over (waiting for a value whose signal isn't submitted yet is allowed for
// timeline semaphores), and anything else using the queue (vk_queue_lock: presents, ImGui, a swapchain re-creation)
// first waits until everything handed over has been submitted. Linux by default (CTOAD_VK_ASYNC_SUBMIT=0/1).
typedef struct {
    VkCommandBufferSubmitInfo cbs[2];
    VkSemaphoreSubmitInfo sig[2], wt[2];
    uint32_t ncb, nsig, nwt;
} SubJob;
#define SQ 4
static SubJob sq[SQ];
static unsigned sq_head, sq_tail;  // (head: submitted; tail: handed over)
static pthread_mutex_t sq_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sq_cv = PTHREAD_COND_INITIALIZER, sq_done_cv = PTHREAD_COND_INITIALIZER;
static int sq_on = -1;
static __thread bool t_submitter;
static __thread int t_queue_depth;
static void queue_submit_now(const SubJob *j);

static void *submitter(void *a) {
    (void)a;
    t_submitter = true;
    for (;;) {
        pthread_mutex_lock(&sq_mx);
        while (sq_head == sq_tail) pthread_cond_wait(&sq_cv, &sq_mx);
        SubJob j = sq[sq_head % SQ];
        pthread_mutex_unlock(&sq_mx);
        queue_submit_now(&j);
        pthread_mutex_lock(&sq_mx);
        sq_head++;
        pthread_cond_broadcast(&sq_done_cv);
        pthread_mutex_unlock(&sq_mx);
    }
    return NULL;
}
static bool async_submit(void) {
    if (sq_on < 0) {
        const char *e = getenv("CTOAD_VK_ASYNC_SUBMIT");
#ifdef __linux__
        sq_on = !e || atoi(e) != 0;
#else
        sq_on = e && atoi(e) != 0;
#endif
        if (sq_on) {
            pthread_t t;
            if (pthread_create(&t, NULL, submitter, NULL)) sq_on = 0;
            else pthread_detach(t);
            LOG("[vk] submissions on their own thread: %s\n", sq_on ? "yes" : "no");
        }
    }
    return sq_on;
}
static void sq_drain(void) {  // everything handed over submitted
    if (sq_on <= 0 || t_submitter) return;
    pthread_mutex_lock(&sq_mx);
    while (sq_head != sq_tail) pthread_cond_wait(&sq_done_cv, &sq_mx);
    pthread_mutex_unlock(&sq_mx);
}

void vk_queue_lock(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, queue_lock_init);
    if (!t_queue_depth) sq_drain();  // (not while this thread holds the lock: the submitter would wait for it)
    pthread_mutex_lock(&g_queue_lock);
    t_queue_depth++;
}
void vk_queue_unlock(void) { t_queue_depth--; pthread_mutex_unlock(&g_queue_lock); }

// CTOAD_LOG_LOCKS=1 (research: what holds up a present): each hold over 0.3 ms, with the holder's role
__thread const char *g_lock_role;  // (the interpolation thread and the presenter name themselves; else "game")
static __thread int lock_depth;
static __thread uint64_t lock_t0;
static int log_locks = -1;
void vk_render_lock(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, render_lock_init);
    if (pthread_mutex_trylock(&g_render_lock) != 0) {
        kernel_block_begin();  // (busy: a guest thread lets its core's other threads run while it waits - audio on core 1)
        pthread_mutex_lock(&g_render_lock);
    }
    if (log_locks < 0) log_locks = getenv("CTOAD_LOG_LOCKS") != NULL;
    if (log_locks && lock_depth++ == 0) lock_t0 = plat_now_ns();
}
void vk_render_unlock(void) {
    if (log_locks > 0 && --lock_depth == 0) {
        uint64_t now = plat_now_ns();
        if (now - lock_t0 > 300000) LOG("[lockhold] %.3f %.3f %s\n", lock_t0 / 1e6, now / 1e6, g_lock_role ? g_lock_role : "game");
    }
    pthread_mutex_unlock(&g_render_lock);
}

// ---- the game's GPU timing counters (nvnCommandBufferReportCounter, two per frame)
// The game times its GPU work with these and drops to 30 fps when frames look slow. They used to get the host clock
// at translation time, so our command translation counted as GPU time: busy scenes (outdoors, ~400 draws) looked slow
// and the game locked itself at 30 even on fast GPUs, at any resolution. Now each counter also records a GPU
// timestamp at its place in the command stream; once that submission is done (the game waits on its fence before
// reading - on the Switch the GPU writes them too) the GPU time replaces the provisional host value, in the host
// clock's terms (offset calibrated at each resolve: a timestamp can't be later than the moment its submission is seen
// done). CTOAD_VK_COUNTER=cpu: host clock only; =frozen: one value per presented frame (test); =legacy: the host
// clock in ns instead of GPU ticks, as before (test: reproduces the locked 30).
#define CQ_MAX 64
typedef struct { VkQueryPool pool; uint32_t n; uint64_t seq; bool live; uint64_t *out[CQ_MAX]; } CounterQ;  // (live: submitted, not resolved)
static CounterQ cq[SUBS];
static pthread_mutex_t cq_lock = PTHREAD_MUTEX_INITIALIZER;
static int64_t cq_offset;  // host ns - GPU ns (the smallest seen)
// Counter timestamps are in the Switch GPU's ticks (614.4 MHz): the game converts the difference to ns itself
// (x 625 / 384). Writing ns made every GPU time look 1.63x as long.
static uint64_t ns_to_gpu_ticks(uint64_t ns) { return (uint64_t)((unsigned __int128)ns * 384 / 625); }
static bool cq_calibrated;
static int counter_mode = -1;  // 0 cpu, 1 frozen, 2 gpu
static uint64_t stat_counters_gpu;

static int vk_counter_mode(void) {
    if (counter_mode < 0) {
        const char *e = getenv("CTOAD_VK_COUNTER");
        counter_mode = e && !strcmp(e, "cpu") ? 0 : e && !strcmp(e, "frozen") ? 1 : e && !strcmp(e, "legacy") ? 3 : 2;
        if (counter_mode == 2 && !g_vk.props.limits.timestampComputeAndGraphics) counter_mode = 0;
    }
    return counter_mode;
}

// ---- frame pacing: the game's own 30 fps mode when we can't hold 60
// The game advances its world one fixed step per frame in its 60 fps mode, and two steps per frame in its 30 fps mode
// (measured: Link walks twice as far per frame there) - so a 60-mode frame that takes 20 ms plays in slow motion, while
// the 30 mode plays at full speed. The game picks its mode from these counters (GPU time per frame), as on the Switch;
// but our frames can be slow for reasons its GPU time doesn't show (command translation, a slower CPU). So each
// presented frame's busy time is measured (present to present, minus the time the presenting thread was blocked in
// kernel waits and sleeps: idle - the game waits for vsync through its own threads); when
// frames don't fit 60 (12 of the last 60 over 16.2 ms), the counters report a frame of at least PACE_SLOW_NS: the game
// takes its 30 fps mode, at full speed. Back to the real times after 2 s with headroom (busy under 13 ms on average,
// at most 2 of the last 60 frames over). The game itself also tries 60 again now and then.
// CTOAD_PACE=0: off.
#define PACE_SLOW_NS 20000000ull
extern __thread uint64_t g_blocked_ns;  // kernel.c: this thread's time blocked in waits / sleeps
static bool pace_slow;
static uint64_t stat_pace_over;

// (Measured and counted only: CTOAD_LOG_PACE, the stats. Moving the GPU timestamps so that the game picks a 30 fps
// mode - pace_slow - was for Link's Awakening; Odyssey reads those timers for its dynamic resolution.)
void vk_pace_frame(void) {
    static uint64_t last, last_wait;
    uint64_t now = plat_now_ns(), w = g_blocked_ns;
    uint64_t p = now - last, wt = w - last_wait;
    bool first = !last;
    last = now, last_wait = w;
    if (first || p > 100000000ull) return;  // (loading, a hitch: not a pace)
    double busy = (p > wt ? p - wt : 0) / 1e6;
    static int log = -1;  // CTOAD_LOG_PACE=1: each frame's period, vsync wait and busy time
    if (log < 0) log = getenv("CTOAD_LOG_PACE") != NULL;
    if (log) LOG("[pace] period %.2f blocked %.2f busy %.2f ms\n", p / 1e6, wt / 1e6, busy);
    stat_pace_over += busy > 16.2;
}

// a pair's end counter (the 16 bytes after its start) is at least PACE_SLOW_NS after it while pace_slow
static uint64_t pace_end_counter(const uint64_t *start_entry, const uint64_t *entry, uint64_t value) {
    if (!pace_slow || !start_entry || (const uint8_t *)entry - (const uint8_t *)start_entry != 16) return value;
    uint64_t min = start_entry[1] + ns_to_gpu_ticks(PACE_SLOW_NS);
    return value < min ? min : value;
}

// The last GPU time of the game's counter pair (start, end 16 bytes after it), in Switch GPU ticks: the end counter's
// provisional value is its start plus this. With early fences (Linux) the game reads its counters before the GPU has
// run the frame - it used to get the host clock at translation, so the render thread's translation time (most of a
// frame on a handheld PC) looked like GPU time, and the game's dynamic resolution sat at its minimum (960x540 of its
// 1600x900) with the GPU a third busy. Now it reads the previous frame's real GPU time until this one's is known.
// That time is the GPU's busy time: early fences split a frame into several submissions, and the GPU sits idle between
// them while the render thread translates the next part - counting those gaps made a fast camera turn (new things to
// translate) look like heavy GPU work, and the game lowered its resolution (#51: blocky picture while turning, with the
// GPU far from busy). Each submission has begin / end timestamps (CQ_MAX, CQ_MAX + 1 in its counter pool); the gaps
// between submissions add up in cq_idle_ns, and a counter's busy clock is its GPU time minus the gaps before it.
// CTOAD_VK_COUNTER_GAPS=1: count the gaps again (as 0.2.11).
static uint64_t cq_pair_ticks;
static int64_t cq_idle_ns, cq_last_end_ns;
static int cq_gaps = -1;
// The pair's start is the counter 16 bytes before its end - not the counter written just before it: Odyssey writes a
// third one in between (start, another at a fixed address, end). The last few counters, in the order written / resolved.
typedef struct { uint64_t *out; uint64_t v, b; } CqRecent;  // (v: the value written, b: its busy clock)
static CqRecent cq_res_recent[4], cq_tr_recent[4];
static const CqRecent *cq_start_of(const CqRecent *r, const uint64_t *end) {
    for (int i = 0; i < 4; i++) if (r[i].out && (const uint8_t *)end - (const uint8_t *)r[i].out == 16) return &r[i];
    return NULL;
}
static void cq_remember(CqRecent *r, uint64_t *out, uint64_t v) { memmove(r + 1, r, 3 * sizeof *r); r[0] = (CqRecent){out, v, v}; }
// (cq_lock held) a counter resolved at GPU time v with busy clock b: returns the value the game reads - a pair's end is
// its start's value + the busy time between them (the game may also read them after they're resolved)
static uint64_t cq_note_resolved(uint64_t *out, uint64_t v, uint64_t b) {
    const CqRecent *st0 = cq_start_of(cq_res_recent, out);
    if (st0 && b > st0->b && b - st0->b < 614400000ull) {
        cq_pair_ticks = b - st0->b;
        uint64_t e = st0->v + cq_pair_ticks;  // (never before a counter written between them: Odyssey writes a third)
        for (const CqRecent *r = cq_res_recent; r < st0; r++) if (r->v > e) e = r->v;
        if (!cq_gaps && e < v) v = e;
    }
    memmove(cq_res_recent + 1, cq_res_recent, 3 * sizeof *cq_res_recent);
    cq_res_recent[0] = (CqRecent){out, v, b};
    return v;
}

static void cq_resolve(int i) {  // (cq_lock held) submission slot i is done: its counters get their GPU times
    CounterQ *q = &cq[i];
    if (!q->live) return;
    q->live = false;
    double per = g_vk.props.limits.timestampPeriod;
    if (cq_gaps < 0) { const char *e = getenv("CTOAD_VK_COUNTER_GAPS"); cq_gaps = e && atoi(e) != 0; }
    uint64_t be[2];  // (the submission's begin / end; VK_NOT_READY if it had no end timestamp: no gap accounting)
    if (!cq_gaps && vkGetQueryPoolResults(g_vk.dev, q->pool, CQ_MAX, 2, sizeof be, be, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        int64_t b0 = (int64_t)((double)be[0] * per), b1 = (int64_t)((double)be[1] * per);
        if (cq_last_end_ns && b0 > cq_last_end_ns && b0 - cq_last_end_ns < 1000000000ll) cq_idle_ns += b0 - cq_last_end_ns;
        if (b1 > cq_last_end_ns) cq_last_end_ns = b1;
    }
    if (!q->n) return;
    uint64_t t[CQ_MAX];
    if (vkGetQueryPoolResults(g_vk.dev, q->pool, 0, q->n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        int64_t cand = (int64_t)plat_now_ns() - (int64_t)((double)t[q->n - 1] * per);
        if (!cq_calibrated || cand < cq_offset) cq_offset = cand, cq_calibrated = true;
        static int log = -1;  // CTOAD_LOG_COUNTER=1: the host (provisional) and GPU times of each counter
        if (log < 0) log = getenv("CTOAD_LOG_COUNTER") != NULL;
        for (uint32_t k = 0; k < q->n; k++) {
            int64_t ns = (int64_t)((double)t[k] * per);
            uint64_t gpu = ns_to_gpu_ticks((uint64_t)(ns + cq_offset));
            if (log) LOG("[counter] seq %llu #%u at %llx host %.3f gpu %.3f ms idle %.3f ms\n", (unsigned long long)q->seq, k,
                         (unsigned long long)(uintptr_t)q->out[k], q->out[k][1] * 625.0 / 384 / 1e6, gpu * 625.0 / 384 / 1e6,
                         cq_idle_ns / 1e6);
            uint64_t busy = ns_to_gpu_ticks((uint64_t)(ns - cq_idle_ns + (1ll << 50)));  // (only differences count)
            q->out[k][1] = pace_end_counter(k ? q->out[k - 1] : NULL, q->out[k], cq_note_resolved(q->out[k], gpu, busy));
        }
        stat_counters_gpu += q->n;
    }
    q->n = 0;
}

static void cq_resolve_done(uint64_t done) {  // every slot whose submission is done, oldest first (the gaps add up in order)
    pthread_mutex_lock(&cq_lock);
    for (;;) {
        int best = -1;
        for (int i = 0; i < SUBS; i++)
            if (cq[i].live && cq[i].seq <= done && (best < 0 || cq[i].seq < cq[best].seq)) best = i;
        if (best < 0) break;
        cq_resolve(best);
    }
    pthread_mutex_unlock(&cq_lock);
}

static Sub *sub(void) {
    Sub *s = &subs[cur_sub];
    if (s->seq != submit_seq + 1) {  // slot reused: its previous submission must be done
        wait_why = "ring slot";
        vk_wait_seq(s->seq);
        cq_resolve_done(s->seq);
        if (s->ts) {  // (profiling) GPU time of that submission
            uint64_t t[2];
            if (vkGetQueryPoolResults(g_vk.dev, prof_qp, (uint32_t)cur_sub * 2, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] > t[0]) {
                prof_gpu += (uint64_t)((double)(t[1] - t[0]) * g_vk.props.limits.timestampPeriod);
            }
            s->ts = false;
        }
        for (int i = 0; i < s->npools; i++) vkResetDescriptorPool(g_vk.dev, s->pools[i], 0);
        s->cur_pool = 0;
        s->seq = submit_seq + 1;
        s->main_begun = s->upload_begun = false;
    }
    return s;
}

static void begin_cb_in(VkCommandBuffer *cb, bool *begun, VkCommandPool pool) {
    if (*begun) return;
    if (!*cb) {
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &ai, cb));
    }
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_CHECK(vkBeginCommandBuffer(*cb, &bi));
    *begun = true;
}
static void begin_cb(VkCommandBuffer *cb, bool *begun) { begin_cb_in(cb, begun, g_vk.pool); }

static void gp_mark(VkCommandBuffer cb, const char *fmt, ...);
static bool dq_enabled(void);
static VkCommandBuffer vk_cmd_raw(void);
// "Faster arrival" / arrival_barriers (settings.ini): a stage's lighting set-up as it appears draws a mip chain
// of a 3D texture / cube map one slice or face per pass (~1,100 passes of 32x32 or 128x128), and every pass began with a
// full barrier - the GPU drained after each, ~0.03 ms each, most of that frame's ~40 ms. Passes into the same image's
// same level, which read only the levels above it (resolve_feedback's level views), need no barrier between them: the
// chain below. Any other command recorded outside a pass (a copy, dispatch, upload, clear) ends the chain, so the next
// pass gets its barrier again. CTOAD_ARRIVAL_BARRIERS=0: off.
static bool chain_valid, chain_skip_barrier;
static NvnTexture *chain_t;
static uint32_t chain_level;
static int chain_guard;  // (begin_pass's own vk_cmd: not "another command")
VkCommandBuffer vk_cmd(void) {
    if (!in_pass && !chain_guard) chain_valid = false, chain_skip_barrier = false;
    dq_sync();
    return vk_cmd_raw();
}
static bool arrival_barriers(void) {
    static int env = -2;
    if (env == -2) { const char *e = getenv("CTOAD_ARRIVAL_BARRIERS"); env = e ? atoi(e) != 0 : -1; }
    return env >= 0 ? env : g_settings.fast_arrival && g_settings.arrival_barriers;
}
static VkCommandBuffer vk_cmd_raw(void) {  // (draw_: no wait for the recording thread)
    Sub *s = sub();
    if (!s->main_begun) {
        begin_cb_in(&s->main, &s->main_begun, dq_enabled() ? dq_pool : g_vk.pool);
        ss_forget();  // (a new command buffer starts with no state)
        if (vk_counter_mode() == 2) {  // this slot's timing counter queries (reset outside any render pass)
            CounterQ *q = &cq[cur_sub];
            if (!q->pool) {
                VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                            .queryCount = CQ_MAX + 2};  // (+ the submission's begin / end)
                if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &q->pool) != VK_SUCCESS) q->pool = VK_NULL_HANDLE;
            }
            pthread_mutex_lock(&cq_lock);
            q->n = 0;  // (resolved when the slot was freed: sub())
            q->seq = s->seq;
            q->live = q->pool != VK_NULL_HANDLE;
            pthread_mutex_unlock(&cq_lock);
            if (q->pool) {
                vkCmdResetQueryPool(s->main, q->pool, 0, CQ_MAX + 2);
                vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_NONE, q->pool, CQ_MAX);  // (busy time: cq_resolve)
            }
        }
        gp_mark(s->main, "(submission start; includes GPU idle before it)");
        if (prof && prof_qp) {
            vkCmdResetQueryPool(s->main, prof_qp, (uint32_t)cur_sub * 2, 2);
            vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_NONE, prof_qp, (uint32_t)cur_sub * 2);
            s->ts = true;
        }
    }
    return s->main;
}

uint64_t g_upload_n;  // (render thread) upload commands asked for: textures.c vk_tex notes what it uploaded
VkCommandBuffer vk_upload_cmd(void) {
    g_upload_n++;
    Sub *s = sub();
    if (!s->upload_begun) {
        begin_cb(&s->upload, &s->upload_begun);
        // after everything submitted before it: a submission's commands may start while the previous one's still run,
        // and these copies overwrite what those may read (textures being replaced, vertex cache pages)
        vk_full_barrier(s->upload);
        vk_checkpoint(s->upload, "upload command buffer of submission %llu", (unsigned long long)vk_pending_seq());
    }
    return s->upload;
}

void vk_full_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}

static void ring_retire(void);
void vc_flush(void);

// ---- CTOAD_GPUPROF_AT=<frame>: GPU time per pass / dispatch / copy of that frame, logged as "[gpuprof]".
// A timestamp (ALL_COMMANDS: after everything before it) at each mark; a row = the work since the previous mark.
bool g_gpuprof_frame;
#define GP_MAX 8192  // (marks a frame: a stage's first frame has ~5,000 draws)
static VkQueryPool gp_qp;
static int gp_n;
static char gp_label[GP_MAX][112];
static uint32_t gp_draws[GP_MAX];
// CTOAD_VK_DEVLOST_TRACE=1: the last 64 GPU operations, dumped on device loss (with CTOAD_SYNC_SUBMIT=1 the
// dump ends with the command list that faulted).
static char dl_ring[64][128];
static unsigned dl_n;
static int dl_on = -1;
static void dl_note(const char *fmt, ...) {
    if (dl_on < 0) dl_on = getenv("CTOAD_VK_DEVLOST_TRACE") ? atoi(getenv("CTOAD_VK_DEVLOST_TRACE")) : 0;
    if (!dl_on) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(dl_ring[dl_n++ & 63], sizeof dl_ring[0], fmt, ap);
    va_end(ap);
}
void vk_dl_note_upload(void *img, uint32_t w, uint32_t h, uint32_t lv) { dl_note("  upload %p %ux%u lv%u", img, w, h, lv); }

// CTOAD_VK_CHECKPOINTS=1 (NVIDIA, VK_NV_device_diagnostic_checkpoints): a named marker before each draw / dispatch /
// copy; after a device loss the queue reports the last markers each pipeline stage reached - the faulting command.
static char cp_desc[16384][128];
static uint64_t cp_n;
void vk_checkpoint(VkCommandBuffer cb, const char *fmt, ...) {
    dq_sync();
    if (!g_vk.checkpoints) return;
    static PFN_vkCmdSetCheckpointNV set;
    if (!set) set = (PFN_vkCmdSetCheckpointNV)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetCheckpointNV");
    if (!set) return;
    uint64_t id = ++cp_n;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(cp_desc[id & 16383], sizeof cp_desc[0], fmt, ap);
    va_end(ap);
    set(cb, (const void *)(uintptr_t)id);
}
void vk_checkpoints_report(void) {
    if (!g_vk.checkpoints) return;
    PFN_vkGetQueueCheckpointDataNV get = (PFN_vkGetQueueCheckpointDataNV)vkGetDeviceProcAddr(g_vk.dev, "vkGetQueueCheckpointDataNV");
    if (!get) return;
    uint32_t n = 0;
    get(g_vk.queue, &n, NULL);
    VkCheckpointDataNV *d = calloc(n ? n : 1, sizeof *d);
    for (uint32_t i = 0; i < n; i++) d[i].sType = VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV;
    get(g_vk.queue, &n, d);
    LOG("[vk] device lost: last checkpoints reached (%u, of %llu recorded):\n", n, (unsigned long long)cp_n);
    for (uint32_t i = 0; i < n; i++) {
        uint64_t m = (uint64_t)(uintptr_t)d[i].pCheckpointMarker;
        LOG("[vk]   stage %#x: #%llu %s\n", (unsigned)d[i].stage, (unsigned long long)m,
            m && m + 16384 > cp_n ? cp_desc[m & 16383] : "(too old)");
    }
    // the commands in flight (between the earliest and latest stage reached) and the next ones recorded
    uint64_t last = 0, first = UINT64_MAX;
    for (uint32_t i = 0; i < n; i++) {
        uint64_t m = (uint64_t)(uintptr_t)d[i].pCheckpointMarker;
        if (m > last) last = m;
        if (m && m < first) first = m;
    }
    for (uint64_t m = first + 1; first != UINT64_MAX && m < last && m + 16384 > cp_n; m++)
        LOG("[vk]   in flight: #%llu %s\n", (unsigned long long)m, cp_desc[m & 16383]);
    for (uint64_t m = last + 1; m <= cp_n && m <= last + 6; m++) LOG("[vk]   next: #%llu %s\n", (unsigned long long)m, cp_desc[m & 16383]);
    free(d);
}
void vk_devlost_dump(void) {
    if (!dl_on) return;
    LOG("[vk] last GPU operations before the device loss (oldest first):\n");
    for (unsigned i = dl_n > 64 ? dl_n - 64 : 0; i < dl_n; i++) LOG("[vk]   %s\n", dl_ring[i & 63]);
}
static void gp_mark(VkCommandBuffer cb, const char *fmt, ...) {
    if (!g_gpuprof_frame || gp_n >= GP_MAX - 1) return;
    if (!gp_qp) {
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = GP_MAX};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &gp_qp) != VK_SUCCESS) { g_gpuprof_frame = false; return; }
    }
    if (!gp_n) vkCmdResetQueryPool(cb, gp_qp, 0, GP_MAX);
    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, gp_qp, (uint32_t)gp_n);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(gp_label[gp_n], sizeof gp_label[0], fmt, ap);
    va_end(ap);
    gp_draws[gp_n] = 0;
    gp_n++;
}
void renderer_flush(void);
void vk_gpuprof_report(void) {
    if (!gp_n) return;
    renderer_flush();
    static uint64_t t[GP_MAX];
    if (vkGetQueryPoolResults(g_vk.dev, gp_qp, 0, (uint32_t)gp_n, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
        double per = g_vk.props.limits.timestampPeriod / 1e6, total = (t[gp_n - 1] - t[0]) * per;
        LOG("[gpuprof] %d marks, %.2f ms first to last (rows: the work after each mark, until the next)\n", gp_n, total);
        for (int i = 0; i + 1 < gp_n; i++) {
            double ms = (t[i + 1] - t[i]) * per;
            LOG("[gpuprof] %6.3f ms %5.1f%%  %s%s", ms, 100 * ms / (total > 0 ? total : 1), gp_label[i], gp_draws[i] ? "" : "\n");
            if (gp_draws[i]) LOG(", %u draws\n", gp_draws[i]);
        }
    }
    gp_n = 0;
}

static int sub_passes;  // (passes begun since the last submission: arrival_submit, below)

// Submit the pending work (if any). wait/signal: binary semaphores for presentation (may be null).
static void queue_submit_now(const SubJob *j) {
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = j->ncb, .pCommandBufferInfos = j->cbs,
                        .signalSemaphoreInfoCount = j->nsig, .pSignalSemaphoreInfos = j->sig,
                        .waitSemaphoreInfoCount = j->nwt, .pWaitSemaphoreInfos = j->wt};
    vk_queue_lock();
    // (the call alone, not the wait for the lock: a present in fullscreen holds it ~5 ms, and counting that made the
    // split guard - split_if_pending - think submissions were expensive and turn early fences' splits off)
    uint64_t t0 = plat_now_ns();
    VkResult sr = vkQueueSubmit2(g_vk.queue, 1, &si, VK_NULL_HANDLE);
    uint64_t d = plat_now_ns() - t0;
    vk_queue_unlock();
    extern _Atomic uint64_t g_submit_ns;  // (how long a submission takes: split_if_pending)
    uint64_t old = atomic_load(&g_submit_ns);
    atomic_store(&g_submit_ns, old ? (old * 7 + d) / 8 : d);
    if (sr == VK_ERROR_DEVICE_LOST) vk_devlost_dump();
    VK_CHECK(sr);
}

void vk_submit_extra(VkSemaphore wait, VkSemaphore signal, VkCommandBuffer extra) {
    (void)extra;
    vk_end_pass();
    Sub *s = sub();
    if (!s->main_begun && !s->upload_begun && !wait && !signal) return;
    VkCommandBufferSubmitInfo cbs[2];
    int n = 0;
    { extern void paint_copy_at_submit(void); paint_copy_at_submit(); }  // (a paint map written in it: copied out here)
    vc_flush();
    if (s->upload_begun) {
        vk_full_barrier(s->upload);  // uploads complete before anything in the main buffer reads them
        VK_CHECK(vkEndCommandBuffer(s->upload));
        cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->upload};
    }
    vk_cmd();  // (an empty main buffer still carries the semaphores)
    if (s->ts) vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, prof_qp, (uint32_t)cur_sub * 2 + 1);
    if (cq[cur_sub].live) vkCmdWriteTimestamp2(s->main, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, cq[cur_sub].pool, CQ_MAX + 1);
    VK_CHECK(vkEndCommandBuffer(s->main));
    cbs[n++] = (VkCommandBufferSubmitInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->main};
    SubJob j = {.ncb = (uint32_t)n, .nsig = signal ? 2 : 1, .nwt = wait ? 1 : 0};
    for (int i = 0; i < n; i++) j.cbs[i] = cbs[i];
    j.sig[0] = (VkSemaphoreSubmitInfo){.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_vk.timeline,
                                       .value = submit_seq + 1, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    j.sig[1] = (VkSemaphoreSubmitInfo){.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = signal,
                                       .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    j.wt[0] = (VkSemaphoreSubmitInfo){.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = wait,
                                      .stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT};
    {   // (compute queue) what it ran meanwhile, before this submission's work (its draws read the results)
        extern uint64_t cq_wait_value(void);
        uint64_t cv = cq_wait_value();
        if (cv) j.wt[j.nwt++] = (VkSemaphoreSubmitInfo){.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_vk.ctimeline,
                                                       .value = cv, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    }
    {
        PROF_T0();
        dl_note("submit %llu", (unsigned long long)submit_seq + 1);
        if (async_submit()) {
            pthread_mutex_lock(&sq_mx);
            while (sq_tail - sq_head >= SQ) pthread_cond_wait(&sq_done_cv, &sq_mx);
            sq[sq_tail % SQ] = j;
            sq_tail++;
            pthread_cond_signal(&sq_cv);
            pthread_mutex_unlock(&sq_mx);
        } else {
            queue_submit_now(&j);
        }
        PROF_ADD(prof_submit);
    }
    pthread_mutex_lock(&seq_lock);
    submit_seq++;
    pthread_mutex_unlock(&seq_lock);
    cur_sub = (cur_sub + 1) % SUBS;
    sub_passes = 0;
    stat_flushes++;
    cum_submits++;
    ring_retire();
    vk_collect_dead();
}

void renderer_submit(void) {
    vk_render_lock();
    vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
    vk_render_unlock();
}

void renderer_flush(void) {
    renderer_submit();
    if (!wait_why) wait_why = "flush";
    vk_wait_seq(submit_seq);
}

void renderer_sync(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    wait_why = "QueueFinish / sync all";
    vk_wait_seq(s);
}

// The last submission in which the GPU writes game memory (shader stores, compute results copied back, linear targets
// written back): a fence's nvnSyncWait waits for the GPU up to there only (nvn/objects.c, CTOAD_SYNC_EARLY).
static _Atomic uint64_t g_guest_write_seq;
uint64_t renderer_fence_seq(void);
// Linux (with early fences): the submission is ended right after such a write - after the dispatch, or at the end of the
// draw's pass - so the GPU runs the write early and a fence's wait for it doesn't wait for the rest of the frame.
static bool g_split_pending;
// "Faster arrival" / arrival_submit (settings.ini): a frame with many passes is handed to the GPU in parts. A
// kingdom's first frame has ~1,300 passes (its lighting set-up) and ~4,900 draws: the GPU waited ~30-40 ms for all of
// them to be recorded, then needed ~40 ms itself - one after the other. Ended every SPLIT_PASSES passes (normal frames
// have ~90), the GPU runs the first parts while the rest is recorded (split_if_pending: at most 8 a frame, none while a
// submission costs over a millisecond). CTOAD_ARRIVAL_SUBMIT=0: off; =<n>: every n passes.
#define SPLIT_PASSES 150
static int arrival_submit_every(void) {
    static int env = -2;
    if (env == -2) { const char *e = getenv("CTOAD_ARRIVAL_SUBMIT"); env = e ? (atoi(e) > 1 ? atoi(e) : atoi(e) ? SPLIT_PASSES : 0) : -1; }
    if (env >= 0) return env;
    return g_settings.fast_arrival && g_settings.arrival_submit ? SPLIT_PASSES : 0;
}
static bool split_on_write(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("CTOAD_SYNC_EARLY");
#ifdef __linux__
        on = !e || atoi(e) != 0;
#else
        on = e && atoi(e) != 0;
#endif
    }
    return on;
}
uint64_t prof_gw[5];  // (stats) GPU writes to game memory: linear targets, compute copy-back, compute / vertex / fragment stores
static void vk_note_guest_write_k(int k) {
    prof_gw[k]++;
    atomic_store(&g_guest_write_seq, renderer_fence_seq());
    if (split_on_write()) g_split_pending = true;
}
void vk_submit_extra(VkSemaphore wait, VkSemaphore signal, VkCommandBuffer extra);
// At most eight extra submissions a frame, and none while a submission costs over a millisecond: on a handheld PC
// whose game heap isn't in huge pages each submission takes the kernel ~3 ms (it re-checks the imported heap page by
// page), and a screen with ~23 compute writes a frame (the map) fell to 10 FPS split after each one.
_Atomic uint64_t g_submit_ns;
uint64_t prof_splits, prof_splits_skipped;  // (stats)
static void split_if_pending(void) {
    if (!g_split_pending || in_pass) return;
    g_split_pending = false;
    extern uint64_t vk_frame_counter(void);
    static uint64_t frame;
    static int n;
    if (vk_frame_counter() != frame) frame = vk_frame_counter(), n = 0;
    extern uint64_t prof_splits, prof_splits_skipped;
    if (n >= 8 || atomic_load(&g_submit_ns) > 1000000) { prof_splits_skipped++; return; }
    prof_splits++;
    n++;
    vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
}
uint64_t renderer_guest_write_seq(void) { return atomic_load(&g_guest_write_seq); }
// (rqueue.c rq_ask) the last of the queued items that may write a paint map - a list that draws, clears or copies
// into one, with the lists it calls, or CPU edits handed back - 0 if none. A texture counts by its storage, not by
// its object (the game has several objects on one storage).
static bool paint_tex_is(const NvnTexture *t);
static bool paint_list_writes(uint64_t handle, int depth, bool *target) {
    uint64_t p = (uint64_t)(uintptr_t)cmd_list(handle);
    bool w = *target;  // (the colour target carried over from the item before is one: draws may follow)
    for (int guard = 0; p && guard < 10000000; guard++) {
        CmdRec *r = (CmdRec *)(uintptr_t)p;
        const void *x = r->extra;
        switch (r->op) {
        case CMD_END: return w;
        case CMD_JUMP: p = r->x[0]; continue;
        case CMD_CALL: {
            const uint64_t *h = x;
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) w |= paint_list_writes(h[i], depth + 1, target);
            break;
        }
        case CMD_SET_RENDER_TARGETS: {
            const struct { uint64_t tex[8]; } *rt = x;
            int n = (int)r->x[0] > 8 ? 8 : (int)r->x[0];
            *target = false;
            for (int i = 0; i < n; i++) *target |= paint_tex_is((const NvnTexture *)(uintptr_t)rt->tex[i]);
            w |= *target;
            break;
        }
        case CMD_CLEAR_TEXTURE: { const struct { uint64_t tex; } *ct = x; w |= paint_tex_is((const NvnTexture *)(uintptr_t)ct->tex); break; }
        case CMD_COPY_BUFFER_TO_TEXTURE: { const struct { uint64_t tex; } *t = x; w |= paint_tex_is((const NvnTexture *)(uintptr_t)t->tex); break; }
        default: break;
        }
        p += r->size;
    }
    return w;
}
// A paint map was drawn into (textures.c renderer_mark_gpu_owned): the submission is ended after that pass, so the
// map and its copy (paint_copy_at_submit) are done on the GPU early instead of with the whole frame. On a handheld PC
// the game's next read waited ~5 ms for that frame-long submission, ~40 times a second, in the Wooded Kingdom's
// poison (the owner's recording: 28-61 FPS; a locked 60 with the readback off). CTOAD_PAINT_SPLIT=0: off.
void vk_paint_map_written(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CTOAD_PAINT_SPLIT"); on = !e || atoi(e) != 0; }
    if (on) g_split_pending = true;
}

// ---- Guarded compute writes (Linux, with early fences; CTOAD_GPU_WRITE_GUARD=0: off)
// A compute dispatch whose stores go back into game memory through known ranges (the gfast copy-back) doesn't make the
// next fence wait for the GPU. Its ranges are recorded here (render thread); the fence's nvnSyncWait protects their
// pages (PROT_NONE) instead of waiting, and a thread touching one waits for the GPU there (renderer_guard_fault, from
// the crash handler) - so the game sees the GPU's results whenever it reads them, and its own writes land after the
// copy-back, as with the wait, while a frame that never touches them (the first Cap Kingdom visit: ~21 small dispatches
// a frame, 46-49 FPS on a handheld PC with the wait) goes on at once. The fence ends the submission holding such writes
// (renderer_fence_point), so a thread's wait never depends on work not yet handed to the GPU.
typedef struct { uint64_t lo, hi, seq, cseq; } GwRange;  // (seq: graphics submission; cseq: compute queue's)
#define GW_RING 4096
static GwRange gw_ring[GW_RING];
static _Atomic uint64_t gw_head;    // ranges recorded (render thread)
static bool gw_unsubmitted;         // (render thread) ranges in the submission being recorded
uint64_t prof_gw_tracked, prof_gw_fence_split, prof_gw_fence_wait, prof_gw_faults, prof_gw_rt_faults, prof_gw_prot;
uint64_t prof_gw_wait_ns, prof_gw_wait_max;  // (stats) threads' waits for the GPU on a guarded page
uint64_t prof_gw_steps;  // (stats) faults next to the GPU's results, stepped over without a wait (Linux)
uint64_t prof_gw_hit_writes;  // (stats) of the waiting faults: writes (the rest read)
static bool gmem_placed;  // (below: the heap is the GPU's own memory, VK_EXT_map_memory_placed)
static bool gw_guard_on(void) {
#ifdef __linux__
    // (only with the placed heap: protecting pages of a user-pointer import makes the driver re-check the heap)
    static int on = -1;
    if (on < 0) { const char *e = getenv("CTOAD_GPU_WRITE_GUARD"); on = split_on_write() && (!e || !*e || atoi(e) != 0); }
    return on && gmem_placed;
#else
    return false;
#endif
}
static uint64_t g_gfx_gw_seq;  // (render thread) the last graphics submission with a guarded write
static void gw_record(uint64_t lo, uint64_t hi, uint64_t cseq) {  // (render thread) guest addresses [lo, hi); cseq: compute queue's
    uint64_t h = atomic_load(&gw_head);
    gw_ring[h % GW_RING] = (GwRange){lo, hi, cseq ? 0 : renderer_fence_seq(), cseq};
    atomic_store(&gw_head, h + 1);
    if (!cseq) gw_unsubmitted = true, g_gfx_gw_seq = renderer_fence_seq();  // (the compute queue's: submitted at once)
    prof_gw_tracked++;
}
// (render thread, at a fence) where the game's view of the ranges ends; false: they couldn't be handed to the GPU here
// (a pass is open) - the fence then waits for the GPU as before
bool renderer_fence_point(uint64_t *mark) {
    *mark = atomic_load(&gw_head);
    if (!gw_unsubmitted) return true;
    if (in_pass) { prof_gw_fence_wait++; return false; }
    vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
    gw_unsubmitted = false;
    prof_gw_fence_split++;
    return true;
}

#ifdef __linux__
#include <sys/mman.h>
#define GW_PAGE 4096ull
#define GW_MAX 512
static struct { uint64_t lo, hi, seq, cseq; } gw_tab[GW_MAX];  // protected pages [lo, hi), the submissions writing them
static int gw_n;
// The exact ranges the GPU writes on those pages: a fault outside all of them (the game writing next to the results -
// its next frame's inputs, on the same 4 KB page) needs no wait. Its page is opened for that one instruction (single
// step, platform/linux.c) and closed again; a fault inside one waits for the GPU, as before. (Measured at 7 W on a
// handheld PC before: ~1 such fault a frame, 400-500 ms of waits per 2 s, single waits up to 18 ms.)
#define GW_EX 2048
static struct { uint64_t lo, hi, seq, cseq; } gw_ex[GW_EX];
static int gw_nex;
static pthread_mutex_t gw_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t gw_taken;  // (gw_lock) ranges the game has protected or skipped
static void gw_open(int i) {  // (gw_lock)
    mprotect((void *)(uintptr_t)gw_tab[i].lo, gw_tab[i].hi - gw_tab[i].lo, PROT_READ | PROT_WRITE);
    gw_tab[i] = gw_tab[--gw_n];
}
uint64_t vk_cq_completed(void);
uint64_t vk_cq_last(void);
static void gw_sweep_locked(uint64_t done, uint64_t cdone) {
    for (int i = 0; i < gw_n;)
        if (gw_tab[i].seq <= done && gw_tab[i].cseq <= cdone) gw_open(i);
        else i++;
    for (int i = 0; i < gw_nex;)
        if (gw_ex[i].seq <= done && gw_ex[i].cseq <= cdone) gw_ex[i] = gw_ex[--gw_nex];
        else i++;
}
// A plain GPU wait (no core-gate release: called from a fault handler in the middle of game code)
static void gw_wait_gpu(uint64_t seq) {
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_vk.timeline,
                              .pValues = &seq};
    if (vkWaitSemaphores(g_vk.dev, &wi, 5ull * 1000000000ull) != VK_SUCCESS)
        LOG("[vk] guarded write: GPU submission %llu not done in 5 s\n", (unsigned long long)seq);
}
static void gw_wait_cq(uint64_t cseq) {  // (the same, on the compute queue)
    if (!cseq || !g_vk.ctimeline) return;
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_vk.ctimeline,
                              .pValues = &cseq};
    if (vkWaitSemaphores(g_vk.dev, &wi, 5ull * 1000000000ull) != VK_SUCCESS)
        LOG("[vk] guarded write: compute submission %llu not done in 5 s\n", (unsigned long long)cseq);
}
// (game thread, nvnSyncWait) protect the ranges recorded up to the fence's mark; returns the submission to wait for
// instead when they can't all be guarded (0: none)
uint64_t renderer_guard_fence(uint64_t mark, bool protect) {
    if (!gw_guard_on()) return 0;
    if (!protect) {  // (not handed to the GPU yet: the newest of them is waited for, as without the guard)
        uint64_t wait = 0, cwait = 0;
        pthread_mutex_lock(&gw_lock);
        for (; gw_taken < mark; gw_taken++) {
            if (gw_ring[gw_taken % GW_RING].seq > wait) wait = gw_ring[gw_taken % GW_RING].seq;
            if (gw_ring[gw_taken % GW_RING].cseq > cwait) cwait = gw_ring[gw_taken % GW_RING].cseq;
        }
        pthread_mutex_unlock(&gw_lock);
        gw_wait_cq(cwait);
        return wait;
    }
    uint64_t wait = 0, cwait = 0, done = vk_completed_seq(), cdone = vk_cq_completed();
    pthread_mutex_lock(&gw_lock);
    gw_sweep_locked(done, cdone);
    if (atomic_load(&gw_head) > gw_taken + GW_RING / 2) {  // (far behind: slots may be reused - wait for the GPU instead)
        wait = renderer_fence_seq();
        gw_taken = mark;
    }
    for (; gw_taken < mark; gw_taken++) {
        GwRange r = gw_ring[gw_taken % GW_RING];
        if (r.seq <= done && r.cseq <= cdone) continue;
        if (gw_nex == GW_EX) {  // (no room for its exact range: waited for)
            if (r.seq > wait) wait = r.seq;
            if (r.cseq > cwait) cwait = r.cseq;
            continue;
        }
        gw_ex[gw_nex].lo = r.lo, gw_ex[gw_nex].hi = r.hi, gw_ex[gw_nex].seq = r.seq, gw_ex[gw_nex++].cseq = r.cseq;
        uint64_t lo = r.lo & ~(GW_PAGE - 1), hi = (r.hi + GW_PAGE - 1) & ~(GW_PAGE - 1);
        int j = 0;
        for (; j < gw_n; j++)  // (merged with an entry it touches)
            if (lo <= gw_tab[j].hi && hi >= gw_tab[j].lo) break;
        if (j < gw_n) {
            if (lo < gw_tab[j].lo) gw_tab[j].lo = lo;
            if (hi > gw_tab[j].hi) gw_tab[j].hi = hi;
            if (r.seq > gw_tab[j].seq) gw_tab[j].seq = r.seq;
            if (r.cseq > gw_tab[j].cseq) gw_tab[j].cseq = r.cseq;
        } else if (gw_n < GW_MAX) {
            gw_tab[j = gw_n++].lo = lo, gw_tab[j].hi = hi, gw_tab[j].seq = r.seq, gw_tab[j].cseq = r.cseq;
        } else {
            if (r.seq > wait) wait = r.seq;
            if (r.cseq > cwait) cwait = r.cseq;
            continue;
        }
        if (mprotect((void *)(uintptr_t)gw_tab[j].lo, gw_tab[j].hi - gw_tab[j].lo, PROT_NONE) != 0) {
            static int nlog;
            if (nlog++ < 4) LOG("[vk] guarded write: mprotect %llx+%llx failed - waiting instead\n",
                                (unsigned long long)gw_tab[j].lo, (unsigned long long)(gw_tab[j].hi - gw_tab[j].lo));
            if (gw_tab[j].seq > wait) wait = gw_tab[j].seq;
            if (gw_tab[j].cseq > cwait) cwait = gw_tab[j].cseq;
            gw_tab[j] = gw_tab[--gw_n];
            continue;
        }
        prof_gw_prot++;
    }
    pthread_mutex_unlock(&gw_lock);
    gw_wait_cq(cwait);
    return wait;
}
// (any thread, at a present) pages whose writes the GPU has finished are opened again
void renderer_guard_sweep(void) {
    if (!gw_guard_on() || !gw_n) return;
    uint64_t done = vk_completed_seq(), cdone = vk_cq_completed();
    pthread_mutex_lock(&gw_lock);
    gw_sweep_locked(done, cdone);
    pthread_mutex_unlock(&gw_lock);
}
// (crash handler) a fault on a guarded page. Inside a range the GPU writes: wait for the GPU's write (the render thread
// doesn't: it reads game memory ahead of the GPU anyway), open the pages, retry the access - 1. Next to them (can_step:
// the platform single-steps): only that page opened, gw_lock kept, 2 - the caller runs the one instruction and calls
// renderer_guard_step_end. 0: not ours.
static __thread int gw_stepping;            // (this thread holds gw_lock through a single step)
static __thread uint64_t gw_step_page[4];
static __thread int gw_nstep;
int renderer_guard_fault(uint64_t addr, bool can_step, bool is_write) {
    if (!gw_guard_on()) return 0;
    static __thread uint64_t last_addr;
    static __thread int again;
    if (gw_stepping) {  // (the stepped instruction touched another guarded page: opened too, same step)
        for (int i = 0; i < gw_n; i++)
            if (addr >= gw_tab[i].lo && addr < gw_tab[i].hi && gw_nstep < 4) {
                uint64_t pg = addr & ~(GW_PAGE - 1);
                mprotect((void *)(uintptr_t)pg, GW_PAGE, PROT_READ | PROT_WRITE);
                gw_step_page[gw_nstep++] = pg;
                return 2;
            }
        return 0;
    }
    pthread_mutex_lock(&gw_lock);
    int i = 0;
    for (; i < gw_n; i++) if (addr >= gw_tab[i].lo && addr < gw_tab[i].hi) break;
    if (i == gw_n) {  // (opened meanwhile by another thread: retry; a third fault at the same address is a real one)
        pthread_mutex_unlock(&gw_lock);
        if (!atomic_load(&gw_head) || addr < HEAP_BASE || addr >= HEAP_BASE + HEAP_MAX) return 0;
        if (addr != last_addr) last_addr = addr, again = 0;
        return ++again <= 2;
    }
    bool rt = rq_on_thread();
    uint64_t done = vk_completed_seq(), cdone = vk_cq_completed(), seq = 0, cseq = 0;
    for (int k = 0; k < gw_nex; k++)  // (an access of up to 16 bytes at addr, against the exact ranges)
        if ((gw_ex[k].seq > done || gw_ex[k].cseq > cdone) && addr + 16 > gw_ex[k].lo && addr < gw_ex[k].hi) {
            if (gw_ex[k].seq > done && gw_ex[k].seq > seq) seq = gw_ex[k].seq;
            if (gw_ex[k].cseq > cdone && gw_ex[k].cseq > cseq) cseq = gw_ex[k].cseq;
        }
    // a write needs no wait when the copy back is word-exact (gfast_merge_ready): it keeps the words it didn't change
    extern bool gfast_merge_ready(void);
    if ((seq || cseq) && is_write && gfast_merge_ready()) { seq = cseq = 0; prof_gw_hit_writes++; }
    if (!seq && !cseq && can_step && !rt) {  // next to the results (or a write to them): step over it
        uint64_t pg = addr & ~(GW_PAGE - 1);
        mprotect((void *)(uintptr_t)pg, GW_PAGE, PROT_READ | PROT_WRITE);
        gw_step_page[0] = pg, gw_nstep = 1, gw_stepping = 1;
        prof_gw_steps++;
        return 2;  // (gw_lock held until renderer_guard_step_end)
    }
    if (!seq && !cseq) seq = gw_tab[i].seq, cseq = gw_tab[i].cseq;
    pthread_mutex_unlock(&gw_lock);
    if (!rt) {
        uint64_t t0 = plat_now_ns();
        gw_wait_gpu(seq);
        gw_wait_cq(cseq);
        uint64_t dt = plat_now_ns() - t0;
        prof_gw_wait_ns += dt;
        if (dt > prof_gw_wait_max) prof_gw_wait_max = dt;
    }
    pthread_mutex_lock(&gw_lock);
    if (rt) prof_gw_rt_faults++;
    else prof_gw_faults++;
    for (i = 0; i < gw_n; i++)
        if (addr >= gw_tab[i].lo && addr < gw_tab[i].hi) { gw_open(i); break; }
    gw_sweep_locked(vk_completed_seq(), vk_cq_completed());
    pthread_mutex_unlock(&gw_lock);
    last_addr = 0;
    return 1;
}
bool renderer_guard_stepping(void) { return gw_stepping != 0; }
// (after the stepped instruction) its pages closed again - those still guarded - and gw_lock released
void renderer_guard_step_end(void) {
    for (int k = 0; k < gw_nstep; k++)
        for (int i = 0; i < gw_n; i++)
            if (gw_step_page[k] >= gw_tab[i].lo && gw_step_page[k] < gw_tab[i].hi) {
                mprotect((void *)(uintptr_t)gw_step_page[k], GW_PAGE, PROT_NONE);
                break;
            }
    gw_nstep = 0, gw_stepping = 0;
    pthread_mutex_unlock(&gw_lock);
}
#else
uint64_t renderer_guard_fence(uint64_t mark, bool protect) { (void)mark, (void)protect; return 0; }
void renderer_guard_sweep(void) {}
int renderer_guard_fault(uint64_t addr, bool can_step, bool is_write) { (void)addr, (void)can_step, (void)is_write; return 0; }
bool renderer_guard_stepping(void) { return false; }
void renderer_guard_step_end(void) {}
#endif

uint64_t renderer_fence_seq(void) {
    pthread_mutex_lock(&seq_lock);
    uint64_t q = submit_seq + (subs[cur_sub].main_begun || subs[cur_sub].upload_begun ? 1 : 0);
    pthread_mutex_unlock(&seq_lock);
    return q;
}

void renderer_wait_seq(uint64_t seq) {
    if (!seq) return;
    pthread_mutex_lock(&seq_lock);
    uint64_t s = submit_seq;
    pthread_mutex_unlock(&seq_lock);
    wait_why = seq > s ? "SyncWait (fence not submitted yet)" : "SyncWait";
    vk_wait_seq(seq > s ? s : seq);  // not submitted yet (other thread): everything submitted so far
}

static VkDescriptorSet dq_alloc(Sub *s, VkDescriptorSetLayout layout) {  // (either thread: never both at once)
    for (;;) {
        if (s->cur_pool == s->npools) {
            // (a pool more when a submission needs more sets than its pools hold - kept and reused after; 64 at most:
            // 16 was reachable in a long session's busiest load and ended the game)
            if (s->npools == (int)(sizeof s->pools / sizeof s->pools[0])) FATAL("descriptor pools exhausted\n");
            VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 32768}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 4096},
                                            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32768},
                                            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1024}, {VK_DESCRIPTOR_TYPE_SAMPLER, 1024},
                                            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1024}};
            VkDescriptorPoolCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 8192,
                                             .poolSizeCount = (uint32_t)(sizeof sizes / sizeof sizes[0]), .pPoolSizes = sizes};
            // (all six: it said 5 until 1.2.2, so the storage images - compute, GTAO, ASTC decode - came from a pool that
            // had none, a validation layer error that strict drivers can refuse)
            VK_CHECK(vkCreateDescriptorPool(g_vk.dev, &ci, NULL, &s->pools[s->npools++]));
        }
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                          .descriptorPool = s->pools[s->cur_pool], .descriptorSetCount = 1, .pSetLayouts = &layout};
        VkDescriptorSet set;
        VkResult r = vkAllocateDescriptorSets(g_vk.dev, &ai, &set);
        if (r == VK_SUCCESS) return set;
        s->cur_pool++;
    }
}
VkDescriptorSet vk_alloc_set(VkDescriptorSetLayout layout) {
    dq_sync();
    return dq_alloc(sub(), layout);
}

#define MAX_BIND 96  // (descriptor bindings a program set can have: also below)
// ---- recording thread (see "Recording thread" at the top)
enum { DQ_PIPE = 1, DQ_PUSHC, DQ_DYN, DQ_STENCIL, DQ_BC, DQ_DB, DQ_VP, DQ_SC, DQ_SETW, DQ_BINDSETS, DQ_IB, DQ_VB, DQ_DRAW,
       DQ_DRAWI, DQ_SKIP };
enum { DQD_DT, DQD_DW, DQD_DOP, DQD_STEN, DQD_CULL, DQD_FF, DQD_TOPO, DQD_PRE, DQD_DBE };
typedef struct { uint32_t op, size; VkCommandBuffer cb; } DqHdr;  // (size: the whole packet, 8-aligned)
#define DQ_RING (16u << 20)
static uint8_t *dq_ring;
static _Atomic uint64_t dq_w, dq_r;  // bytes written / consumed (positions mod DQ_RING)
static uint64_t dq_wl, dq_pub;  // (the queueing thread, under the render lock) bytes added / published as dq_w
static int dq_batch = -1;       // (CTOAD_DQ_BATCH=0: every packet published at once, as before)
static bool dq_on;                   // the thread runs (decided once)
static pthread_mutex_t dq_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t dq_cond = PTHREAD_COND_INITIALIZER;
static _Atomic int dq_sleeping;
// (the queueing thread) what it added becomes visible to the recording thread - a sequentially consistent store: see
// dq_main's sleep
static void dq_publish(void) {
    if (dq_batch < 0) { const char *e = getenv("CTOAD_DQ_BATCH"); dq_batch = !e || !*e || atoi(e) != 0; }
    if (dq_wl == dq_pub) return;
    dq_pub = dq_wl;
    atomic_store(&dq_w, dq_wl);
    if (atomic_load(&dq_sleeping)) { pthread_mutex_lock(&dq_lock); pthread_cond_signal(&dq_cond); pthread_mutex_unlock(&dq_lock); }
}
static VkDescriptorSet dq_alloc(Sub *s, VkDescriptorSetLayout layout);
static uint64_t hash_words(uint64_t h, const void *p, size_t n);

typedef struct { uint32_t binding, type; union { VkDescriptorImageInfo ii; VkDescriptorBufferInfo bi; }; } DqWrite;

static void dq_run(DqHdr *h) {
    VkCommandBuffer cb = h->cb;
    uint8_t *p = (uint8_t *)(h + 1);
    static VkDescriptorSet slot_set[2];
    switch (h->op) {
    case DQ_PIPE: (vkCmdBindPipeline)(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, *(VkPipeline *)p); break;
    case DQ_PUSHC: {
        struct { VkPipelineLayout l; uint32_t stages, off, size; } *a = (void *)p;
        (vkCmdPushConstants)(cb, a->l, a->stages, a->off, a->size, p + sizeof *a);
        break;
    }
    case DQ_DYN: {
        uint32_t w = ((uint32_t *)p)[0], v = ((uint32_t *)p)[1];
        switch (w) {
        case DQD_DT: (vkCmdSetDepthTestEnable)(cb, v); break;
        case DQD_DW: (vkCmdSetDepthWriteEnable)(cb, v); break;
        case DQD_DOP: (vkCmdSetDepthCompareOp)(cb, (VkCompareOp)v); break;
        case DQD_STEN: (vkCmdSetStencilTestEnable)(cb, v); break;
        case DQD_CULL: (vkCmdSetCullMode)(cb, v); break;
        case DQD_FF: (vkCmdSetFrontFace)(cb, (VkFrontFace)v); break;
        case DQD_TOPO: (vkCmdSetPrimitiveTopology)(cb, (VkPrimitiveTopology)v); break;
        case DQD_PRE: (vkCmdSetPrimitiveRestartEnable)(cb, v); break;
        case DQD_DBE: (vkCmdSetDepthBiasEnable)(cb, v); break;
        }
        break;
    }
    case DQ_STENCIL: {
        uint32_t *v = (uint32_t *)p;  // face, stencil op x3, compare, compare mask, write mask, reference
        (vkCmdSetStencilOp)(cb, v[0], (VkStencilOp)v[1], (VkStencilOp)v[2], (VkStencilOp)v[3], (VkCompareOp)v[4]);
        (vkCmdSetStencilCompareMask)(cb, v[0], v[5]);
        (vkCmdSetStencilWriteMask)(cb, v[0], v[6]);
        (vkCmdSetStencilReference)(cb, v[0], v[7]);
        break;
    }
    case DQ_BC: (vkCmdSetBlendConstants)(cb, (float *)p); break;
    case DQ_DB: { float *f = (float *)p; (vkCmdSetDepthBias)(cb, f[0], f[1], f[2]); break; }
    case DQ_VP: (vkCmdSetViewport)(cb, 0, 1, (VkViewport *)p); break;
    case DQ_SC: (vkCmdSetScissor)(cb, 0, 1, (VkRect2D *)p); break;
    case DQ_SETW: {  // allocate and write a descriptor set: the draw's set `slot`
        struct { Sub *s; VkDescriptorSetLayout layout; uint32_t slot, n; } *a = (void *)p;
        DqWrite *dw = (DqWrite *)(p + sizeof *a);
        uint32_t n = a->n < MAX_BIND ? a->n : MAX_BIND;
        // A set with exactly this content written earlier in the same submission (its pools are reset only when the
        // submission is recycled: Sub.seq changes) is bound again instead of allocated and written: an object drawn in
        // several passes (depth, shadow, colour) binds the same buffers and textures. CTOAD_SET_CACHE=0: off.
        static int cache_on = -1;
        if (cache_on < 0) { const char *e = getenv("CTOAD_SET_CACHE"); cache_on = !e || !*e || atoi(e) != 0; }
        static struct { uint64_t h, seq; Sub *s; VkDescriptorSet ds; } setc[8192];
        static uint64_t hits, total;
        uint64_t h = 0;
        uint32_t ci = 0;
        if (cache_on) {
            uint64_t k[4] = {(uint64_t)(uintptr_t)a->layout, n, 0, 0};
            h = hash_words(0x5e75e75e75e75e75ull, k, 16);
            for (uint32_t i = 0; i < n; i++) {
                bool img = dw[i].type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || dw[i].type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                k[0] = (uint64_t)dw[i].binding << 32 | dw[i].type;
                if (img) k[1] = (uint64_t)(uintptr_t)dw[i].ii.sampler, k[2] = (uint64_t)(uintptr_t)dw[i].ii.imageView, k[3] = dw[i].ii.imageLayout;
                else k[1] = (uint64_t)(uintptr_t)dw[i].bi.buffer, k[2] = dw[i].bi.offset, k[3] = dw[i].bi.range;
                h = hash_words(h, k, sizeof k);
            }
            h |= 1;
            ci = (uint32_t)(h ^ (h >> 32)) & 8191;
            total++;
            if (setc[ci].h == h && setc[ci].s == a->s && setc[ci].seq == a->s->seq && setc[ci].ds) {
                slot_set[a->slot & 1] = setc[ci].ds;
                if (++hits % 200000 == 0) LOG("[vk] descriptor sets reused: %.1f%% of %llu\n", 100.0 * hits / total, (unsigned long long)total);
                break;
            }
        }
        VkDescriptorSet ds = dq_alloc(a->s, a->layout);
        VkWriteDescriptorSet w[MAX_BIND];
        for (uint32_t i = 0; i < n; i++) {
            w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds,
                                          .dstBinding = dw[i].binding, .descriptorCount = 1, .descriptorType = dw[i].type};
            if (dw[i].type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || dw[i].type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
                w[i].pImageInfo = &dw[i].ii;
            else w[i].pBufferInfo = &dw[i].bi;
        }
        if (n) (vkUpdateDescriptorSets)(g_vk.dev, n, w, 0, NULL);
        slot_set[a->slot & 1] = ds;
        if (cache_on) setc[ci].h = h, setc[ci].s = a->s, setc[ci].seq = a->s->seq, setc[ci].ds = ds;
        break;
    }
    case DQ_BINDSETS: {
        VkPipelineLayout l = *(VkPipelineLayout *)p;
        (vkCmdBindDescriptorSets)(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, l, 0, 2, slot_set, 0, NULL);
        break;
    }
    case DQ_IB: { struct { VkBuffer b; VkDeviceSize o; uint32_t t; } *a = (void *)p; (vkCmdBindIndexBuffer)(cb, a->b, a->o, (VkIndexType)a->t); break; }
    case DQ_VB: { struct { VkBuffer b; VkDeviceSize o; uint32_t s; } *a = (void *)p; (vkCmdBindVertexBuffers)(cb, a->s, 1, &a->b, &a->o); break; }
    case DQ_DRAW: { uint32_t *a = (uint32_t *)p; (vkCmdDraw)(cb, a[0], a[1], a[2], a[3]); break; }
    case DQ_DRAWI: { uint32_t *a = (uint32_t *)p; (vkCmdDrawIndexed)(cb, a[0], a[1], a[2], (int32_t)a[3], a[4]); break; }
    }
}

static void *dq_main(void *arg) {
    (void)arg;
    for (;;) {
        uint64_t r = atomic_load_explicit(&dq_r, memory_order_relaxed);
        uint64_t w = atomic_load_explicit(&dq_w, memory_order_acquire);
        if (r == w) {
            int spin = 0;
            while (r == atomic_load_explicit(&dq_w, memory_order_acquire) && spin < 4000) { SDL_CPUPauseInstruction(); spin++; }
            if (r == atomic_load_explicit(&dq_w, memory_order_acquire)) {
                // (sleeping: dq_sleeping, then dq_w checked again - both sequentially consistent, as dq_push's store of
                // dq_w and its read of dq_sleeping: one side always sees the other. With release / acquire only, both
                // could read the old value - the worker slept on queued work, the render thread waited for it in
                // dq_sync: the picture froze at the title screen, and quitting hung too (owner's handheld,
                // 2026-11-16). A 2 ms timeout on top, so a missed wake-up can never hang the game.)
                pthread_mutex_lock(&dq_lock);
                atomic_store(&dq_sleeping, 1);
                while (r == atomic_load(&dq_w)) {
                    struct timespec ts;
                    clock_gettime(CLOCK_REALTIME, &ts);
                    ts.tv_nsec += 2000000;
                    if (ts.tv_nsec >= 1000000000) ts.tv_sec++, ts.tv_nsec -= 1000000000;
                    pthread_cond_timedwait(&dq_cond, &dq_lock, &ts);
                }
                atomic_store(&dq_sleeping, 0);
                pthread_mutex_unlock(&dq_lock);
            }
            continue;
        }
        while (r != w) {
            DqHdr *h = (DqHdr *)(dq_ring + r % DQ_RING);
            if (h->op != DQ_SKIP) dq_run(h);
            r += h->size;
        }
        atomic_store_explicit(&dq_r, r, memory_order_release);
    }
    return NULL;
}

static bool dq_enabled(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("CTOAD_VK_RECORD_THREAD");  // (overrides the setting: Performance > Multithreaded rendering)
        // (on by default on every GPU since 2026-11-16, owner; Performance > Multithreaded rendering turns it off)
        // (Auto: on with an NVIDIA GPU only - the handheld PC's GPU reset once with it on, and the same kind of thread
        // hung AMD GPUs in the TOTK port: the most stable default, owner 2026-11-17)
        // (Auto - what settings files from before 2026-11-20 hold - is Off now, as the default: #181, Linux + RTX 4080
        // SUPER, crashed in NVIDIA's driver twice in New Donk City's sewer while the paint map was read back, after
        // "recorded while draws were queued" warnings - another thread syncing while the recording thread still filled
        // the command buffer. On stays for whoever picks it: an experimental setting.)
        on = e && *e ? atoi(e) != 0 : g_settings.record_thread > 0;
        if (on) {
            dq_ring = malloc(DQ_RING);
            VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                          .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g_vk.qfam};
            pthread_t t;
            if (!dq_ring || vkCreateCommandPool(g_vk.dev, &pi, NULL, &dq_pool) != VK_SUCCESS || pthread_create(&t, NULL, dq_main, NULL))
                on = 0;
            LOG("[vk] recording thread %s\n", on ? "on" : "failed - off");
        }
        dq_on = on;
    }
    return dq_on;
}

// (render thread) wait until the recording thread has made every queued call
static _Atomic uint64_t dq_producer;  // (the thread queueing: the render thread)
static void dq_sync(void) {
    if (!dq_on) return;
    {   // (diagnostic: another thread syncing records into the command buffer the recording thread may still be filling)
        uint64_t me = (uint64_t)(uintptr_t)pthread_self(), prod = atomic_load(&dq_producer);
        static _Atomic int reported;
        if (prod && me != prod && atomic_load(&dq_r) != atomic_load(&dq_w) && atomic_fetch_add(&reported, 1) < 3) {
            LOG("[vk] recording thread: thread %llu (not the render thread %llu) recorded while draws were queued\n",
                (unsigned long long)me, (unsigned long long)prod);
            plat_print_backtrace();
        }
    }
    // (the queueing thread: what it added but hasn't published yet, first)
    if (atomic_load_explicit(&dq_producer, memory_order_relaxed) == (uint64_t)(uintptr_t)pthread_self()) dq_publish();
    uint64_t w = atomic_load_explicit(&dq_w, memory_order_relaxed);
    int spin = 0;
    uint64_t t0 = 0;
    // (until the worker is at or PAST w, not exactly at it: a thread other than the render thread syncs too - a texture
    // upload ahead of its draw - while the render thread goes on queueing, and the worker publishes its position only
    // after each batch: it stepped over w, that thread waited forever (from the first frames, holding its lock) and the
    // game froze once the render thread needed that lock - the owner's handheld with Multithreaded rendering On,
    // at the title or the first load, and at quitting, 2026-11-16)
    while ((int64_t)(atomic_load_explicit(&dq_r, memory_order_acquire) - w) < 0) {
        if (++spin < 20000) SDL_CPUPauseInstruction();
        else {
            // (a wait this long is a bug: logged once a second, with where both sides are)
            uint64_t now = plat_now_ns();
            if (!t0) t0 = now;
            else if (now - t0 > 1000000000ull) {
                LOG("[vk] recording thread: the render thread waited over 1 s (read %llu, written %llu, sleeping %d)\n",
                    (unsigned long long)atomic_load(&dq_r), (unsigned long long)w, atomic_load(&dq_sleeping));
                t0 = now;
            }
            if (atomic_load(&dq_sleeping)) { pthread_mutex_lock(&dq_lock); pthread_cond_signal(&dq_cond); pthread_mutex_unlock(&dq_lock); }
            sched_yield();
        }
    }
}

// (render thread) room for a packet of `size` payload bytes; dq_push adds it
static void *dq_begin(uint32_t op, VkCommandBuffer cb, uint32_t size) {
    atomic_store_explicit(&dq_producer, (uint64_t)(uintptr_t)pthread_self(), memory_order_relaxed);
    uint32_t total = (uint32_t)((sizeof(DqHdr) + size + 7) & ~7u);
    uint64_t w = dq_wl;
    uint32_t at = (uint32_t)(w % DQ_RING);
    if (at + total > DQ_RING) {  // (no wrap inside a packet: the rest of the ring is skipped)
        uint32_t rest = DQ_RING - at;
        if (w + rest + total - atomic_load_explicit(&dq_r, memory_order_acquire) > DQ_RING) dq_publish();  // (before waiting)
        while (w + rest + total - atomic_load_explicit(&dq_r, memory_order_acquire) > DQ_RING) SDL_CPUPauseInstruction();
        DqHdr *k = (DqHdr *)(dq_ring + at);
        k->op = DQ_SKIP, k->size = rest;
        w += rest, at = 0;
        dq_wl = w;
    }
    if (w + total - atomic_load_explicit(&dq_r, memory_order_acquire) > DQ_RING) dq_publish();  // (before waiting)
    while (w + total - atomic_load_explicit(&dq_r, memory_order_acquire) > DQ_RING) SDL_CPUPauseInstruction();
    DqHdr *h = (DqHdr *)(dq_ring + at);
    h->op = op, h->size = total, h->cb = cb;
    return h + 1;
}
// The packet is added to the queue; the recording thread sees it once published: every DQ_PUBLISH bytes, at a sync and
// at the end of each frame's lists (backend_execute). Publishing each packet - a sequentially consistent store, ~10 a
// draw - cost 7.8% of the render thread at ~2,300 draws a frame (Metro, 120 FPS): each store also took the cache line
// back from the recording thread polling it.
#define DQ_PUBLISH 16384u
static uint32_t dq_publish_bytes;  // (CTOAD_DQ_PUBLISH=<bytes>: tests)
static void dq_push(void) {
    DqHdr *h = (DqHdr *)(dq_ring + dq_wl % DQ_RING);
    dq_wl += h->size;
    if (!dq_publish_bytes) { const char *e = getenv("CTOAD_DQ_PUBLISH"); dq_publish_bytes = e && atoi(e) > 0 ? (uint32_t)atoi(e) : DQ_PUBLISH; }
    if (dq_wl - dq_pub >= dq_publish_bytes || !dq_batch) dq_publish();
}

// The draw path's calls: queued while dq_mode, else made here (the macros sync first)
static void D_bind_pipeline(VkCommandBuffer cb, VkPipeline pipe) {
    if (!dq_mode) { vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe); return; }
    *(VkPipeline *)dq_begin(DQ_PIPE, cb, sizeof pipe) = pipe; dq_push();
}
static void D_push_constants(VkCommandBuffer cb, VkPipelineLayout l, uint32_t stages, uint32_t off, uint32_t size, const void *data) {
    if (!dq_mode) { vkCmdPushConstants(cb, l, stages, off, size, data); return; }
    struct { VkPipelineLayout l; uint32_t stages, off, size; } a = {l, stages, off, size};
    uint8_t *p = dq_begin(DQ_PUSHC, cb, sizeof a + size);
    memcpy(p, &a, sizeof a); memcpy(p + sizeof a, data, size); dq_push();
}
static void D_dyn(VkCommandBuffer cb, uint32_t which, uint32_t v) {
    if (!dq_mode) {
        switch (which) {
        case DQD_DT: vkCmdSetDepthTestEnable(cb, v); break;
        case DQD_DW: vkCmdSetDepthWriteEnable(cb, v); break;
        case DQD_DOP: vkCmdSetDepthCompareOp(cb, (VkCompareOp)v); break;
        case DQD_STEN: vkCmdSetStencilTestEnable(cb, v); break;
        case DQD_CULL: vkCmdSetCullMode(cb, v); break;
        case DQD_FF: vkCmdSetFrontFace(cb, (VkFrontFace)v); break;
        case DQD_TOPO: vkCmdSetPrimitiveTopology(cb, (VkPrimitiveTopology)v); break;
        case DQD_PRE: vkCmdSetPrimitiveRestartEnable(cb, v); break;
        case DQD_DBE: vkCmdSetDepthBiasEnable(cb, v); break;
        }
        return;
    }
    uint32_t *p = dq_begin(DQ_DYN, cb, 8); p[0] = which, p[1] = v; dq_push();
}
static void D_stencil(VkCommandBuffer cb, VkStencilFaceFlags face, const uint32_t v[7]) {
    if (!dq_mode) {
        vkCmdSetStencilOp(cb, face, (VkStencilOp)v[0], (VkStencilOp)v[1], (VkStencilOp)v[2], (VkCompareOp)v[3]);
        vkCmdSetStencilCompareMask(cb, face, v[4]);
        vkCmdSetStencilWriteMask(cb, face, v[5]);
        vkCmdSetStencilReference(cb, face, v[6]);
        return;
    }
    uint32_t *p = dq_begin(DQ_STENCIL, cb, 32); p[0] = face; memcpy(p + 1, v, 28); dq_push();
}
static void D_blend_constants(VkCommandBuffer cb, const float c[4]) {
    if (!dq_mode) { vkCmdSetBlendConstants(cb, c); return; }
    memcpy(dq_begin(DQ_BC, cb, 16), c, 16); dq_push();
}
static void D_depth_bias(VkCommandBuffer cb, float constant, float clamp, float slope) {
    if (!dq_mode) { vkCmdSetDepthBias(cb, constant, clamp, slope); return; }
    float *p = dq_begin(DQ_DB, cb, 12); p[0] = constant, p[1] = clamp, p[2] = slope; dq_push();
}
static void D_viewport(VkCommandBuffer cb, const VkViewport *vp) {
    if (!dq_mode) { vkCmdSetViewport(cb, 0, 1, vp); return; }
    memcpy(dq_begin(DQ_VP, cb, sizeof *vp), vp, sizeof *vp); dq_push();
}
static void D_scissor(VkCommandBuffer cb, const VkRect2D *r) {
    if (!dq_mode) { vkCmdSetScissor(cb, 0, 1, r); return; }
    memcpy(dq_begin(DQ_SC, cb, sizeof *r), r, sizeof *r); dq_push();
}
static void D_bind_sets(VkCommandBuffer cb, VkPipelineLayout l, VkDescriptorSet a, VkDescriptorSet b) {
    if (!dq_mode) { VkDescriptorSet s[2] = {a, b}; vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, l, 0, 2, s, 0, NULL); return; }
    *(VkPipelineLayout *)dq_begin(DQ_BINDSETS, cb, sizeof l) = l; dq_push();  // (the sets: the last DQ_SETW of each slot)
}
static void D_index_buffer(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkIndexType t) {
    if (!dq_mode) { vkCmdBindIndexBuffer(cb, b, o, t); return; }
    struct { VkBuffer b; VkDeviceSize o; uint32_t t; } a = {b, o, (uint32_t)t};
    memcpy(dq_begin(DQ_IB, cb, sizeof a), &a, sizeof a); dq_push();
}
static void D_vertex_buffer(VkCommandBuffer cb, uint32_t s, VkBuffer b, VkDeviceSize o) {
    if (!dq_mode) { vkCmdBindVertexBuffers(cb, s, 1, &b, &o); return; }
    struct { VkBuffer b; VkDeviceSize o; uint32_t s; } a = {b, o, s};
    memcpy(dq_begin(DQ_VB, cb, sizeof a), &a, sizeof a); dq_push();
}
static void D_draw(VkCommandBuffer cb, uint32_t n, uint32_t inst, uint32_t first, uint32_t base_inst) {
    if (!dq_mode) { vkCmdDraw(cb, n, inst, first, base_inst); return; }
    uint32_t *p = dq_begin(DQ_DRAW, cb, 16); p[0] = n, p[1] = inst, p[2] = first, p[3] = base_inst; dq_push();
}
static void D_draw_indexed(VkCommandBuffer cb, uint32_t n, uint32_t inst, uint32_t first, int32_t base_vertex, uint32_t base_inst) {
    if (!dq_mode) { vkCmdDrawIndexed(cb, n, inst, first, base_vertex, base_inst); return; }
    uint32_t *p = dq_begin(DQ_DRAWI, cb, 20); p[0] = n, p[1] = inst, p[2] = first, p[3] = (uint32_t)base_vertex, p[4] = base_inst; dq_push();
}
// a descriptor set's writes, queued: allocated and written by the thread as the draw's set `slot` (0 vertex, 1 fragment)
static void D_set_writes(uint32_t slot, VkDescriptorSetLayout layout, const VkWriteDescriptorSet *w, uint32_t n) {
    struct { Sub *s; VkDescriptorSetLayout layout; uint32_t slot, n; } a = {sub(), layout, slot, n};
    uint8_t *p = dq_begin(DQ_SETW, VK_NULL_HANDLE, (uint32_t)(sizeof a + n * sizeof(DqWrite)));
    memcpy(p, &a, sizeof a);
    DqWrite *dw = (DqWrite *)(p + sizeof a);
    for (uint32_t i = 0; i < n; i++) {
        dw[i].binding = w[i].dstBinding, dw[i].type = (uint32_t)w[i].descriptorType;
        if (w[i].pImageInfo) dw[i].ii = *w[i].pImageInfo;
        else dw[i].bi = *w[i].pBufferInfo;
    }
    dq_push();
}

// ================================================================== transient memory ring
// 64 MB host-visible chunks (device-local when the GPU exposes resizable BAR); a chunk is reused once every
// submission that allocated from it has completed.
#define CHUNK_SIZE (64ull << 20)
typedef struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; uint64_t size, used, seq; } Chunk;
static Chunk *chunks;
static int nchunks, active = -1;
static bool ring_sysmem;  // a chunk is in system memory (no resizable BAR)
bool vk_transient_sysmem(void) { return ring_sysmem; }

static int new_chunk(uint64_t size) {
    chunks = realloc(chunks, (nchunks + 1) * sizeof *chunks);
    Chunk *c = &chunks[nchunks];
    memset(c, 0, sizeof *c);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                             .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                                      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    vk_buffer_share(&bi);  // (the compute queue reads its constants from here too)
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    if (getenv("CTOAD_VK_RING_SYSMEM")) ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;  // (test: a GPU without resizable BAR)
    VmaAllocationInfo info;
    VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &c->buf, &c->mem, &info));
    c->ptr = info.pMappedData;
    c->size = size;
    {
        VkMemoryPropertyFlags f;
        vmaGetMemoryTypeProperties(g_vk.vma, info.memoryType, &f);
        if (!(f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) ring_sysmem = true;
    }
    if (!nchunks) {  // where the ring lives: device-local (resizable BAR) or system memory read across PCIe
        VkMemoryPropertyFlags f;
        vmaGetMemoryTypeProperties(g_vk.vma, info.memoryType, &f);
        LOG("[vk] transient ring: memory type %u (%s%s%s)\n", info.memoryType, f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? "device-local " : "system memory ",
            f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? "host-visible " : "", f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? "cached" : "");
    }
    return nchunks++;
}

// (from PrimeRecomp, MIT: with its ASTC decoder)
// ---- GPU scratch: device-local memory only the GPU touches, for work it writes and reads back in one submission
// (the ASTC decoder's blocks and texels, textures.c). With the ring in system memory (no resizable BAR) the decoder
// read its blocks and wrote every texel across PCIe, 4 bytes at a time, and the copy into the image read them back:
// a second at the frigate's first room on an RTX 5090 (issue #67), and past Windows' 2 s GPU timeout at the Chozo
// Ruins elevator on an RTX 2060 SUPER (device lost, issue #50). Chunks as the ring's, reused once their submissions are
// done; the ones (past the first) unused for ~10 s are freed, so a burst of decoding doesn't keep its video memory.
typedef struct { VkBuffer buf; VmaAllocation mem; uint64_t size, used, seq; } Scratch;
static Scratch *scr;
static int nscr, scr_active = -1;

VkSpan vk_gpu_scratch(uint64_t size, uint64_t align) {
    uint64_t pending = vk_pending_seq();
    if (scr_active >= 0) {
        Scratch *c = &scr[scr_active];
        uint64_t off = (c->used + align - 1) & ~(align - 1);
        if (off + size <= c->size) {
            c->used = off + size, c->seq = pending;
            return (VkSpan){c->buf, off, NULL};
        }
    }
    uint64_t done = vk_completed_seq();
    int pick = -1;
    for (int i = 0; i < nscr; i++)
        if (i != scr_active && scr[i].seq <= done && scr[i].size >= size) { pick = i; break; }
    if (pick < 0) {
        Scratch c = {.size = size > CHUNK_SIZE ? size : CHUNK_SIZE};
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = c.size,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                          VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VkResult r = vmaCreateBuffer(g_vk.vma, &bi, &ai, &c.buf, &c.mem, NULL);
        if (r != VK_SUCCESS) {
            static int nlog;
            if (nlog++ < 3) LOG("[vk] GPU scratch: no memory for %llu MB (error %d)\n", (unsigned long long)(c.size >> 20), r);
            return (VkSpan){0};
        }
        static int nlog;
        if (nlog++ < 6) LOG("[vk] GPU scratch: chunk %d, %llu MB of video memory\n", nscr + 1, (unsigned long long)(c.size >> 20));
        scr = realloc(scr, (nscr + 1) * sizeof *scr);
        scr[pick = nscr++] = c;
    }
    scr_active = pick;
    scr[pick].used = size, scr[pick].seq = pending;
    return (VkSpan){scr[pick].buf, 0, NULL};
}

static void ring_retire(void) {  // (after each submission; the ring's own chunks are recycled lazily in vk_transient)
    if (nscr < 2 || submit_seq % 64) return;
    uint64_t done = vk_completed_seq();
    for (int i = nscr - 1; i >= 0 && nscr > 1; i--) {
        if (i == scr_active || scr[i].seq > done || scr[i].seq + 1200 > submit_seq) continue;
        vmaDestroyBuffer(g_vk.vma, scr[i].buf, scr[i].mem);
        scr[i] = scr[--nscr];
        if (scr_active == nscr) scr_active = i;
        static int nlog;
        if (nlog++ < 6) LOG("[vk] GPU scratch: an unused chunk freed, %d left\n", nscr);
    }
}


VkSpan vk_transient(uint64_t size, uint64_t align) {
    if (align < 16) align = 16;
    uint64_t pending = vk_pending_seq();
    if (active >= 0) {
        Chunk *c = &chunks[active];
        uint64_t off = (c->used + align - 1) & ~(align - 1);
        if (off + size <= c->size) {
            c->used = off + size;
            c->seq = pending;
            stat_upload_bytes += size;
            return (VkSpan){c->buf, off, c->ptr + off};
        }
    }
    uint64_t done = vk_completed_seq();
    int pick = -1;
    for (int i = 0; i < nchunks; i++)
        if (i != active && chunks[i].seq <= done && chunks[i].size >= size) { pick = i; break; }
    if (pick < 0) pick = new_chunk(size > CHUNK_SIZE ? size : CHUNK_SIZE);
    active = pick;
    chunks[pick].used = size;
    chunks[pick].seq = pending;
    stat_upload_bytes += size;
    return (VkSpan){chunks[pick].buf, 0, chunks[pick].ptr};
}

// GPU -> CPU copies: the ring is write-combined (often device-local over the BAR), where CPU reads crawl (a
// 1280x720 screenshot took 7 s). Readbacks use one host-cached buffer instead. Every user waits for the GPU and
// reads the data before the next readback (render thread), so a single grow-only buffer suffices.
VkSpan vk_readback(uint64_t size) {
    static VkBuffer buf;
    static VmaAllocation mem;
    static uint8_t *ptr;
    static uint64_t cap;
    if (size > cap) {
        if (buf) { vk_wait_seq(submit_seq); vmaDestroyBuffer(g_vk.vma, buf, mem); }
        cap = (size + (16 << 20) - 1) & ~((16ull << 20) - 1);
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = cap, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &buf, &mem, &info));
        ptr = info.pMappedData;
    }
    return (VkSpan){buf, 0, ptr};
}

VkSpan vk_transient_copy(const void *data, uint64_t size, uint64_t align) {
    VkSpan s = vk_transient(size ? size : 16, align);
    if (size) memcpy(s.ptr, data, size);
    return s;
}

// Per-draw constants that usually repeat the previous draw's (scale table, tint, driver constants): reuse that copy
// while it's identical, within one submission. slot: one per kind of data.
enum { DEDUPE_RSCALE_V, DEDUPE_RSCALE_F, DEDUPE_TINT, DEDUPE_DRV_V, DEDUPE_DRV_F, DEDUPE_DRV_C, DEDUPE_SLOTS };
static VkSpan copy_dedupe(int slot, const void *data, uint64_t size, uint64_t align) {
    static struct { uint64_t seq, size; uint8_t data[0x800]; VkSpan span; } last[DEDUPE_SLOTS];
    uint64_t seq = vk_pending_seq();
    if (size > sizeof last[0].data) return vk_transient_copy(data, size, align);
    if (last[slot].seq == seq && last[slot].size == size && !memcmp(last[slot].data, data, size)) return last[slot].span;
    VkSpan s = vk_transient_copy(data, size, align);
    last[slot].seq = seq; last[slot].size = size; memcpy(last[slot].data, data, size); last[slot].span = s;
    return s;
}

// Guest memory copied once per submission: draws binding the same range share the copy.
#define GCOPY_TAB 4096
static struct { uint64_t addr, size, seq; VkSpan span; } gcopy[GCOPY_TAB];
static uint64_t gcopy_gen;  // bumped to drop every shared copy (guest memory written mid-list)
static void guest_copy_flush(void) { gcopy_gen++; }
static VkSpan guest_copy(uint64_t addr, uint64_t size) {
    uint64_t seq = vk_pending_seq() + (gcopy_gen << 40), h = (addr * 0x9E3779B97F4A7C15ull) ^ (size * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (GCOPY_TAB - 1);
    static int nocache = -1;  // CTOAD_NO_CB_CACHE=1: every draw its own copy (test)
    if (nocache < 0) nocache = getenv("CTOAD_NO_CB_CACHE") != NULL;
    if (!nocache && gcopy[slot].seq == seq && gcopy[slot].addr == addr && gcopy[slot].size == size) return gcopy[slot].span;
    VkSpan s = vk_transient_copy((const void *)(uintptr_t)addr, size, 256);
    gcopy[slot].addr = addr; gcopy[slot].size = size; gcopy[slot].seq = seq; gcopy[slot].span = s;
    return s;
}

// ================================================================== worker threads (shader / pipeline builds)
// First-use compiles run off the render thread; draws needing them are skipped until ready (as on Metal).
// CTOAD_SYNC_SHADERS=1 builds on first use, blocking (deterministic tests).
// Two queues: [0] builds a draw waits for, [1] programs compiled ahead (renderer_program_hint) - those on at most half
// the workers and at low thread priority, so the game and the urgent builds keep the CPU.
typedef struct Job { void (*fn)(void *); void *arg; struct Job *next; } Job;
typedef struct { Job *head, *tail; } JobQ;
static JobQ jobs_q[2];
static int jobs_low_running, jobs_low_max = 1;
static pthread_mutex_t jobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t jobs_cond = PTHREAD_COND_INITIALIZER;

static _Atomic int dbg_qlen[4], dbg_progs;  // (CTOAD_LOG_MEM: queued jobs, programs made)
static JobQ tjobs_q[2];                      // (the translator's, below)
static void jobq_push(JobQ *q, Job *j) {
    atomic_fetch_add(&dbg_qlen[q == &jobs_q[0] ? 0 : q == &jobs_q[1] ? 1 : q == &tjobs_q[0] ? 2 : 3], 1);
    j->next = NULL;
    if (q->tail) q->tail->next = j; else q->head = j;
    q->tail = j;
}
static Job *jobq_pop(JobQ *q) {
    Job *j = q->head;
    if (j) atomic_fetch_sub(&dbg_qlen[q == &jobs_q[0] ? 0 : q == &jobs_q[1] ? 1 : q == &tjobs_q[0] ? 2 : 3], 1);
    if (j && !(q->head = j->next)) q->tail = NULL;
    return j;
}

#ifdef __linux__  // (thread names: what a profiler or /proc/<pid>/task/*/comm shows)
#include <sys/prctl.h>
#define RT_THREAD_NAME(...) do { char tn_[16]; snprintf(tn_, sizeof tn_, __VA_ARGS__); prctl(PR_SET_NAME, tn_); } while (0)
#else
#define RT_THREAD_NAME(...) do { } while (0)
#endif
// The game's shader jobs queued or running (builds and translations): the start-up warm-up's background part waits
// while there are any (exec.c warm_worker)
static _Atomic int g_shader_jobs;
// A reboot (runtime/main.c's quiesce) must not have one read the game's shader code once the renderer drops the guest
// heap: g_shader_gone makes the translator and the workers drop what is queued (the reboot forgets every program),
// g_shader_running counts the ones taken before it, which the quiesce waits for.
static _Atomic bool g_shader_gone;
static _Atomic int g_shader_running;
static bool sync_shaders(void);
static void *worker(void *a) {
    (void)a;
    RT_THREAD_NAME("shader worker");
    for (;;) {
        pthread_mutex_lock(&jobs_lock);
        Job *j;
        bool low = false;
        for (;;) {
            if ((j = jobq_pop(&jobs_q[0]))) break;
            if (jobs_low_running < jobs_low_max && (j = jobq_pop(&jobs_q[1]))) { low = true; jobs_low_running++; break; }
            pthread_cond_wait(&jobs_cond, &jobs_lock);
        }
        bool drop = atomic_load(&g_shader_gone);  // (a reboot: the game's code is about to go)
        if (!drop) atomic_fetch_add(&g_shader_running, 1);
        pthread_mutex_unlock(&jobs_lock);
        if (drop) {
            free(j);
            atomic_fetch_sub(&g_shader_jobs, 1);
            if (low) {
                pthread_mutex_lock(&jobs_lock);
                jobs_low_running--;
                pthread_cond_signal(&jobs_cond);
                pthread_mutex_unlock(&jobs_lock);
            }
            continue;
        }
        bool lowered = low && !sync_shaders();  // (see the translator)
        if (lowered) SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_LOW);
        j->fn(j->arg);
        free(j);
        atomic_fetch_sub(&g_shader_running, 1);
        atomic_fetch_sub(&g_shader_jobs, 1);
        if (lowered) SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_NORMAL);
        if (low) {
            pthread_mutex_lock(&jobs_lock);
            jobs_low_running--;
            pthread_cond_signal(&jobs_cond);
            pthread_mutex_unlock(&jobs_lock);
        }
    }
    return NULL;
}

// Odyssey draws some targets once only (its color grading maps when a scene starts, layout captures): a draw skipped
// while its shaders build left them empty for good (black cutscene). Those come as a scene starts, so there it builds
// on first use, blocking, while a scene warms up or between scenes . In
// play a blocking build stalled the frame for the driver's pipeline compile (100-150 ms each, hitches whenever
// something new showed up): there, as LA always, builds run off-thread and their draws wait a few frames.
// CTOAD_SYNC_SHADERS=0/1 overrides.
static bool builds_block(void) {  // (the scene state: warming up, or CTOAD_SYNC_SHADERS)
    static int v = -2;
    if (v == -2) { const char *e = getenv("CTOAD_SYNC_SHADERS"); v = e ? atoi(e) != 0 : -1; }
    if (v >= 0) return v;
    return g_settings.shader_wait;  // (menu, Video: While a shader loads = Wait)
}
// ... and whether the draw at hand waits: while a scene warms up only the draws whose output may be drawn once
// (draw_: full-screen passes, 3D / layered targets - the color grading map, environment probes - and small ones) wait;
// the others are skipped until their build is done, as in play. A new player's first frame of the Sand Kingdom stood
// 2.4 s: the game sets up a stage's model shaders ~11 frames before their first draw, 450 libraries (27 s of
// compiles) were built for it right then. Mostly hidden by the fade-in. CTOAD_WARMUP_WAIT=all: every draw waits.
static bool g_draw_relaxed;
static bool sync_shaders(void) { return !g_draw_relaxed && builds_block(); }

// Ready to use? While builds block (sync_shaders), a build started off-thread before waits to its end instead of the
// draw being skipped.
// Full-screen passes (lighting, composite, tonemap: a few vertices over the whole target): skipped, the whole picture
// went black for a frame; waiting for the build stalled the game 50-200 ms (the driver's compile, on first sight of
// a new area: the hitches in play). Now such a frame is just not shown (the window keeps the previous one: the
// present takes renderer_take_frame_incomplete) while the game, its sound and the build go on.
// CTOAD_FULLSCREEN_WAIT=1: wait as before.
static bool g_draw_must_wait, g_draw_fullscreen;
static bool g_draw_clipped, g_draw_overlay;  // (a full-screen draw: scissored to a part / blended over color drawn)
static uint32_t g_draw_rt_w, g_draw_rt_h, g_draw_rt_fmt, g_draw_blend;
static _Atomic bool g_frame_incomplete;
uint64_t prof_hold_avoided, prof_hold_wait_ns;  // (stats) holds a short wait for the build avoided; the time waited
bool renderer_take_frame_incomplete(void) { return atomic_exchange(&g_frame_incomplete, false); }
typedef struct Prog Prog;
static void remember_frame_hold(Prog *p);
uint64_t renderer_present_count(void);
// (stall_watch, below) the draw now waiting for its program's build, and since when
static _Atomic uintptr_t g_wait_prog;
static _Atomic uint64_t g_wait_since;
static void wait_report(Prog *p, double ms, int state);
static bool built(_Atomic int *state, Prog *p) {
    int s = atomic_load(state);
    static int fs_wait = -1;
    if (fs_wait < 0) fs_wait = getenv("CTOAD_FULLSCREEN_WAIT") != NULL;
    if (s == 0 && g_draw_must_wait && !fs_wait && !sync_shaders()) {
        // A short wait first (CTOAD_HOLD_WAIT_MS, 6 ms; 0: none): a build from the caches (saved translation, the
        // driver's pipeline cache) is mostly done within it, and a frame held is a visible stutter at any frame rate
        // (the owner's PC, 0.2.10: 31 holds in ~42,000 frames - new effects, cached shaders) while a few ms aren't.
        static double wait_ms = -1;
        if (wait_ms < 0) { const char *e = getenv("CTOAD_HOLD_WAIT_MS"); wait_ms = e ? atof(e) : 6.0; }
        uint64_t t0 = plat_now_ns();
        while ((s = atomic_load(state)) == 0 && (plat_now_ns() - t0) / 1e6 < wait_ms) SDL_DelayNS(100000);
        extern uint64_t prof_hold_avoided, prof_hold_wait_ns;
        prof_hold_wait_ns += plat_now_ns() - t0;
        if (s != 0) { prof_hold_avoided++; return s == 1; }
        atomic_store(&g_frame_incomplete, true);
        if (p) remember_frame_hold(p);
        return false;
    }
    if (s == 0 && p && g_draw_fullscreen && !g_draw_must_wait && !sync_shaders() && shader_time_ms() >= 0)
        LOG("[shtime] frame %llu can present while a clipped or blended draw is building\n",
            (unsigned long long)renderer_present_count());
    if (s == 0 && (sync_shaders() || g_draw_must_wait)) {
        uint64_t t0 = plat_now_ns();
        // A frame's draws wait 300 ms at most between them (#210): a build that takes longer - a library the driver
        // compiles, ~3 s each on RTX 50-series cards - leaves its draw out of this frame instead of holding the picture
        // (each draw waited up to 10 s). CTOAD_BUILD_WAIT_MS=<ms> a frame (10000: as before).
        static uint64_t budget_frame = ~0ull, budget_used_ns;
        static double budget_ms = -1;
        if (budget_ms < 0) { const char *e = getenv("CTOAD_BUILD_WAIT_MS"); budget_ms = e ? atof(e) : 300.0; }
        uint64_t fr = renderer_present_count();
        if (fr != budget_frame) budget_frame = fr, budget_used_ns = 0;
        uint64_t budget_ns = (uint64_t)(budget_ms * 1e6);
        uint64_t limit = budget_used_ns < budget_ns ? budget_ns - budget_used_ns : 0;
        if (limit > 10000000000ull) limit = 10000000000ull;
        kernel_block_begin();  // (the core's other threads run meanwhile: loading)
        atomic_store(&g_wait_prog, (uintptr_t)p), atomic_store(&g_wait_since, t0);  // (stall_watch)
        while ((s = atomic_load(state)) == 0 && plat_now_ns() - t0 < limit) SDL_DelayNS(200000);
        budget_used_ns += plat_now_ns() - t0;
        if (s == 0) {
            atomic_store(&g_frame_incomplete, true);  // (this frame isn't shown: the window keeps the last one, as above)
            if (p) remember_frame_hold(p);
            static int n;
            if (n++ < 8) LOG("[shtime] frame %llu: a draw's build still running after the frame's %.0f ms wait: drawn when ready\n",
                             (unsigned long long)fr, budget_ms);
        }
        atomic_store(&g_wait_since, 0);
        if (plat_now_ns() - t0 >= 1000000000ull) wait_report(p, (plat_now_ns() - t0) / 1e6, s);
        if (shader_time_ms() >= 0 && (plat_now_ns() - t0) / 1e6 >= shader_time_ms())
            LOG("[shtime] draw waited %.1f ms for its build (%s)\n", (plat_now_ns() - t0) / 1e6,
                g_draw_must_wait && !sync_shaders() ? "full-screen pass" : "scene warm-up");
    }
    return s == 1;
}

// Shader translation: one dedicated thread (the translator isn't re-entrant - translate.c's RSC2 string ring - and
// translating on the game thread cost up to ~90 ms per frame on entering an area). Compiles go on to the workers.
static pthread_mutex_t translate_lock = PTHREAD_MUTEX_INITIALIZER;  // (compute shaders translate on the game thread)
static JobQ tjobs_q[2];  // (as jobs_q: [0] urgent, [1] ahead)
static pthread_mutex_t tjobs_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tjobs_cond = PTHREAD_COND_INITIALIZER;
static void *translator(void *a) {
    (void)a;
    RT_THREAD_NAME("translator");
    for (;;) {
        pthread_mutex_lock(&tjobs_lock);
        Job *j;
        bool low = false;
        while (!(j = jobq_pop(&tjobs_q[0])) && !(low = (j = jobq_pop(&tjobs_q[1])) != NULL))
            pthread_cond_wait(&tjobs_cond, &tjobs_lock);
        bool drop = atomic_load(&g_shader_gone);  // (a reboot: the game's code is about to go)
        if (!drop) atomic_fetch_add(&g_shader_running, 1);
        pthread_mutex_unlock(&tjobs_lock);
        if (drop) {
            free(j);
            atomic_fetch_sub(&g_shader_jobs, 1);
            continue;
        }
        // Programs set up ahead translate at low priority, as the workers build them (a handheld PC's 4 cores: two
        // translators at normal priority for minutes after a stage load, every program it set up, took the game
        // thread from 24 to 38 ms a frame). Urgent ones - a draw waits - stay at normal priority.
        // While builds block (a scene warming up: its draws wait for them) not even those: on a 4-thread CPU the game's
        // own loading threads kept low-priority builds from running and the first frame came after 40-100 s.
        bool lowered = low && !sync_shaders();
        if (lowered) SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_LOW);
        j->fn(j->arg);
        free(j);
        atomic_fetch_sub(&g_shader_running, 1);
        atomic_fetch_sub(&g_shader_jobs, 1);
        if (lowered) SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_NORMAL);
    }
    return NULL;
}
static bool sync_shaders(void);
// (several: the translator is re-entrant since its string ring is per thread - a stage start sets up hundreds of
// programs, translated one after another on one thread they kept the scene's first draws waiting; with the shader
// precompile their libraries are ready, so the translation was what was left. CTOAD_TRANSLATE_THREADS=<n>)
static void translator_start(void) {
    int n = SDL_GetNumLogicalCPUCores() / 4;
    if (n < 2) n = 2;
    if (n > 4) n = 4;
    if (SDL_GetNumLogicalCPUCores() <= 8) n = 1;  // (a handheld PC: see workers_start)
    if (getenv("CTOAD_TRANSLATE_THREADS")) n = atoi(getenv("CTOAD_TRANSLATE_THREADS")) > 0 ? atoi(getenv("CTOAD_TRANSLATE_THREADS")) : 1;
    for (int i = 0; i < n; i++) { pthread_t t; pthread_create(&t, NULL, translator, NULL); }
}
static void workers_start(void) {
    // first entry into an area builds dozens of pipelines at once: use most of the CPU (draws wait for them)
    int n = SDL_GetNumLogicalCPUCores() - 4;
    if (n < 4) n = 4;
    if (n > 16) n = 16;
    // A CPU of 8 threads or fewer (a handheld PC): 2 workers and 1 translator. With 4 + 2 at normal priority beside the
    // game's own threads, the game's main thread lost the CPU to them whenever builds were queued - a 45-160 ms frame
    // in about half of the handheld's Cap Kingdom walks (when Mario starts running into the town) and 50-63 ms arrivals;
    // with 2 + 1: none over 50 ms in 4 walks, the same frame rate (2026-11-20). CTOAD_SHADER_THREADS /
    // CTOAD_TRANSLATE_THREADS override.
    if (SDL_GetNumLogicalCPUCores() <= 8) n = 2;
    if (getenv("CTOAD_SHADER_THREADS")) n = atoi(getenv("CTOAD_SHADER_THREADS")) > 0 ? atoi(getenv("CTOAD_SHADER_THREADS")) : 1;
    jobs_low_max = n > 1 ? n / 2 : 1;
    for (int i = 0; i < n; i++) { pthread_t t; pthread_create(&t, NULL, worker, NULL); }
}

// q: 0 urgent, 1 ahead of use. Never runs the job right here (run_job: in blocking mode).
static void queue_translate(void (*fn)(void *), void *arg, int q) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, translator_start);
    Job *j = malloc(sizeof *j);
    j->fn = fn; j->arg = arg;
    atomic_fetch_add(&g_shader_jobs, 1);
    pthread_mutex_lock(&tjobs_lock);
    jobq_push(&tjobs_q[q], j);
    pthread_cond_signal(&tjobs_cond);
    pthread_mutex_unlock(&tjobs_lock);
}

static void queue_job(void (*fn)(void *), void *arg, int q) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, workers_start);
    Job *j = malloc(sizeof *j);
    j->fn = fn; j->arg = arg;
    atomic_fetch_add(&g_shader_jobs, 1);
    pthread_mutex_lock(&jobs_lock);
    jobq_push(&jobs_q[q], j);
    pthread_cond_signal(&jobs_cond);
    pthread_mutex_unlock(&jobs_lock);
}

static void run_job(void (*fn)(void *), void *arg) {
    if (sync_shaders()) { fn(arg); return; }
    queue_job(fn, arg, 0);
}

// Reboot (runtime/main.c's quiesce, before the renderer drops the guest heap): a shader job reads the game's shader
// code straight from guest memory - the translation, the census' and a variant's code hashes, a library made when its
// SPIR-V isn't in the cache - and a stage sets hundreds up ahead of their first draw. So the queue is dropped rather
// than run out (vk_exec_reset forgets every program anyway), and only the jobs already running - at most one per
// thread, each short - are waited for. Nothing queues more once the render queue is drained and no replay is running.
static int jobq_drop(JobQ *q) {  // (the queue's lock held) how many were dropped
    int n = 0;
    for (Job *j; (j = jobq_pop(q)) != NULL; n++) free(j);
    return n;
}
static void jobs_drop_queued(void) {
    pthread_mutex_lock(&tjobs_lock);
    atomic_fetch_sub(&g_shader_jobs, jobq_drop(&tjobs_q[0]) + jobq_drop(&tjobs_q[1]));
    pthread_mutex_unlock(&tjobs_lock);
    pthread_mutex_lock(&jobs_lock);
    atomic_fetch_sub(&g_shader_jobs, jobq_drop(&jobs_q[0]) + jobq_drop(&jobs_q[1]));
    pthread_mutex_unlock(&jobs_lock);
}
void vk_shader_jobs_quiesce(void) {
    atomic_store(&g_shader_gone, true);
    for (;;) {
        // (a job a worker has taken off the queue is counted as running before it can read anything: the locks order
        // the drop against the pop, so the count covers every job that was in flight)
        jobs_drop_queued();
        if (atomic_load(&g_shader_running) > 0) { SDL_DelayNS(200000); continue; }
        jobs_drop_queued();  // (a job that finished after the drop above may have queued its next step)
        if (atomic_load(&g_shader_running) == 0) return;
    }
}
// The next boot's jobs may run again (runtime/nvn/vulkan/device.c backend_guest_memory_reset: guest memory is back).
void vk_shader_jobs_resume(void) { atomic_store(&g_shader_gone, false); }

// ================================================================== state
typedef struct {
    NvnTexture *color[8];
    NvnTextureView cview[8];
    uint8_t has_cview[8];
    int ncolor;
    NvnTexture *depth;
    NvnTextureView dview;
    uint8_t has_dview;
} RtState;

typedef struct { uint64_t addr, size; } Range;

static struct {
    RtState rt;
    bool rt_dirty;
    NvnProgram *program;
    uint8_t blend[8][8];
    uint32_t channel_mask;
    uint8_t color_state[4], ds[8], ms[0x18], poly[4];
    float poly_offset[3];
    uint32_t attrib[16];
    int nattrib;
    uint32_t stream[16][2];
    int nstream;
    Range vbuf[16], ubuf[6][18], sbuf[6][16];
    uint64_t tex[6][32], img[6][8];
    NvnDescPool *tpool, *spool;
    float viewport[16][4];
    int32_t scissor[16][4];
    float depth_range[16][2];
    float blend_color[4];
    float alpha_ref;  // (nvnCommandBufferSetAlphaRef: the alpha test's reference, ShaderKey.alpha_func)
    uint32_t stencil_ref[2], stencil_mask[2], stencil_vmask[2];
    bool prim_restart;
    bool depth_clamp;  // nvnCommandBufferSetDepthClamp: depths outside the view's range clamped instead of clipped
    uint32_t restart_index;
    uint64_t copy_row_stride, copy_image_stride;
} st;

uint32_t nvn_window_origin(void);
uint32_t nvn_depth_mode(void);
bool renderer_origin_lower_left(void) { return nvn_window_origin() == 0; }

// (CTOAD_VK_PROF) called once per presented frame: frames over 50 ms are logged with where their time went.
// present_ns: time in backend_present's acquire/blit/present.
extern uint64_t g_pw_wait_ns, g_pw_acquire_ns, g_pw_present_ns;  // (device.c: the last present's parts)
void vk_prof_frame(uint64_t frame, uint64_t present_ns) {
    if (!prof) return;
    static uint64_t last_t, l_exec, l_wait, l_draws, l_subs;
    uint64_t now = SDL_GetTicksNS();
    static uint64_t hitch_ns;  // (CTOAD_HITCH_MS=<ms>: the threshold, 50 by default)
    if (!hitch_ns) hitch_ns = getenv("CTOAD_HITCH_MS") ? (uint64_t)(atof(getenv("CTOAD_HITCH_MS")) * 1e6) : 50000000;
    if (last_t && now - last_t > hitch_ns) {
        uint64_t dt = now - last_t, ex = cum_exec - l_exec, wt = cum_wait - l_wait;
        LOG("[hitch] frame %llu: %.0f ms = backend exec %.1f (of which GPU waits %.1f) + present %.1f + other %.1f; %llu draws, "
            "%llu submits, compiles %d pending; present: GPU wait %.1f, acquire %.1f, present call %.1f\n", (unsigned long long)frame,
            dt / 1e6, ex / 1e6, wt / 1e6, present_ns / 1e6,
            ((double)dt - ex - present_ns) / 1e6, (unsigned long long)(cum_draws - l_draws), (unsigned long long)(cum_submits - l_subs),
            atomic_load(&stat_compiles), g_pw_wait_ns / 1e6, g_pw_acquire_ns / 1e6, g_pw_present_ns / 1e6);
    }
    last_t = now; l_exec = cum_exec; l_wait = cum_wait; l_draws = cum_draws; l_subs = cum_submits;
}

const char *renderer_stats(void) {
    { extern void vk_gmem_trace_report(void); vk_gmem_trace_report(); }
    static int dumps;
    if (dumps++ < 3) {
        LOG("[vk] command counts:");
        for (int i = 0; i < CMD_COUNT; i++) if (op_counts[i]) LOG(" %d:%llu", i, (unsigned long long)op_counts[i]);
        LOG("\n");
    }
    snprintf(stats_text, sizeof stats_text,
             "%llu draws, %llu skipped, %llu type mismatches, %llu passes, %llu dispatches, %llu flushes, wait %.0fms, compile %d, link %d, fbcopy %llu, upload %.1fMB",
             (unsigned long long)stat_draws, (unsigned long long)stat_skipped, (unsigned long long)atomic_exchange(&vk_view_mismatches, 0), (unsigned long long)stat_passes,
             (unsigned long long)stat_dispatches, (unsigned long long)stat_flushes, (double)stat_wait_ns / 1e6,
             atomic_exchange(&stat_compiles, 0), atomic_exchange(&stat_links, 0), (unsigned long long)stat_feedback_copies, (double)stat_upload_bytes / 1048576.0);
    stat_feedback_copies = stat_upload_bytes = 0;
    {
        extern void vk_alias_stats(void);
        vk_alias_stats();
    }
    {   // GPU memory: what this process uses of each device-local heap's budget, and live images / views
        VkPhysicalDeviceMemoryProperties const *mp;
        vmaGetMemoryProperties(g_vk.vma, &mp);
        VmaBudget bud[VK_MAX_MEMORY_HEAPS];
        vmaGetHeapBudgets(g_vk.vma, bud);
        uint64_t vram = 0, vram_budget = 0;
        size_t n = strlen(stats_text);
        for (uint32_t h = 0; h < mp->memoryHeapCount && n < sizeof stats_text - 64; h++) {
            if (!(mp->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;
            vram += bud[h].usage;
            vram_budget += bud[h].budget;
            snprintf(stats_text + n, sizeof stats_text - n, ", vram%u %.0f/%.0fMB (%u allocs)", h, bud[h].usage / 1048576.0,
                     bud[h].budget / 1048576.0, bud[h].statistics.blockCount);
            n = strlen(stats_text);
        }
        vk_overlay_memory(vram, vram_budget);
        extern int vk_live_textures(void);
        // (ram: the process's private memory - committed on Windows, anonymous + swapped on Linux; in RAM: resident)
        snprintf(stats_text + n, sizeof stats_text - n, ", %d textures, ram %llu MB (in RAM %llu MB)", vk_live_textures(),
                 (unsigned long long)(plat_private_bytes() >> 20), (unsigned long long)(plat_resident_bytes() >> 20));
        if (g_vk.pbin) {  // (libraries created from saved data / compiled and saved)
            n = strlen(stats_text);
            extern uint32_t vk_libs_shared_take(void);
            snprintf(stats_text + n, sizeof stats_text - n, ", binaries %d loaded %d saved %d refused %d absent, libraries %u shared",
                     atomic_exchange(&stat_bin_loads, 0), atomic_exchange(&stat_bin_saves, 0), atomic_exchange(&stat_bin_refused, 0),
                     atomic_exchange(&stat_bin_absent, 0), vk_libs_shared_take());
        }
        // CTOAD_LOG_MEM=1: where that memory is (the guest's window, the process's heaps: malloc and drivers), build
        // queues, programs, command records. CTOAD_HEAP_HIST=<frame>: the heaps' blocks by size, once.
        static int log_mem = -1, hist_at = -2;
#ifdef __linux__
        extern uint64_t plat_heap_held_bytes(void);
#define heap_held_bytes plat_heap_held_bytes
#else
#define heap_held_bytes plat_heap_bytes
#endif
        if (log_mem < 0) log_mem = getenv("CTOAD_LOG_MEM") != NULL;
        extern uint64_t g_nvn_pool_heap_end;
        extern _Atomic uint64_t g_nvn_pool_bytes;
        extern uint64_t vk_gmem_size(void);
        if (hist_at == -2) hist_at = getenv("CTOAD_HEAP_HIST") ? atoi(getenv("CTOAD_HEAP_HIST")) : -1;
        if (log_mem) {
            extern uint64_t nvn_record_bytes(void);
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n,
                     " (guest %llu, heaps %llu, held %llu, pools %llu to %llu, import %llu) [jobs %d/%d, translate %d/%d, programs %d, records %llu MB]",
                     (unsigned long long)(plat_guest_bytes() >> 20), (unsigned long long)(plat_heap_bytes() >> 20),
                     (unsigned long long)(heap_held_bytes() >> 20),
                     (unsigned long long)(g_nvn_pool_bytes >> 20),
                     (unsigned long long)(g_nvn_pool_heap_end > HEAP_BASE ? (g_nvn_pool_heap_end - HEAP_BASE) >> 20 : 0),
                     (unsigned long long)(vk_gmem_size() >> 20),
                     atomic_load(&dbg_qlen[0]), atomic_load(&dbg_qlen[1]), atomic_load(&dbg_qlen[2]),
                     atomic_load(&dbg_qlen[3]), atomic_load(&dbg_progs), (unsigned long long)(nvn_record_bytes() >> 20));
            for (uint32_t h = 0; h < mp->memoryHeapCount; h++) {  // (every heap: system memory ones too)
                n = strlen(stats_text);
                if (n >= sizeof stats_text - 64) break;
                snprintf(stats_text + n, sizeof stats_text - n, " heap%u%s %.0f MB in %u blocks, %u allocs (%.0f MB)", h,
                         mp->memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? "(gpu)" : "(sys)",
                         bud[h].statistics.blockBytes / 1048576.0, bud[h].statistics.blockCount,
                         bud[h].statistics.allocationCount, bud[h].statistics.allocationBytes / 1048576.0);
            }
        }
        extern uint64_t renderer_present_count(void);
        if (hist_at >= 0 && renderer_present_count() >= (uint64_t)hist_at) {
            plat_heap_histogram();
            hist_at = -1;
        }
    }
    if (prof) {
        prof_up = prof_up_ns;
        prof_up_ns = 0;
        size_t n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | gpu %.0f cpu exec %.0f draw %.0f (pre %.0f key %.0f dyn %.0f sets %.0f tex %.0f (upload %.0f) vtx %.0f) submit %.0f ms",
                 prof_gpu / 1e6, prof_exec / 1e6, prof_draw / 1e6, prof_pre / 1e6, prof_key / 1e6, prof_dyn / 1e6, prof_sets / 1e6,
                 prof_tex / 1e6, prof_up / 1e6, prof_vtx / 1e6, prof_submit / 1e6);
        extern uint64_t prof_tex_checks, prof_tex_samples, prof_tex_full, prof_tex_full_bytes, prof_tex_dyn;
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | tex checks %llu samples %llu full %llu (%.1f MB, dynamic %llu)",
                 (unsigned long long)prof_tex_checks, (unsigned long long)prof_tex_samples, (unsigned long long)prof_tex_full,
                 prof_tex_full_bytes / 1048576.0, (unsigned long long)prof_tex_dyn);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | pass ends:");
        for (int l = 0; l < 4096; l++)
            if (prof_end_line[l] > 20) { n = strlen(stats_text); snprintf(stats_text + n, sizeof stats_text - n, " %d:%u", l, prof_end_line[l]); }
        memset(prof_end_line, 0, sizeof prof_end_line);
        n = strlen(stats_text);
        snprintf(stats_text + n, sizeof stats_text - n, " | views created %llu | counters gpu %llu | pace %s, %llu frames over", (unsigned long long)prof_views_created,
                 (unsigned long long)stat_counters_gpu, pace_slow ? "30" : "60", (unsigned long long)stat_pace_over);
        stat_counters_gpu = stat_pace_over = 0;
        {
            extern uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n,  " | vcache %llu hit %llu in place %.1f MB copied, %llu queries %.2f ms, %llu pages written",
                     (unsigned long long)prof_vc_hits, (unsigned long long)prof_vc_bypass, prof_vc_copied / 1048576.0,
                     (unsigned long long)prof_vc_queries, prof_vc_scan_ns / 1e6, (unsigned long long)prof_vc_scan_pages);
            prof_vc_hits = prof_vc_bypass = prof_vc_copied = prof_vc_queries = prof_vc_scan_pages = prof_vc_scan_ns = 0;
            extern uint64_t prof_tex_watch_skips;
            n = strlen(stats_text);
            extern uint64_t prof_gmem_binds;
            extern uint64_t prof_splits, prof_splits_skipped;
            extern _Atomic uint64_t g_submit_ns;
            snprintf(stats_text + n, sizeof stats_text - n, " | tex unwritten %llu | heap binds %llu | splits %llu (skipped %llu, a submission %.2f ms)",
                     (unsigned long long)prof_tex_watch_skips, (unsigned long long)prof_gmem_binds, (unsigned long long)prof_splits,
                     (unsigned long long)prof_splits_skipped, atomic_load(&g_submit_ns) / 1e6);
            prof_tex_watch_skips = prof_gmem_binds = prof_splits = prof_splits_skipped = 0;
            extern uint64_t prof_gw[5];
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | gpu writes: linear %llu, compute back %llu, stores cs %llu vs %llu fs %llu",
                     (unsigned long long)prof_gw[0], (unsigned long long)prof_gw[1], (unsigned long long)prof_gw[2],
                     (unsigned long long)prof_gw[3], (unsigned long long)prof_gw[4]);
            memset(prof_gw, 0, sizeof prof_gw);
            extern uint64_t prof_gw_tracked, prof_gw_fence_split, prof_gw_fence_wait, prof_gw_faults, prof_gw_rt_faults, prof_gw_prot;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n,
                     " | guarded %llu (fence splits %llu, fence waits %llu, protected %llu, faults %llu waiting %.1f ms, longest %.1f, render-thread %llu)",
                     (unsigned long long)prof_gw_tracked, (unsigned long long)prof_gw_fence_split,
                     (unsigned long long)prof_gw_fence_wait, (unsigned long long)prof_gw_prot, (unsigned long long)prof_gw_faults,
                     prof_gw_wait_ns / 1e6, prof_gw_wait_max / 1e6, (unsigned long long)prof_gw_rt_faults);
            prof_gw_wait_ns = prof_gw_wait_max = 0;
            prof_gw_tracked = prof_gw_fence_split = prof_gw_fence_wait = prof_gw_faults = prof_gw_rt_faults = prof_gw_prot = 0;
            n = strlen(stats_text);
            extern uint64_t prof_gw_steps, prof_gw_hit_writes;
            extern uint64_t prof_cq_dispatches, prof_cq_not[3];
            extern uint64_t prof_hold_avoided, prof_hold_wait_ns;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | holds avoided %llu (waited %.1f ms)", (unsigned long long)prof_hold_avoided,
                     prof_hold_wait_ns / 1e6);
            prof_hold_avoided = prof_hold_wait_ns = 0;
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, " | stepped %llu (writes to results %llu) | compute queue %llu (not: no table %llu, textures %llu, graphics write %llu) | depth read in place %llu, other level %llu, unread copies left out %llu",
                     (unsigned long long)prof_gw_steps, (unsigned long long)prof_gw_hit_writes,
                     (unsigned long long)prof_cq_dispatches, (unsigned long long)prof_cq_not[0], (unsigned long long)prof_cq_not[1],
                     (unsigned long long)prof_cq_not[2], (unsigned long long)stat_depth_direct,
                     (unsigned long long)stat_feedback_disjoint, (unsigned long long)stat_color_direct);
            stat_feedback_disjoint = stat_color_direct = 0;
            prof_gw_steps = prof_gw_hit_writes = prof_cq_dispatches = 0;
            memset(prof_cq_not, 0, sizeof prof_cq_not);
            stat_depth_direct = 0;
        }
        pthread_mutex_lock(&wait_tab_lock);
        for (int i = 0; i < 12 && wait_tab[i].why; i++) {
            n = strlen(stats_text);
            snprintf(stats_text + n, sizeof stats_text - n, "%s%s %llux %.0f ms", i ? "," : " | waits:", wait_tab[i].why,
                     (unsigned long long)wait_tab[i].n, wait_tab[i].ns / 1e6);
        }
        memset(wait_tab, 0, sizeof wait_tab);
        pthread_mutex_unlock(&wait_tab_lock);
        prof_views_created = 0;
        prof_tex_checks = prof_tex_samples = prof_tex_full = prof_tex_full_bytes = prof_tex_dyn = 0;
        prof_exec = prof_draw = prof_sets = prof_vtx = prof_submit = prof_pre = prof_key = prof_dyn = prof_tex = prof_up = prof_gpu = 0;
    }
    stat_draws = stat_skipped = stat_passes = stat_dispatches = stat_flushes = stat_wait_ns = 0;
    return stats_text;
}

static void st_defaults(void) {
    memset(&st, 0, sizeof st);
    for (int i = 0; i < 16; i++) {
        st.viewport[i][2] = 1280; st.viewport[i][3] = 720;
        st.scissor[i][2] = 16384; st.scissor[i][3] = 16384;
        st.depth_range[i][1] = 1.0f;
    }
    st.channel_mask = 0xFFFFFFFF;
    st.stencil_mask[0] = st.stencil_mask[1] = 0xFF;
    st.stencil_vmask[0] = st.stencil_vmask[1] = 0xFF;
    st.ds[1] = 1; st.ds[2] = 2;
    st.poly[1] = 1; st.poly[2] = 2;
    for (int i = 0; i < 8; i++) { st.blend[i][1] = 2; st.blend[i][2] = 1; st.blend[i][3] = 2; st.blend[i][4] = 1; st.blend[i][5] = 1; st.blend[i][6] = 1; }
}

void vk_exec_init(void) {
    prof = getenv("CTOAD_VK_PROF") != NULL;
    if (prof) {
        prof_up_ns = 0;
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = SUBS * 2};
        if (vkCreateQueryPool(g_vk.dev, &qi, NULL, &prof_qp) != VK_SUCCESS) prof_qp = VK_NULL_HANDLE;
    }
    st_defaults();
}

void renderer_texture_scale(NvnTexture *t, float *sx, float *sy);
bool renderer_texture_presented(NvnTexture *t);
bool renderer_texture_first_write(NvnTexture *t);
bool renderer_texture_level_fresh(NvnTexture *t);
bool renderer_texture_frame_fresh(NvnTexture *t);
void renderer_texture_mark_presented(NvnTexture *t);
void renderer_save_texture_tex(TexBackend *b, const char *path);
static float pass_sx = 1, pass_sy = 1;
static float vp_sx = 1, vp_sy = 1, vp_ox = 0, vp_oy = 0;
static float tex_sc[2][64][2];
static uint32_t tex_wh[2][64][2];
static uint64_t g_glow_inputs;  // (draw_) the HDR composite's glow inputs, a bit per fragment texture: stage_set
static uint64_t g_light_inputs;  // (draw_) its inputs of scene light (the R11G11B10F ones: scene, blurred copy, glow)

// The HDR composite's settings (translate.c comp_main, HDRC_BUFFER_INDEX): native HDR highlights and the scene grading.
// Off (mode 0: the game's own result, one run of its code) in SDR with every grading slider where the game has it.
static bool comp_grade_on(void) {  // (a grading slider away from the game's)
    const Settings *s = &g_settings;
    return s->grade_exposure != 100 || s->grade_highlights != 50 || s->grade_shadows != 50 || s->grade_contrast != 50 ||
           s->grade_saturation != 50 || s->grade_highlight_sat != 50 || s->grade_blowout || s->grade_flare ||
           s->grade_bloom != 50;
}
static void comp_hdr_params(float k[20]) {
    const Settings *s = &g_settings;
    bool hdr = g_vk.sc_hdr && s->hdr_tonemap;
    bool grade = comp_grade_on();
    float game = (float)s->hdr_game_white, ui = (float)s->hdr_ui_white;
    memset(k, 0, 20 * sizeof *k);
    // (no scene light read - not the tone mapping after all: the game's result, one run)
    k[0] = (hdr || grade) && g_light_inputs ? 1.0f : 0.0f;
    k[1] = hdr ? fmaxf((float)s->hdr_peak / game, 1.0f) : 1.0f;     // (P: the peak in units of the game's white)
    k[2] = g_vk.sc_hdr ? game / ui : 1.0f;                          // (the scene against the HUD's white)
    k[3] = s->grade_exposure / 100.0f;
    for (int i = 0; i < 8; i++) {
        float kind = (g_glow_inputs >> i) & 1 ? 2.0f : (g_light_inputs >> i) & 1 ? 1.0f : 0.0f;
        k[i < 4 ? 4 + i : 16 + i - 4] = kind;
    }
    k[8] = 1.0f + (s->grade_highlights - 50) / 100.0f * 0.6f;       // (exponents around mid grey: 0.7 .. 1.3)
    k[9] = 1.0f - (s->grade_shadows - 50) / 100.0f * 0.8f;          // (0.6: lifted .. 1.4: deeper)
    k[10] = 1.0f + (s->grade_contrast - 50) / 100.0f;               // (0.5 .. 1.5)
    k[11] = s->grade_saturation / 50.0f;                            // (0 .. 2)
    k[12] = s->grade_highlight_sat / 100.0f;                        // (0.5: the game's)
    k[13] = s->grade_blowout / 100.0f;
    k[14] = s->grade_flare / 100.0f * 0.02f;
    k[15] = s->grade_bloom / 50.0f;                                 // (0 .. 2)
}

// ---- HUD layer: the game's layouts at the output resolution
// The game draws its HUD (nn::ui2d layouts: CMD_UI_MARK marks them) into its
// final picture after the scene, and that picture is what the upscalers take: with DLSS / FSR / XeSS or an internal
// resolution below the window's, the HUD was drawn at the lower resolution and upscaled with the scene (blocky text
// and icons at DLSS Performance; smeared by the temporal ones). While upscaling, a layout's draws into that picture go
// to a layer of their own at the window's resolution instead (hud_redirect, begin_hud_pass), composited over the
// upscaled picture at the present (hud_composite). The layer holds the HUD over black with, in alpha, how much of
// what is under it shows through (starts at 1): each draw keeps its colour blend, its alpha blend becomes "dst x the
// colour's dst factor" (hud_blend) - so picture = scene x a + rgb gives what the game's own blending would have.
// CTOAD_HUD_LAYER=0: off (the HUD upscaled with the scene, as before).
static bool ui_mark;             // between CMD_UI_MARK 1 and 0
static uint64_t ui_anchored;     // (CMD_UI_MARK x1) the layout drawn, when anchored to the screen (hud_edge_shift)
static bool hud_want, pass_hud;  // the draw being made goes to the layer / the open pass is the layer's
static struct {
    bool on;                     // (decided at each present, for the frames after it)
    uint32_t w, h;               // the layer's size: the picture's in the window
    NvnTexture *target;          // the game's picture the layouts draw into
    uint64_t epoch;              // presents so far
    uint64_t written, drawn;     // the epoch the layer / the target (a draw not to the layer) was last drawn in (+1)
} hud;
static TexBackend *post_image(int i, uint32_t w, uint32_t h);
static VkImageView post_view(TexBackend *d);
static void hud_flush(VkCommandBuffer cb, NvnTexture *t);

// ================================================================== render passes
static VkFormat pass_color[8], pass_depth, pass_stencil;
static uint32_t pass_ncolor, pass_samples = 1, pass_w, pass_h;
static bool pass_color_drawn;
static int debug_pass_no;

// Redundant-state filter: what draw() last set in the current command buffer, so unchanged pipeline binds, dynamic
// state and vertex / index buffer binds are not recorded again (a draw used to issue ~20 vkCmd* calls; most repeat the
// previous draw's). Forgotten (ss_forget) whenever something else may have recorded state: a new command buffer, a new
// render pass (present, ImGui, post-processing and copies all run between game passes) and the clear pipeline.
// Descriptor sets are not filtered: every draw writes new ones (sharing identical sets within a submission was tried:
// a third matched, but comparing them cost more than allocating and writing them on NVIDIA).
// CTOAD_VK_STATE_FILTER=0: every draw sets everything, as before.
enum { SS_PIPE = 1 << 0, SS_DT = 1 << 1, SS_DW = 1 << 2, SS_DOP = 1 << 3, SS_STEN = 1 << 4, SS_SFACE0 = 1 << 5, SS_SFACE1 = 1 << 6,
       SS_BC = 1 << 7, SS_CULL = 1 << 8, SS_FF = 1 << 9, SS_TOPO = 1 << 10, SS_PRE = 1 << 11, SS_DBE = 1 << 12, SS_DB = 1 << 13,
       SS_VP = 1 << 14, SS_SC = 1 << 15, SS_IB = 1 << 16, SS_AK = 1 << 17 };
static struct {
    uint32_t known;  // SS_* bits: the value below is what the command buffer has
    uint32_t vb_known;  // per vertex binding
    VkPipeline pipe;
    VkBool32 dt, dw, sten, pre, dbe;
    VkCompareOp dop;
    uint32_t sface[2][7];  // fail, pass, depth fail, compare, compare mask, write mask, reference
    float bc[4], db[3];
    VkCullModeFlags cull;
    VkFrontFace ff;
    VkPrimitiveTopology topo;
    VkViewport vp;
    VkRect2D sc;
    VkBuffer ib; VkDeviceSize io; VkIndexType it;
    VkBuffer vb[17]; VkDeviceSize vo[17];
    uint32_t ak[4];  // vertex attribute kinds (push constant: translate.c vattr)
} ss;
static int ss_on = -1;
static void ss_forget(void) { ss.known = 0; ss.vb_known = 0; }
static bool ss_enabled(void) {
    if (ss_on < 0) { const char *e = getenv("CTOAD_VK_STATE_FILTER"); ss_on = !e || atoi(e) != 0; }
    return ss_on;
}
// true: the state must be recorded (and is remembered as known)
static inline bool ss_need(uint32_t bit, bool same) {
    if (ss_on && (ss.known & bit) && same) return false;
    ss.known |= bit;
    return true;
}

// Debug frames: a float depth target's range, logged, and saved as grey (min black, max white) next to the pass dumps.
static void debug_depth_dump(TexBackend *b, const char *path) {
    if (!b || !b->image || (b->format != VK_FORMAT_D32_SFLOAT && b->format != VK_FORMAT_D32_SFLOAT_S8_UINT)) return;
    uint32_t w = b->width, h = b->height;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkSpan out = vk_readback((uint64_t)w * h * 4);
    VkBufferImageCopy cp = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &cp);
    renderer_flush();
    const float *d = out.ptr;
    float mn = 1e30f, mx = -1e30f;
    uint64_t ones = 0, zeros = 0, n = (uint64_t)w * h;
    for (uint64_t i = 0; i < n; i++) {
        float v = d[i];
        if (v < mn) mn = v;
        if (v > mx) mx = v;
        ones += v == 1.0f;
        zeros += v == 0.0f;
    }
    LOG("[vk] %s: depth %ux%u min %.9g max %.9g, %.1f%% at 1.0, %.1f%% at 0.0\n", path, w, h, mn, mx, 100.0 * ones / n, 100.0 * zeros / n);
    uint8_t *rgba = malloc(n * 4);
    float span = mx > mn ? mx - mn : 1.0f;
    for (uint64_t i = 0; i < n; i++) {
        uint8_t g = (uint8_t)((d[i] - mn) / span * 255.0f + 0.5f);
        rgba[i * 4] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = g;
        rgba[i * 4 + 3] = 255;
    }
    vk_save_png(path, rgba, w, h);
    free(rgba);
}

// Debug frames: level 0 of a small color image as the GPU has it (any type, 4-byte texels): its first words and how
// many are non-zero.
static void debug_tex_readback(TexBackend *b, const char *what) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    uint32_t w = b->width, h = b->height, d = b->depth ? b->depth : 1, layers = b->layers ? b->layers : 1;
    uint64_t n = (uint64_t)w * h * d * layers;
    if (n > 65536) return;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkSpan out = vk_readback(n * 16);  // (room for 16-byte texels)
    VkBufferImageCopy cp = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, layers}, .imageExtent = {w, h, d}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &cp);
    renderer_flush();
    const uint32_t *p = out.ptr;
    uint64_t nz = 0;
    for (uint64_t i = 0; i < n; i++) nz += p[i] != 0;
    LOG("[draw]   %s image %ux%ux%u x%u fmt %d: %llu/%llu words non-zero:", what, w, h, d, layers, (int)b->format,
        (unsigned long long)nz, (unsigned long long)n);
    for (int i = 0; i < 12 && i < (int)n; i++) LOG(" %08x", p[i]);
    LOG("\n");
}

// Debug frames, CTOAD_RAW_AT_FS=<fragment program address>: at the first draw of that program, every fragment
// texture and color target 0 (before and after the draw) as raw level-0 texels into build/raw_*.bin, for analysis
// offline (header: "RAWT", width, height, VkFormat, bytes per texel; then the rows).
static uint32_t vk_texel_bytes(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_UNORM: return 1;
    case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R16_SFLOAT: case VK_FORMAT_R16_UNORM: return 2;
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R16G16_SNORM:
    case VK_FORMAT_R32_SFLOAT: return 4;
    case VK_FORMAT_R16G16B16A16_SFLOAT: return 8;
    case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
    default: return 0;
    }
}

static void debug_raw_dump(TexBackend *b, const char *path) {
    bool depth = b && (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT);  // (depth: the depth aspect, 4 bytes a texel)
    uint32_t bpt = !b ? 0 : depth ? 4 : vk_texel_bytes(b->format);
    if (!bpt || !b->image || (!depth && (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT))) {
        LOG("[vk] raw %s: not dumped (format %d)\n", path, b ? (int)b->format : -1);
        return;
    }
    for (uint32_t lv = 0; lv < (b->levels ? b->levels : 1); lv++) {  // (level 0: <path>, the others: <path>.lvN)
        uint32_t w = b->width >> lv ? b->width >> lv : 1, h = b->height >> lv ? b->height >> lv : 1;
        uint32_t dd = b->depth > 1 ? (b->depth >> lv ? b->depth >> lv : 1) : 1;  // (3D: all slices, height dd times)
        uint64_t size = (uint64_t)w * h * dd * bpt;
        vk_end_pass();
        st.rt_dirty = true;  // (the next draw begins the pass again)
        VkCommandBuffer cb = vk_cmd();
        vk_full_barrier(cb);
        VkSpan out = vk_readback(size);
        VkBufferImageCopy cp = {.bufferOffset = out.off,
                                .imageSubresource = {depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, lv, 0, 1},
                                .imageExtent = {w, h, dd}};
        vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &cp);
        renderer_flush();
        char p[300];
        if (lv) snprintf(p, sizeof p, "%s.lv%u", path, lv);
        else snprintf(p, sizeof p, "%s", path);
        FILE *f = fopen(p, "wb");
        if (!f) return;
        uint32_t hdr[5] = {0x54574152u, w, h * dd, (uint32_t)b->format, bpt};
        fwrite(hdr, 4, 5, f);
        fwrite(out.ptr, 1, size, f);
        fclose(f);
        LOG("[vk] raw %s: %ux%u format %d (levels %u, layers %u)\n", p, w, h, (int)b->format, b->levels, b->layers);
    }
}

// Debug frames, CTOAD_WATCH_MAX=<value>: after every draw into an R11G11B10F target, the target read back; the
// draws that first put a channel above <value> (and each later one that doubles the maximum) are logged with their
// programs and the pixel (which draw makes the absurdly bright spots).
static float uf_bits(uint32_t v, int mbits) {
    uint32_t e = (v >> mbits) & 31, m = v & ((1u << mbits) - 1);
    if (e == 31) return INFINITY;
    return e ? ldexpf(1.0f + (float)m / (float)(1u << mbits), (int)e - 15) : ldexpf((float)m / (float)(1u << mbits), -14);
}
static void debug_watch_max(void) {
    static float limit = -1;
    if (limit < 0) { const char *e = getenv("CTOAD_WATCH_MAX"); limit = e ? (float)atof(e) : 0; }
    if (limit <= 0 || !st.rt.ncolor || !st.rt.color[0] || !st.rt.color[0]->backend) return;
    TexBackend *b = st.rt.color[0]->backend;
    if (b->format != VK_FORMAT_B10G11R11_UFLOAT_PACK32 || !b->image) return;
    vk_end_pass();
    st.rt_dirty = true;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    uint64_t n = (uint64_t)b->width * b->height;
    VkSpan out = vk_readback(n * 4);
    VkBufferImageCopy cp = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .imageExtent = {b->width, b->height, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &cp);
    renderer_flush();
    const uint32_t *p = out.ptr;
    float mx = 0;
    uint64_t at = 0, over = 0;
    for (uint64_t i = 0; i < n; i++) {
        float r = uf_bits(p[i] & 0x7FF, 6), g = uf_bits((p[i] >> 11) & 0x7FF, 6), bl = uf_bits((p[i] >> 22) & 0x3FF, 5);
        float c = r > g ? (r > bl ? r : bl) : (g > bl ? g : bl);
        if (c > limit) over++;
        if (c > mx) mx = c, at = i;
    }
    static const TexBackend *last_b;
    static float last_mx;
    if (b != last_b) last_mx = 0, last_b = b;
    if (mx > limit && mx > 2 * last_mx)
        LOG("[watch] %ux%u max %.1f at (%llu,%llu), %llu texels over %g, after vs=%llx fs=%llx\n", b->width, b->height, mx,
            (unsigned long long)(at % b->width), (unsigned long long)(at / b->width), (unsigned long long)over, limit,
            (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr);
    if (mx > last_mx) last_mx = mx;
}

// CTOAD_TEX_TRACE=<texel address hex>:<from frame>:<to frame>: after every draw, copy and clear in that window,
// level 0 / layer 0 of the textures with that storage address read back; each change of its checksum is logged with
// what ran (which operation overwrites a texture).
NvnTexture *tex_trace_find(uint64_t addr);  // (objects.c)
void debug_tex_trace(const char *what) {
    static unsigned long long addr = ~0ull, from, to;
    if (addr == ~0ull) {
        const char *e = getenv("CTOAD_TEX_TRACE");
        addr = 0;
        if (e) sscanf(e, "%llx:%llu:%llu", &addr, &from, &to);
    }
    uint64_t f = renderer_present_count();
    if (!addr || f < from || f > to) return;
    static int per_op = -1;  // (without CTOAD_TEX_TRACE_OPS=1 once per frame, at present: then narrow the window)
    if (per_op < 0) per_op = getenv("CTOAD_TEX_TRACE_OPS") != NULL;
    if (!per_op && strcmp(what, "present")) return;
    NvnTexture *t = tex_trace_find(addr);
    TexBackend *b = t ? t->backend : NULL;
    uint32_t bpt = b ? vk_texel_bytes(b->format) : 0;
    if (!bpt || !b->image) return;
    uint64_t size = (uint64_t)b->width * b->height * bpt;
    bool reopen = in_pass;
    vk_end_pass();
    if (reopen) st.rt_dirty = true;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkSpan out = vk_readback(size);
    VkBufferImageCopy cp = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .imageExtent = {b->width, b->height, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &cp);
    renderer_flush();
    uint64_t h = 0xcbf29ce484222325ull;
    const uint8_t *p = out.ptr;
    for (uint64_t i = 0; i < size; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    static uint64_t last;
    if (h != last) {
        uint64_t sat = 0;  // (RGBA8: texels at alpha 255, the RGBM symptom; R11G11B10F: the largest channel)
        float mx = 0;
        if (b->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32)
            for (uint64_t i = 0; i < size / 4; i++) {
                uint32_t v = ((const uint32_t *)p)[i];
                float r = uf_bits(v & 0x7FF, 6), g = uf_bits((v >> 11) & 0x7FF, 6), bl = uf_bits((v >> 22) & 0x3FF, 5);
                if (r > mx) mx = r;
                if (g > mx) mx = g;
                if (bl > mx) mx = bl;
            }
        else if (bpt == 4) for (uint64_t i = 3; i < size; i += 4) sat += p[i] == 255;
        LOG("[textrace] frame %llu %s: %p level 0 layer 0 changed (%016llx, %llu texels at alpha 255, max %.1f) vs=%llx fs=%llx\n",
            (unsigned long long)f, what, (void *)t, (unsigned long long)h, (unsigned long long)sat, mx,
            st.program ? (unsigned long long)st.program->stages[0].code_addr : 0ull,
            st.program ? (unsigned long long)st.program->stages[1].code_addr : 0ull);
        last = h;
    }
}

static int raw_state;  // 1: the textures and the target before are written, the target after is due
static char raw_prefix[32] = "build/raw_";  // (the n-th dump of a run: build/raw<n>_...)
static void debug_raw_after(void) {
    if (raw_state != 1) return;
    char path[64];
    snprintf(path, sizeof path, "%starget_after.bin", raw_prefix);
    if (st.rt.ncolor && st.rt.color[0] && st.rt.color[0]->backend) debug_raw_dump(st.rt.color[0]->backend, path);
    raw_state = 2;
}

// CTOAD_PROBE=grid: the same over an 8 x 6 grid of points spread over whatever color target 0 is (the centres of
// its cells), 8 bytes each; one line per draw that changed any: the cells (column,row) with old -> new. For finding
// which draw paints something on screen without knowing where it will be.
enum { PG_W = 8, PG_H = 6, PG_N = PG_W * PG_H };
static void debug_probe_grid(void) {
    if (!st.rt.ncolor || !st.rt.color[0] || !st.rt.color[0]->backend) return;
    extern __thread bool g_twin_redirect;
    TexBackend *b = g_twin_redirect ? vk_tex(st.rt.color[0], true) : st.rt.color[0]->backend;
    if ((b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT) || b->width < PG_W || b->height < PG_H) return;
    vk_end_pass();
    st.rt_dirty = true;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkSpan out = vk_readback(PG_N * 16);
    VkBufferImageCopy cp[PG_N];
    for (int i = 0; i < PG_N; i++)
        cp[i] = (VkBufferImageCopy){.bufferOffset = out.off + (VkDeviceSize)i * 16, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                    .imageOffset = {(int32_t)((2 * (i % PG_W) + 1) * b->width / (2 * PG_W)),
                                                    (int32_t)((2 * (i / PG_W) + 1) * b->height / (2 * PG_H)), 0},
                                    .imageExtent = {1, 1, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, PG_N, cp);
    renderer_flush();
    static uint64_t last[PG_N];
    static const TexBackend *last_b;
    char line[2400];
    int n = 0, changed = 0;
    for (int i = 0; i < PG_N; i++) {
        uint64_t v = *(const uint64_t *)((const uint8_t *)out.ptr + i * 16);
        uint64_t was = b == last_b ? last[i] : 0;
        if (v != was && n < (int)sizeof line - 64) {
            n += snprintf(line + n, sizeof line - n, " (%d,%d)%llx>%llx", i % PG_W, i / PG_W, (unsigned long long)was, (unsigned long long)v);
            changed++;
        }
        last[i] = v;
    }
    if (changed)
        LOG("[probe] %ux%u after vs=%llx fs=%llx: %d cells%s\n", b->width, b->height,
            (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr, changed,
            b == last_b ? line : " (new target)");
    last_b = b;
}

// Debug frames, CTOAD_PROBE=x,y[,target]: after every draw, one texel of that color target read back; a change is
// logged with the draw's programs (which draw paints a broken spot).
// Debug frames, CTOAD_PROBE_RG16F=1: after every draw into an RG16F colour target (format 0x11: the fluid surfaces'
// wave maps), the whole target read back; its largest |value| per channel and where, and how many texels aren't 0
static float dbg_h2f(uint16_t h) {
    uint32_t s = (uint32_t)(h & 0x8000) << 16, e = (h >> 10) & 0x1F, m = h & 0x3FF, u;
    if (!e) { float d = m * 5.9604644775390625e-8f; return s ? -d : d; }
    u = e == 31 ? (s | 0x7F800000u | (m << 13)) : (s | ((e + 112) << 23) | (m << 13));
    float f;
    memcpy(&f, &u, 4);
    return f;
}
static void debug_rg16f_max(void) {
    static int on = -1;
    if (on < 0) on = getenv("CTOAD_PROBE_RG16F") != NULL;
    if (!on || !st.rt.ncolor || !st.rt.color[0] || st.rt.color[0]->format != 0x11 || !st.rt.color[0]->backend) return;
    TexBackend *b = st.rt.color[0]->backend;
    if ((b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT) || b->width > 1024 || b->height > 1024) return;
    vk_end_pass();
    st.rt_dirty = true;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    uint64_t n = (uint64_t)b->width * b->height;
    VkSpan out = vk_readback(n * 4);
    VkBufferImageCopy cp = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .imageExtent = {b->width, b->height, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &cp);
    renderer_flush();
    const uint16_t *px = out.ptr;
    float mx[2] = {0, 0};
    uint64_t at[2] = {0, 0}, nonzero = 0;
    for (uint64_t i = 0; i < n; i++)
        for (int c = 0; c < 2; c++) {
            float v = fabsf(dbg_h2f(px[i * 2 + c]));
            if (v > mx[c]) mx[c] = v, at[c] = i;
            if (c == 0 && (px[i * 2] | px[i * 2 + 1])) nonzero++;
        }
    LOG("[rg16f] flags %#x stride %llu addr %llx\n", st.rt.color[0]->flags, (unsigned long long)st.rt.color[0]->stride,
        (unsigned long long)st.rt.color[0]->addr);
    LOG("[rg16f] %ux%u %p after vs=%llx fs=%llx: max |r| %g (r %g g %g there) at (%llu,%llu), |g| %g at (%llu,%llu), %llu texels not 0\n",
        b->width, b->height, (void *)st.rt.color[0], (unsigned long long)st.program->stages[0].code_addr,
        (unsigned long long)st.program->stages[1].code_addr, mx[0], dbg_h2f(px[at[0] * 2]), dbg_h2f(px[at[0] * 2 + 1]),
        (unsigned long long)(at[0] % b->width),
        (unsigned long long)(at[0] / b->width), mx[1], (unsigned long long)(at[1] % b->width),
        (unsigned long long)(at[1] / b->width), (unsigned long long)nonzero);
}

static void debug_probe(void) {
    static int px = -1, py, att, grid;
    if (px == -1) {
        const char *e = getenv("CTOAD_PROBE");
        px = -2;
        if (e && !strcmp(e, "grid")) grid = 1;
        else if (e) sscanf(e, "%d,%d,%d", &px, &py, &att);
    }
    if (grid) { debug_probe_grid(); return; }
    if (px < 0 || att >= st.rt.ncolor || !st.rt.color[att] || !st.rt.color[att]->backend) return;
    extern __thread bool g_twin_redirect;  // (a replay draws into twins)
    TexBackend *b = g_twin_redirect ? vk_tex(st.rt.color[att], true) : st.rt.color[att]->backend;
    if ((uint32_t)px >= b->width || (uint32_t)py >= b->height || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    vk_end_pass();
    st.rt_dirty = true;  // (the next draw begins the pass again)
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkSpan out = vk_readback(16);
    VkBufferImageCopy cp = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .imageOffset = {px, py, 0}, .imageExtent = {1, 1, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &cp);
    renderer_flush();
    static uint32_t last;
    static const TexBackend *last_b;
    uint32_t v = *(const uint32_t *)out.ptr;
    if (b != last_b || v != last)
        LOG("[probe] %ux%u target %d (%d,%d): %08x -> %08x after vs=%llx fs=%llx\n", b->width, b->height, att, px, py,
            b == last_b ? last : 0, v, (unsigned long long)st.program->stages[0].code_addr,
            (unsigned long long)st.program->stages[1].code_addr);
    last = v, last_b = b;
}

static NvnTexture *dbg_color[8], *dbg_depth;  // debug frames: the open pass's attachments (begin_pass)
static int dbg_ncolor, dbg_draws;
static void vk_end_pass_at(int line);
void vk_end_pass(void) { vk_end_pass_at(0); }
#define vk_end_pass() vk_end_pass_at(__LINE__)
static NvnTexture *pass_lin[8];  // the open pass's linear colour targets (a pitch, in the guest heap): written back
static int pass_nlin;
static void linear_writeback(void);
static bool fb_disjoint_barrier;  // (resolve_feedback) a barrier since the last pass ended: earlier passes' writes visible
static void vk_end_pass_at(int line) {
    if (!in_pass) return;
    if (prof && line < 4096) prof_end_line[line]++;
    vkCmdEndRendering(vk_cmd());
    in_pass = false;
    fb_disjoint_barrier = false;
    if (pass_nlin) linear_writeback();
    split_if_pending();
    // (the pass's own attachments, from begin_pass: st.rt may already hold the next pass's targets; none while probing:
    // every draw ends its pass then)
    static int probing = -1;  // (CTOAD_DEBUG_NO_DUMPS=1: the log only, e.g. over many frames)
    if (probing < 0) probing = getenv("CTOAD_PROBE") || getenv("CTOAD_DEBUG_NO_DUMPS");
    static int depth_dumps = -1;  // (CTOAD_DEBUG_DEPTH: depth-only passes too, as pass_NNN_d.png)
    if (depth_dumps < 0) depth_dumps = getenv("CTOAD_DEBUG_DEPTH") != NULL;
    bool color = dbg_ncolor && dbg_color[0] && dbg_color[0]->backend, depth_only = !color && depth_dumps && dbg_depth && dbg_depth->backend;
    if (g_debug_frame && !probing && (color || depth_only)) {
        char path[256];
        static uint64_t debug_pass_frame = ~0ull;
        static int multi = -1;
        if (multi < 0) multi = getenv("CTOAD_DEBUG_FRAMES") != NULL;
        if (multi && renderer_present_count() != debug_pass_frame) { debug_pass_frame = renderer_present_count(); debug_pass_no = 0; }
        if (multi) snprintf(path, sizeof path, "build/pass_%llu_%03d.png", (unsigned long long)debug_pass_frame, debug_pass_no);
        else snprintf(path, sizeof path, "build/pass_%03d.png", debug_pass_no);
        LOG("[vk] end of pass %d (%d draws)\n", debug_pass_no, dbg_draws);
        if (color) renderer_save_texture_tex(dbg_color[0]->backend, path);
        for (int i = 1; i < dbg_ncolor; i++)  // (the other targets of an MRT pass: pass_NNN_cI.png)
            if (dbg_color[i] && dbg_color[i]->backend) {
                size_t n = strlen(path) - 4;
                snprintf(path + n, sizeof path - n, "_c%d.png", i);
                renderer_save_texture_tex(dbg_color[i]->backend, path);
                path[n] = 0, strcat(path, ".png");
            }
        if (dbg_depth && dbg_depth->backend && getenv("CTOAD_DEBUG_DEPTH")) {  // pass_NNN_d.png
            size_t n = strlen(path) - 4;
            snprintf(path + n, sizeof path - n, "_d.png");
            debug_depth_dump(dbg_depth->backend, path);
        }
        debug_pass_no++;
    }
}

static uint32_t level_extent(uint32_t v, uint32_t lv) { v >>= lv; return v ? v : 1; }

static void begin_hud_pass(VkCommandBuffer cb);
static void begin_pass(void) {
    if (in_pass && !st.rt_dirty && pass_hud == hud_want) return;
    vk_end_pass();
    if (dl_on == 2) renderer_flush();  // (CTOAD_VK_DEVLOST_TRACE=2: each pass its own submission)
    st.rt_dirty = false;
    {   // (arrival_submit) this many passes in the submission: it is handed to the GPU when this pass ends
        int every = arrival_submit_every();
        if (every && ++sub_passes >= every) g_split_pending = true;
    }
    chain_guard++;
    VkCommandBuffer cb = vk_cmd();
    chain_guard--;
    {   // (arrival_barriers) a pass into chain_t's chain_level only: no barrier when the chain says none is needed
        bool in_chain = chain_valid && !st.rt.depth && st.rt.ncolor > 0;
        for (int i = 0; in_chain && i < st.rt.ncolor; i++)
            in_chain = st.rt.color[i] == chain_t && st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) &&
                       st.rt.cview[i].base_level == chain_level;
        if (!in_chain) chain_valid = false;
        if (!(in_chain && chain_skip_barrier && arrival_barriers())) vk_full_barrier(cb);  // passes, copies and dispatches see each other's results
        chain_skip_barrier = false;
    }
    pass_hud = hud_want;
    if (pass_hud) { begin_hud_pass(cb); return; }
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] && st.rt.color[i] == hud.target) {
            if (hud.written == hud.epoch + 1) hud_flush(cb, hud.target);
            hud.drawn = hud.epoch + 1;
        }
    {
        NvnTexture *t0n = st.rt.ncolor ? st.rt.color[0] : NULL;
        dl_note("pass %d color %ux%u fmt %#x depth %p", st.rt.ncolor, t0n ? t0n->width : 0, t0n ? t0n->height : 0, t0n ? t0n->format : 0,
                (void *)st.rt.depth);
    }
    if (g_gpuprof_frame) {
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        gp_mark(cb, "pass: %d color %ux%u fmt %#x, depth %s", st.rt.ncolor, t0 ? t0->width : 0, t0 ? t0->height : 0,
                t0 ? t0->format : 0, st.rt.depth ? "yes" : "no");
    }
    VkRenderingAttachmentInfo ca[8], da = {0}, sa = {0};
    uint32_t w = 0, minw = UINT32_MAX, minh = UINT32_MAX;  // w: first attachment seen
    pass_ncolor = (uint32_t)st.rt.ncolor;
    pass_samples = 1;
    for (int i = 0; i < st.rt.ncolor; i++) {
        NvnTexture *t = st.rt.color[i];
        ca[i] = (VkRenderingAttachmentInfo){.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        pass_color[i] = VK_FORMAT_UNDEFINED;
        if (!t) continue;
        renderer_mark_gpu_owned(t);
        if (((t->flags & 0x10) || t->stride) && log_linear()) {  // (a linear texture drawn into: the CPU may read it - PaintObj)
            static int n;
            if (n++ < 200) LOG("[linear] draw into linear %p addr %llx %ux%u f%#x stride %llu (frame %llu)\n", (void *)t,
                               (unsigned long long)t->addr, t->width, t->height, t->format, (unsigned long long)t->stride,
                               (unsigned long long)renderer_present_count());
        }
        if ((t->target == 8 || t->target == 9) && getenv("CTOAD_LOG_CUBES")) {  // (who draws into cube maps)
            static int n;
            const NvnTextureView *cv = &st.rt.cview[i];
            if (n++ < 20000)
                LOG("[cube] draw target %p addr %llx %ux%u f%#x: view %s level %u layer %u (frame %llu)\n", (void *)t,
                    (unsigned long long)t->addr, t->width, t->height, t->format, st.rt.has_cview[i] ? "yes" : "no",
                    (cv->setmask & 1) ? cv->base_level : 0, (cv->setmask & 2) ? cv->min_layer : 0,
                    (unsigned long long)renderer_present_count());
        }
        VkImageView v = vk_view(t, &st.rt.cview[i], st.rt.has_cview[i], true, TEXTYPE_2D);
        TexBackend *b = t->backend;
        if (!v) continue;
        ca[i].imageView = v;
        ca[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        bool fresh = (int)renderer_texture_level_fresh(t) | (int)renderer_texture_frame_fresh(t);  // both: each marks its state
        if (renderer_texture_first_write(t) || fresh) {
            ca[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            ca[i].clearValue.color.float32[3] = fresh ? 0.0f : 1.0f;
        }
        pass_color[i] = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4) && vk_format(t->format) == b->format
                      ? vk_format(st.rt.cview[i].format) : b->format;
        uint32_t lv = st.rt.has_cview[i] && (st.rt.cview[i].setmask & 1) ? st.rt.cview[i].base_level : 0;
        uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
        if (!w) { renderer_texture_scale(t, &pass_sx, &pass_sy); w = ew; }
        if (ew < minw) minw = ew;
        if (eh < minh) minh = eh;
        pass_samples = b->samples;
    }
    pass_depth = pass_stencil = VK_FORMAT_UNDEFINED;
    bool has_d = false, has_s = false;
    if (st.rt.depth) {
        renderer_mark_gpu_owned(st.rt.depth);
        VkImageView v = vk_view(st.rt.depth, &st.rt.dview, st.rt.has_dview, true, TEXTYPE_2D);
        TexBackend *b = st.rt.depth->backend;
        if (v && renderer_format_is_depth(st.rt.depth->format)) {
            VkRenderingAttachmentInfo a = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
                                           .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                           .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
            if (b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) { da = a; has_d = true; pass_depth = b->format; }
            if (b->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) { sa = a; has_s = true; pass_stencil = b->format; }
            uint32_t lv = st.rt.has_dview && (st.rt.dview.setmask & 1) ? st.rt.dview.base_level : 0;
            uint32_t ew = level_extent(b->width, lv), eh = level_extent(b->height, lv);
            if (!w) { renderer_texture_scale(st.rt.depth, &pass_sx, &pass_sy); w = ew; }
            if (ew < minw) minw = ew;
            if (eh < minh) minh = eh;
            if (!pass_ncolor) pass_samples = b->samples;
        }
    }
    if (!w) { pass_sx = pass_sy = 1; minw = minh = 16; }
    {   // (output resolution) every attachment of a pass needs the same scale: one at another scale clips the render area
        // to the smaller one - the scene in a corner of the image (output_scale_texture misses a target)
        static int nmixed;
        float asx, asy;
        for (int i = 0; i < st.rt.ncolor + 1 && nmixed < 20; i++) {
            NvnTexture *t = i < st.rt.ncolor ? st.rt.color[i] : st.rt.depth;
            if (!t || !t->backend) continue;
            renderer_texture_scale(t, &asx, &asy);
            if (asx != pass_sx || asy != pass_sy)
                LOG("[scale] pass mixes scales: %s %d %ux%u f%#x flags %#x target %u at %.3f, pass at %.3f\n",
                    i < st.rt.ncolor ? "color" : "depth", i, t->width, t->height, t->format, t->flags, t->target, asx, pass_sx), nmixed++;
        }
    }
    pass_w = minw; pass_h = minh;
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {minw, minh}}, .layerCount = 1,
                          .colorAttachmentCount = pass_ncolor, .pColorAttachments = ca,
                          .pDepthAttachment = has_d ? &da : NULL, .pStencilAttachment = has_s ? &sa : NULL};
    vk_checkpoint(cb, "pass %d color, %ux%u, depth %p", pass_ncolor, minw, minh, (void *)st.rt.depth);
    vkCmdBeginRendering(cb, &ri);
    ss_forget();  // (whatever ran between the passes may have set its own state)
    pass_nlin = 0;
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) {
        NvnTexture *t = st.rt.color[i];
        if (t && (t->flags & 0x10) && t->stride && t->addr >= HEAP_BASE && t->addr < HEAP_BASE + HEAP_MAX)
            pass_lin[pass_nlin++] = t;
    }
    if (g_debug_frame) {
        dbg_ncolor = st.rt.ncolor < 8 ? st.rt.ncolor : 8;
        for (int i = 0; i < dbg_ncolor; i++) dbg_color[i] = st.rt.color[i];
        dbg_depth = st.rt.depth;
        dbg_draws = 0;
    }
    in_pass = true;
    pass_color_drawn = false;
    pass_depth_written = pass_depth_sampled = false;
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    stat_passes++;
}

// The HUD layer's pass (begin_pass with hud_want): the layer instead of the game's picture, at its size - the draws'
// viewports and scissors scale to it as to any scaled target (pass_sx / pass_sy: the layer's size over the picture's).
static void begin_hud_pass(VkCommandBuffer cb) {
    NvnTexture *t = st.rt.color[0];
    TexBackend *d = post_image(7, hud.w, hud.h);
    bool clear = hud.written != hud.epoch + 1;  // (the first of this frame's)
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = post_view(d),
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    ca.clearValue.color.float32[3] = 1.0f;  // (nothing yet: all of the picture shows through)
    pass_ncolor = 1;
    for (int i = 0; i < 8; i++) pass_color[i] = VK_FORMAT_UNDEFINED;
    pass_color[0] = d->format;
    pass_depth = pass_stencil = VK_FORMAT_UNDEFINED;
    pass_samples = 1;
    pass_sx = (float)d->width / (float)t->width;
    pass_sy = (float)d->height / (float)t->height;
    pass_w = d->width, pass_h = d->height;
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {d->width, d->height}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    ss_forget();
    pass_nlin = 0;
    if (g_debug_frame) dbg_ncolor = 0, dbg_depth = NULL, dbg_draws = 0;
    in_pass = true;
    pass_color_drawn = false;
    pass_depth_written = pass_depth_sampled = false;
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    stat_passes++;
    hud.written = hud.epoch + 1;
}

// A layout's draw into the game's picture (its own screen-sized target, RGB10A2), while the layer is on
static bool hud_redirect(void) {
    if (!ui_mark || !hud.on || st.rt.ncolor != 1) return false;
    NvnTexture *t = st.rt.color[0];
    TexBackend *b = t ? t->backend : NULL;
    if (!t || !b || !b->scalable || t->format != 0x3D || t->target != 1 || t->samples > 1) return false;
    if (t->width != 1600 || t->height != 900) return false;  // (Odyssey's picture: not turned on for Captain Toad's 1920 x 1080)
    if (st.rt.has_cview[0] && (((st.rt.cview[0].setmask & 1) && st.rt.cview[0].base_level) ||
                               ((st.rt.cview[0].setmask & 2) && st.rt.cview[0].min_layer))) return false;
    if (hud.target != t) {
        if (hud.target) LOG("[hud] the layouts draw into another picture (%ux%u)\n", t->width, t->height);
        hud.target = t;
    }
    return true;
}

// (draw_, the HUD layer's pass) the colour blend as it was; the alpha keeps how much shows through: x the colour's
// destination factor
static void hud_blend(uint8_t blend[8], uint8_t *on, uint32_t *mask) {
    if (!(*mask & 7)) { *mask = 0; return; }  // (alpha only: nothing of the HUD)
    *mask |= 8;
    if (!*on) {  // replaces: nothing shows through
        static const uint8_t opaque[8] = {0, 2, 1, 1, 1, 1, 1, 0};
        memcpy(blend, opaque, 8);
        *on = 1;
        return;
    }
    uint8_t d = blend[2], a;
    switch (d) {
    case 1: case 2: case 5: case 6: case 0x63: case 0x64: a = d; break;  // zero, one, (1 -) src alpha, constants
    case 3: a = 5; break;    // src colour: as its alpha
    case 4: a = 6; break;
    case 0x61: a = 0x63; break;
    case 0x62: a = 0x64; break;
    default: {
        static int n;
        if (n++ < 5) LOG("[hud] a layout blend the layer can't keep (dst factor %#x): as over\n", d);
        a = 6;
    }
    }
    blend[3] = 1, blend[4] = a, blend[6] = 1;
}

// ---- the HUD at the edges of a wide picture (setting hud_position; the base's wide-screen hooks made the layouts' space
// wider, -640k..640k, and shows the 16:9 HUD in its middle). A layout anchored to the screen 
// whose panes stayed on one side of the middle in its last frame is moved by (k - 1) x 640 to that side: its corner
// of the 16:9 screen becomes the picture's corner. Its extent is gathered from its panes' ui2d vertex uniforms (the
// pane's rect through its model-view, layout units). A pane that covers the screen (stretched already) stays.
// The same in a picture narrower than 16:9 (16:10, 4:3, Fill on a handheld PC; k < 1): there the HUD keeps its shape
// across the picture's width and is shorter than it, centred - the counters sat (1 / k - 1) x 360 units below the top
// (135 lines of 1080 at 4:3, 40 of a handheld PC's 800). A layout whose panes stayed above or below the middle moves up
// or down by that much: to the picture's top or bottom edge, whatever the setting (it is for wide pictures).
// CTOAD_HUD_EDGES_Y=0: not in narrow pictures (as before).
#define HUD_NL 64
static struct { uint64_t id, frame; float lo, hi, plo, phi, cur, ylo, yhi, pylo, pyhi, cury; } hud_lay[HUD_NL];
static float hud_edge_extent(const float *u, uint64_t size, float *lo, float *hi, float *ylo, float *yhi) {
    if (!u || size != 560 || !(u[0] > 0)) return 0;
    float w = u[132], h = u[133], l = u[134], t = u[135];
    if (!(w > 0) || !(h > 0) || !(w < 1e5f) || !(h < 1e5f)) return 0;
    *lo = *ylo = 1e9f, *hi = *yhi = -1e9f;
    for (int i = 0; i < 4; i++) {
        float x = l + (i & 1 ? w : 0), y = t - (i & 2 ? h : 0), X = u[16] * x + u[17] * y + u[19], Y = u[20] * x + u[21] * y + u[23];
        *lo = fminf(*lo, X), *hi = fmaxf(*hi, X), *ylo = fminf(*ylo, Y), *yhi = fmaxf(*yhi, Y);
    }
    return 1;
}
// layout units to move this draw by, to the right (k > 1) or up (k < 1) (0: none)
static float hud_edge_shift(float k, float *up) {
    *up = 0;
    static int narrow = -1;
    if (narrow < 0) { const char *e = getenv("CTOAD_HUD_EDGES_Y"); narrow = !e || !*e || atoi(e) != 0; }
    bool wide = k > 1.01f, tall = k < 0.99f && narrow;
    // (the option - "HUD position (wide)" - is for wide pictures: Centered keeps a 16:9 box there. A narrow picture has
    // no such box to keep: its HUD always goes to the top and bottom edges)
    if (!ui_mark || !ui_anchored || !(tall || (wide && g_settings.hud_edges))) return 0;
    uint64_t frame = renderer_present_count();
    int i = 0, free_i = -1, old = 0;
    for (; i < HUD_NL && hud_lay[i].id != ui_anchored; i++) {
        if (!hud_lay[i].id && free_i < 0) free_i = i;
        if (hud_lay[i].frame < hud_lay[old].frame) old = i;
    }
    if (i == HUD_NL) {
        i = free_i >= 0 ? free_i : old;
        hud_lay[i] = (typeof(hud_lay[0])){ui_anchored, frame, 1e9f, -1e9f, 1e9f, -1e9f, 0, 1e9f, -1e9f, 1e9f, -1e9f, 0};
    }
    if (hud_lay[i].frame != frame) {  // a new frame: the last one's extent decides
        // (the last frame it was drawn in, however long ago: a layout skipped for a frame kept flipping between the
        // middle and the edge)
        if (hud_lay[i].lo <= hud_lay[i].hi) hud_lay[i].plo = hud_lay[i].lo, hud_lay[i].phi = hud_lay[i].hi;
        if (hud_lay[i].ylo <= hud_lay[i].yhi) hud_lay[i].pylo = hud_lay[i].ylo, hud_lay[i].pyhi = hud_lay[i].yhi;
        hud_lay[i].lo = hud_lay[i].ylo = 1e9f, hud_lay[i].hi = hud_lay[i].yhi = -1e9f, hud_lay[i].frame = frame;
        hud_lay[i].cur = hud_lay[i].cury = 0;
    }
    float lo, hi, ylo, yhi;
    const float *u = (const float *)(uintptr_t)st.ubuf[0][0].addr;
    bool pane = hud_edge_extent(u, st.ubuf[0][0].size, &lo, &hi, &ylo, &yhi);
    float kx = wide ? k : 1.0f;  // (the layouts' space is 1280 kx wide, 720 high)
    bool across = pane && hi - lo >= 1280 * kx - 40, over = pane && yhi - ylo >= 720 - 40;
    if (!pane) lo = ylo = 1e9f, hi = yhi = -1e9f;
    if (across) lo = -1e8f, hi = 1e8f;  // (a pane across the screen: a screen, not the HUD)
    if (over) ylo = -1e8f, yhi = 1e8f;
    hud_lay[i].lo = fminf(hud_lay[i].lo, lo), hud_lay[i].hi = fmaxf(hud_lay[i].hi, hi);
    hud_lay[i].ylo = fminf(hud_lay[i].ylo, ylo), hud_lay[i].yhi = fmaxf(hud_lay[i].yhi, yhi);
    // a pane moves when it and its layout's last frame are on one side; another draw (text: its own uniforms) goes with
    // the pane before it - the first draw of a layout, or one after a pane across the screen, stays (a menu's picture)
    float shift = hud_lay[i].cur;
    if (pane) {  // (the HUD's own layouts only - by its middle; not one across the screen, nor a pane that is)
        float plo = hud_lay[i].plo, phi = hud_lay[i].phi, mid = (plo + phi) * 0.5f;
        bool known = wide && plo <= phi && phi - plo < 1280 * kx - 40 && !across;
        bool left = known && mid < -100, right = known && mid > 100;
        shift = hud_lay[i].cur = left ? -(k - 1) * 640.0f : right ? (k - 1) * 640.0f : 0;
        // (narrow: a pane across the width - a band along the bottom or top, stretched to the edge by draw_ - stays too)
        float pylo = hud_lay[i].pylo, pyhi = hud_lay[i].pyhi, ymid = (pylo + pyhi) * 0.5f;
        bool yknown = tall && pylo <= pyhi && pyhi - pylo < 720 - 40 && !over && hi - lo < 1280 - 40;
        bool below = yknown && ymid < -100, above = yknown && ymid > 100;
        hud_lay[i].cury = above ? (1 / k - 1) * 360.0f : below ? -(1 / k - 1) * 360.0f : 0;
    }
    *up = hud_lay[i].cury;
    static int lg = -1;
    if (lg < 0) lg = getenv("CTOAD_LOG_HUD_EDGES") != NULL;
    if (lg && frame % 120 == 0)
        LOG("[hud-edge] frame %llu layout %llx draw %s x %.0f..%.0f y %.0f..%.0f (size %llu), last frame x %.0f..%.0f y %.0f..%.0f: shift %.0f up %.0f\n",
            (unsigned long long)frame, (unsigned long long)ui_anchored, u && st.ubuf[0][0].size == 560 ? "pane" : "other",
            lo, hi, ylo, yhi, (unsigned long long)st.ubuf[0][0].size, hud_lay[i].plo, hud_lay[i].phi, hud_lay[i].pylo, hud_lay[i].pyhi,
            shift, *up);
    return shift;
}

static void pass_size(int *w, int *h) {
    *w = *h = 0;
    for (int i = 0; i < st.rt.ncolor && !*w; i++)
        if (st.rt.color[i]) { *w = (int)st.rt.color[i]->width; *h = (int)st.rt.color[i]->height; }
    if (!*w && st.rt.depth) { *w = (int)st.rt.depth->width; *h = (int)st.rt.depth->height; }
    *w = (int)lroundf(*w * pass_sx);
    *h = (int)lroundf(*h * pass_sy);
}

static VkRect2D scissor_rect(void) {
    int w, h;
    pass_size(&w, &h);
    if (!w) return (VkRect2D){{0, 0}, {pass_w, pass_h}};
    int x = st.scissor[0][0], y = st.scissor[0][1], sw = st.scissor[0][2], sh = st.scissor[0][3];
    if (vp_sx != 1 || vp_sy != 1 || vp_ox != 0 || vp_oy != 0) {
        double x0 = floor(x * (double)vp_sx + vp_ox), y0 = floor(y * (double)vp_sy + vp_oy);
        double x1 = ceil(((double)x + sw) * vp_sx + vp_ox), y1 = ceil(((double)y + sh) * vp_sy + vp_oy);
        if (sw >= 16384) x1 = 1e9;
        if (sh >= 16384) y1 = 1e9;
        if (x1 > 1e9) x1 = 1e9;
        if (y1 > 1e9) y1 = 1e9;
        x = (int)x0; y = (int)y0; sw = (int)(x1 - x0); sh = (int)(y1 - y0);
    }
    if (x < 0) { sw += x; x = 0; }
    if (y < 0) { sh += y; y = 0; }
    if (w > (int)pass_w) w = (int)pass_w;
    if (h > (int)pass_h) h = (int)pass_h;
    if (x >= w || y >= h) { x = y = 0; sw = sh = 0; }
    if (x + sw > w) sw = w - x;
    if (y + sh > h) sh = h - y;
    if (sw < 0) sw = 0;
    if (sh < 0) sh = 0;
    return (VkRect2D){{x, y}, {(uint32_t)sw, (uint32_t)sh}};
}

static void apply_scissor(void) {
    VkRect2D r = scissor_rect();
    if (!ss_need(SS_SC, !memcmp(&r, &ss.sc, sizeof r))) return;
    ss.sc = r;
    D_scissor(dq_mode ? vk_cmd_raw() : vk_cmd(), &r);
}

// Metal convention (y up in NDC, origin top-left) through a negative-height viewport.
static void set_viewport(float x, float y, float w, float h, float zn, float zf) {
    if (w <= 0) w = 1;
    if (h == 0) h = 1;
    VkViewport vp = {x, y + h, w, -h, fminf(fmaxf(zn, 0), 1), fminf(fmaxf(zf, 0), 1)};
    if (!ss_need(SS_VP, !memcmp(&vp, &ss.vp, sizeof vp))) return;
    ss.vp = vp;
    D_viewport(dq_mode ? vk_cmd_raw() : vk_cmd(), &vp);
}

// ================================================================== clears
static VkPipelineLayout pc_layout(void) {  // push constants only (clears)
    static VkPipelineLayout l;
    if (!l) {
        VkPushConstantRange r = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .pushConstantRangeCount = 1,
                                         .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    }
    return l;
}

static const VkDynamicState DYN[] = {
    VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
    VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
    VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
    VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE};
#define NDYN (sizeof DYN / sizeof DYN[0])

// Fixed-function state that isn't part of a pipeline is set explicitly on every bind (it persists across pipelines).
static void dyn_defaults(VkCommandBuffer cb) {
    vkCmdSetDepthBias(cb, 0, 0, 0);
    vkCmdSetDepthBiasEnable(cb, VK_FALSE);
    float bc[4] = {0, 0, 0, 0};
    vkCmdSetBlendConstants(cb, bc);
    vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
    vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    vkCmdSetCullMode(cb, VK_CULL_MODE_NONE);
    vkCmdSetFrontFace(cb, VK_FRONT_FACE_COUNTER_CLOCKWISE);
    vkCmdSetPrimitiveTopology(cb, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    vkCmdSetDepthTestEnable(cb, VK_FALSE);
    vkCmdSetDepthWriteEnable(cb, VK_FALSE);
    vkCmdSetDepthCompareOp(cb, VK_COMPARE_OP_ALWAYS);
    vkCmdSetStencilTestEnable(cb, VK_FALSE);
    vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP,
                      VK_COMPARE_OP_ALWAYS);
    vkCmdSetPrimitiveRestartEnable(cb, VK_FALSE);
}

typedef struct { uint64_t key; VkPipeline pipe; } PipeEnt;
#define CLEAR_TAB 256
static PipeEnt clear_tab[CLEAR_TAB];

static VkPipeline clear_pipeline(int index, int kind, uint32_t mask, bool depth, bool stencil) {
    uint64_t key = 0xcbf29ce484222325ull;
#define MIX(v) do { uint64_t v_ = (uint64_t)(v); for (int b_ = 0; b_ < 8; b_++) { key ^= (v_ >> (b_ * 8)) & 0xFF; key *= 0x100000001B3ull; } } while (0)
    MIX(index); MIX(kind); MIX(mask); MIX(depth); MIX(stencil); MIX(pass_ncolor); MIX(pass_depth); MIX(pass_stencil); MIX(pass_samples);
    for (uint32_t i = 0; i < pass_ncolor; i++) MIX(pass_color[i]);
    uint32_t slot = (uint32_t)key & (CLEAR_TAB - 1);
    for (int p = 0; p < CLEAR_TAB; p++, slot = (slot + 1) & (CLEAR_TAB - 1)) {
        if (clear_tab[slot].key == key) return clear_tab[slot].pipe;
        if (!clear_tab[slot].key) break;
    }
    char fsname[32];
    if (index >= 0) snprintf(fsname, sizeof fsname, "clear.frag.%c%d", kind == 1 ? 'i' : kind == 2 ? 'u' : 'f', index);
    else snprintf(fsname, sizeof fsname, "clear.frag.none");
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("clear.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fsname), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)pass_samples};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < pass_ncolor; i++)
        if ((int)i == index) cba[i].colorWriteMask = mask & 0xF;
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = pass_ncolor, .pAttachments = cba};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = NDYN, .pDynamicStates = DYN};
    VkPipelineRenderingCreateInfo rinfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = pass_ncolor,
                                           .pColorAttachmentFormats = pass_color, .depthAttachmentFormat = pass_depth,
                                           .stencilAttachmentFormat = pass_stencil};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rinfo, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = pc_layout()};
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p) != VK_SUCCESS) LOG("[vk] clear pipeline failed\n");
    clear_tab[slot].key = key;
    clear_tab[slot].pipe = p;
    return p;
}

static bool shadow_pass_extra(bool is_clear);
static void clear(int index, int kind, const void *color, uint32_t mask, bool depth, float dval, bool stencil, uint32_t sval,
                  uint32_t smask) {
    if (shadow_pass_extra(true)) return;
    if ((depth || stencil) && in_pass && pass_depth_sampled) { vk_end_pass(); st.rt_dirty = true; }  // (direct depth reads)
    begin_pass();
    if (depth || stencil) pass_depth_written = true;
    VkCommandBuffer cb = vk_cmd();
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    VkRect2D rect = scissor_rect();
    if (!rect.extent.width || !rect.extent.height) return;
    if (index >= 0 && (index >= (int)pass_ncolor || pass_color[index] == VK_FORMAT_UNDEFINED)) return;
    bool simple = (index < 0 || (mask & 0xF) == 0xF) && (!stencil || (smask & 0xFF) == 0xFF);
    if (simple) {
        VkClearAttachment a[2];
        uint32_t n = 0;
        if (index >= 0) {
            a[n] = (VkClearAttachment){.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = (uint32_t)index};
            memcpy(a[n].clearValue.color.float32, color, 16);
            n++;
        }
        VkImageAspectFlags dsa = (depth && pass_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (stencil && pass_stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        if (dsa) a[n++] = (VkClearAttachment){.aspectMask = dsa, .clearValue.depthStencil = {dval, sval}};
        VkClearRect cr = {rect, 0, 1};
        if (n) vkCmdClearAttachments(cb, n, a, 1, &cr);
        return;
    }
    VkPipeline p = clear_pipeline(index, kind, mask, depth, stencil);
    if (!p) return;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    ss_forget();  // (its own pipeline and state: the next draw sets everything again)
    dyn_defaults(cb);
    if (depth) { vkCmdSetDepthTestEnable(cb, VK_TRUE); vkCmdSetDepthWriteEnable(cb, VK_TRUE); }
    if (stencil) {
        vkCmdSetStencilTestEnable(cb, VK_TRUE);
        vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_AND_BACK, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE,
                          VK_COMPARE_OP_ALWAYS);
        vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, smask);
        vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, sval);
    }
    int w, h;
    pass_size(&w, &h);
    VkViewport vp = {0, 0, (float)(w ? w : (int)pass_w), (float)(h ? h : (int)pass_h), 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &rect);
    float pc[8] = {0};
    if (color) memcpy(pc, color, 16);
    pc[4] = dval;
    vkCmdPushConstants(cb, pc_layout(), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
}

// ================================================================== programs
#ifndef MAX_BIND
#define MAX_BIND 96
#endif
struct Prog {
    ShaderInfo *vi, *fi;
    uint64_t code[2], cmax[2];  // translation inputs (copied: translated on the translator thread)
    uint32_t csize[2];          // (the compiler constants' size, at code + cmax: translate.c brx_table; 0: none)
    ShaderKey vkey, fkey;
    VkShaderModule vs, fs;
    VkBindingInfo binds[MAX_BIND];
    int nbinds;
    VkDescriptorSetLayout set_layout[2];
    VkPipelineLayout layout;
    bool vs_uses_vid;
    VkPipeline lib_pr[4], lib_fs;  // (g_vk.gpl) the compiled shaders as pipeline libraries: vertex (line / fill, + 2: depth clamp), fragment
    bool no_gpl;                   // libraries failed: whole pipelines
    // Its build (whoever gets to a step first does it: a queued job, or a draw that needs it now):
    _Atomic int step;       // PSTEP_*
    _Atomic bool urgent;    // a draw waits for it: its next step goes to the urgent queues
    _Atomic int urged;      // (the step an urgent job was queued for + 1)
    bool ahead;             // set up ahead of its first draw (renderer_program_hint): failures logged once one needs it
    bool fail_told, drawn, cache_tried, frame_hold_recorded;
    bool huge;              // a shader the drivers took minutes and GBs for: see translate_program
    uint64_t spv_key[2];    // its SPIR-V (the disk cache's names, shaders.c): the key of its saved libraries (pbin_path)
    uint64_t code_sum[2];   // (ahead) the start of both shaders then: different when translated = the memory was reused
    uint64_t tkey;          // its translation's key (tcache): 0 = not saved
    bool from_tcache;       // translated in an earlier run: its SPIR-V keys and bindings come from there (no GLSL)
    bool fs_discard, fs_discard_known;  // its fragment shader can discard (gpl_lto; looked up from its SPIR-V once)
    bool brx_checked;       // (bounded BRX tables: its first draw once ready looked at - get_program)
    _Atomic int state;  // 0 building, 1 ready, 2 failed
};
// One of a program's stages translated, with its compiler constants (translate.c brx_table)
static ShaderInfo *prog_translate(const Prog *p, int i, const ShaderKey *key) {
    maxwell_consts(p->csize[i] ? (const uint8_t *)(uintptr_t)(p->code[i] + p->cmax[i]) : NULL, p->csize[i]);
    ShaderInfo *si = maxwell_translate((const uint8_t *)(uintptr_t)p->code[i], p->cmax[i], i ? STAGE_FRAGMENT : STAGE_VERTEX, key);
    maxwell_consts(NULL, 0);
    return si;
}
// translation, then SPIR-V + modules (compile), then (g_vk.gpl) the libraries; programs set up ahead stop before
// the libraries until a draw needs them (PSTEP_LIBS: see compile_program)
enum { PSTEP_TRANSLATE, PSTEP_TRANSLATING, PSTEP_COMPILE, PSTEP_COMPILING, PSTEP_LIBS, PSTEP_LIBSING, PSTEP_DONE };
static void make_shader_libs(Prog *p, bool cached_only);
static void huge_link_test(Prog *p);
static __thread bool t_build_here;  // (blocking builds) a step goes on with the next one itself

static VkPipelineLayout make_layout(Prog *p, int nsets, VkShaderStageFlags s0, VkShaderStageFlags s1) {
    p->set_layout[0] = vk_set_layout(p->binds, p->nbinds, 0, s0);
    if (nsets > 1) p->set_layout[1] = vk_set_layout(p->binds, p->nbinds, 1, s1);
    // graphics: the vertex attribute kinds (GLSL contract in shader.h), the same range in every layout so the values
    // stay across pipeline binds
    VkPushConstantRange pc = {VK_SHADER_STAGE_VERTEX_BIT, 0, 16};
    VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = (uint32_t)nsets,
                                     .pSetLayouts = p->set_layout, .pushConstantRangeCount = nsets > 1, .pPushConstantRanges = &pc};
    VkPipelineLayout l;
    VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &l));
    {   // (validation runs: the layer names the program in its messages)
        extern void vk_debug_name(VkObjectType type, uint64_t handle, const char *name);
        char nm[64];
        snprintf(nm, sizeof nm, "layout vs=%llx fs=%llx", (unsigned long long)p->code[0], (unsigned long long)p->code[1]);
        vk_debug_name(VK_OBJECT_TYPE_PIPELINE_LAYOUT, (uint64_t)l, nm);
    }
    return l;
}

static void save_glsl(const char *src, uint64_t addr, const char *suffix) {
    if (!getenv("CTOAD_SAVE_MSL")) return;
    mkdir("build/glsl", 0755);
    char path[256];
    snprintf(path, sizeof path, "build/glsl/%llx_%s.glsl", (unsigned long long)addr, suffix);
    FILE *f = fopen(path, "w");
    if (f) { fputs(src, f); fclose(f); }
}

static void prog_failed(Prog *p) {
    atomic_store(&p->step, PSTEP_DONE);
    atomic_store(&p->state, 2);
}

// A program's shader modules, made when its libraries or pipelines are built - not when it is set up. The game sets
// up ~15,000 programs ahead (every material of every model a stage loads, every shader of an effect archive), most
// never drawn; their modules alone held ~4.7 GB in the NVIDIA driver (2026-11-13, Cascade: 11.2 GB in RAM with them
// made at set-up, 6.5 GB without setting programs up at all). The SPIR-V is in the cache on disk (cache/spirv), read
// back here; if a write to it ever failed, modules are made at set-up as before. CTOAD_EAGER_MODULES=1: as before.
extern _Atomic bool vk_spirv_cache_failed;
static pthread_mutex_t prog_mod_lock = PTHREAD_MUTEX_INITIALIZER;
static bool prog_modules(Prog *p) {
    pthread_mutex_lock(&prog_mod_lock);
    if ((!p->vs || !p->fs) && p->spv_key[0] && p->spv_key[1]) {
        size_t nv = 0, nf = 0;
        uint32_t *sv = vk_spirv_by_key(p->spv_key[0], &nv), *sf = sv ? vk_spirv_by_key(p->spv_key[1], &nf) : NULL;
        // A saved SPIR-V that can't be read back (a damaged record in cache/shaders.pack - a crash or power loss while
        // it was written; the index trusts the record's header): made again from the game's shader code, still where
        // the program found it, and stored again (the newer record wins at the next start). Taken only when it comes
        // out the same (the same keys: the same GLSL) - shader memory used for something else since gives other keys.
        // Before, the program went on with no modules, and the handheld PC's driver crashed on the pipeline (#180).
        bool remade = false;
        if ((!sv || !sf) && p->code[0] && p->code[1] && p->cmax[0] && p->cmax[1]) {
            free(sv), free(sf);
            sv = sf = NULL;
            ShaderKey fk = p->fkey;
            ShaderInfo *vi = prog_translate(p, 0, &p->vkey), *fi = NULL;
            if (vi && vi->msl) {
                fk.vs_out_mask = vi->out_mask;
                fi = prog_translate(p, 1, &fk);
            }
            if (vi && vi->msl && fi && fi->msl) {
                uint32_t *a = vk_glsl_to_spirv(vi->msl, STAGE_VERTEX, "vs", &nv);
                uint64_t ka = vk_spirv_last_key;
                uint32_t *b = a ? vk_glsl_to_spirv(fi->msl, STAGE_FRAGMENT, "fs", &nf) : NULL;
                uint64_t kb = vk_spirv_last_key;
                if (a && b && ka == p->spv_key[0] && kb == p->spv_key[1]) sv = a, sf = b, remade = true;
                else free(a), free(b);
            }
            if (vi) maxwell_free(vi);
            if (fi) maxwell_free(fi);
        }
        if (sv && sf) {
            if (!p->vs) p->vs = vk_module(sv, nv);
            if (!p->fs) p->fs = vk_module(sf, nf);
        }
        static int n;
        if (n < 20 && (remade || !sv || !sf))
            n++, LOG("[shader] SPIR-V of vs=%llx fs=%llx not readable in the cache: %s\n", (unsigned long long)p->code[0],
                     (unsigned long long)p->code[1], remade ? "made again from the game's shader code" : "program unavailable");
        free(sv);
        free(sf);
    }
    bool ok = p->vs && p->fs;
    pthread_mutex_unlock(&prog_mod_lock);
    return ok;
}
static bool lazy_modules(void) {
    static int eager = -1;
    if (eager < 0) eager = getenv("CTOAD_EAGER_MODULES") || getenv("CTOAD_VK_NO_SPIRV_CACHE") || getenv("CTOAD_SHADER_SALT");
    return !eager && !atomic_load(&vk_spirv_cache_failed);
}

// ---- saved translations: cache/translations.bin
// Each program was translated (Maxwell -> GLSL, ~4-5 ms) and its GLSL turned into SPIR-V and read back at every start:
// ~365 programs as Cap Kingdom appears, most of a 65 ms frame on a fast PC. What a translation gives that the rest
// needs - both ShaderInfos (without the GLSL), the keys of their SPIR-V in cache/spirv and the bindings read from it - is
// saved once per program, by the exact bytes it read, both keys and this translator build (maxwell_translator_stamp):
// a later start takes it from here and makes its modules from the SPIR-V when it is built. Not with the translator's
// debugging switches. CTOAD_TCACHE=0: off.
static uint64_t hash_words(uint64_t h, const void *p, size_t n);
typedef struct {
    uint64_t key;
    ShaderInfo vi, fi;  // (msl NULL)
    uint64_t spv[2];
    int32_t nbinds;
    VkBindingInfo binds[MAX_BIND];
    uint8_t vs_uses_vid, huge;
} TransEntry;
typedef struct { uint32_t magic, entry_size; uint64_t stamp; } TransHeader;
#define TCACHE_MAGIC 0x32435354u  // "TSC2": packed records (tcache_pack)
#define TCACHE_TAB 131072  // (pointers, 1 MB; half used at most: setup saves ~31,600 programs)
// (in RAM as on disk - packed, ~0.5 KB, not ~4.6 KB: all of a game's ~31,500 programs are saved by setup's shader
// pass, ~140 MB unpacked; unpacked when looked up)
typedef struct { uint64_t key; uint32_t len; uint8_t data[]; } TransRec;
static TransRec **tcache_tab;
static int tcache_n;
static FILE *tcache_out;
static pthread_mutex_t tcache_lock = PTHREAD_MUTEX_INITIALIZER;

static bool tcache_enabled(void) {
    static int on = -1;
    if (on >= 0) return on;
    static const char *const off[] = {"CTOAD_TCACHE", "CTOAD_SAVE_MSL", "CTOAD_LOG_GLSL", "CTOAD_VS_HACK",
                                      "CTOAD_VS_ATTR_HACK", "CTOAD_NO_DISCARD", "CTOAD_FS_SOLID", "CTOAD_SHADER_GUARD",
                                      "CTOAD_ORDERED_BLOCKS", "CTOAD_SHADER_SALT", "CTOAD_VK_NO_SPIRV_CACHE",
                                      "CTOAD_EAGER_MODULES", "CTOAD_HUGE_SHADER",
                                      "CTOAD_HDR_COMP"};  // (its composites without HDR must not be saved for others)
    bool v = true;
    for (size_t i = 0; i < sizeof off / sizeof *off; i++) {
        const char *e = getenv(off[i]);
        if (e && (i || atoi(e) == 0)) v = false;  // (CTOAD_TCACHE=1 keeps it on)
    }
    on = v;
    return v;
}

static int tcache_slot(uint64_t key) {  // (tcache_lock held) its slot or a free one; -1 full
    uint32_t s = (uint32_t)(key ^ key >> 29) & (TCACHE_TAB - 1);
    for (int probes = 0; probes < TCACHE_TAB; probes++, s = (s + 1) & (TCACHE_TAB - 1))
        if (!tcache_tab[s] || tcache_tab[s]->key == key) return (int)s;
    return -1;
}

// A record on disk: its length (u32), then the entry with its runs of zero bytes packed - pairs of (zero bytes, literal
// bytes) counts (u16 each), each followed by its literal bytes. An entry is mostly zeros (room for 64 textures, 96
// bindings): ~4.6 KB fixed, ~0.5 KB packed (the file was 67 MB for 14,500 programs).
static size_t tcache_pack(const TransEntry *e, uint8_t *out) {
    const uint8_t *b = (const uint8_t *)e;
    size_t n = sizeof *e, i = 0, o = 0;
    while (i < n) {
        size_t z = i;
        while (z < n && !b[z] && z - i < 65535) z++;
        size_t l = z;
        while (l < n && l - z < 65535 && (b[l] || (l + 1 < n && b[l + 1]) || (l + 2 < n && b[l + 2]))) l++;
        uint16_t zc = (uint16_t)(z - i), lc = (uint16_t)(l - z);
        memcpy(out + o, &zc, 2), memcpy(out + o + 2, &lc, 2);
        memcpy(out + o + 4, b + z, lc);
        o += 4 + lc;
        i = l;
    }
    return o;
}
static bool tcache_unpack(const uint8_t *in, size_t len, TransEntry *e) {
    uint8_t *b = (uint8_t *)e;
    size_t n = sizeof *e, i = 0, o = 0;
    while (i + 4 <= len) {
        uint16_t zc, lc;
        memcpy(&zc, in + i, 2), memcpy(&lc, in + i + 2, 2);
        if (o + zc + lc > n || i + 4 + lc > len) return false;
        memset(b + o, 0, zc);
        memcpy(b + o + zc, in + i + 4, lc);
        o += zc + lc;
        i += 4 + lc;
    }
    return o == n && i == len;
}
static void tcache_write(const TransRec *r) {  // (tcache_lock held)
    if (!tcache_out) return;
    if (fwrite(&r->len, 4, 1, tcache_out) == 1 && fwrite(r->data, r->len, 1, tcache_out) == 1) fflush(tcache_out);
}
static TransRec *tcache_rec(uint64_t key, const uint8_t *packed, uint32_t len) {
    TransRec *r = malloc(sizeof *r + len);
    if (!r) return NULL;
    r->key = key, r->len = len;
    memcpy(r->data, packed, len);
    return r;
}

static void tcache_load(void) {  // (tcache_lock held, once)
    if (tcache_tab) return;
    tcache_tab = calloc(TCACHE_TAB, sizeof *tcache_tab);
    TransHeader want = {TCACHE_MAGIC, sizeof(TransEntry), maxwell_translator_stamp()}, h;
    FILE *f = fopen("cache/translations.bin", "rb");
    bool keep = false;
    long good_end = (long)sizeof h;  // (after the last whole record: new ones are written from there)
    if (f && fread(&h, sizeof h, 1, f) == 1 && !memcmp(&h, &want, sizeof h)) {
        keep = true;
        TransEntry e;
        static uint8_t buf[sizeof(TransEntry) + sizeof(TransEntry) / 8 + 64];
        uint32_t len;
        while (fread(&len, 4, 1, f) == 1 && len <= sizeof buf && fread(buf, len, 1, f) == 1 && tcache_n < TCACHE_TAB / 2) {
            if (!tcache_unpack(buf, len, &e)) break;
            good_end = ftell(f);
            int s = tcache_slot(e.key);
            if (s < 0 || tcache_tab[s] || e.nbinds < 0 || e.nbinds > MAX_BIND) continue;
            TransRec *c = tcache_rec(e.key, buf, len);
            if (!c) break;
            tcache_tab[s] = c;
            tcache_n++;
        }
    }
    if (f) fclose(f);
    mkdir("cache", 0755);
    // (another build's, or none: started anew; a partial last entry was left out above and is written over)
    if (keep) {
        tcache_out = fopen("cache/translations.bin", "r+b");
        if (tcache_out) fseek(tcache_out, good_end, SEEK_SET);
    } else if ((tcache_out = fopen("cache/translations.bin", "wb")))
        fwrite(&want, sizeof want, 1, tcache_out);
    LOG("[vk] saved shader translations: %d%s\n", tcache_n, keep ? "" : " (a new file)");
}

// e kept (packed) and written to the file unless its key is there or the table is full (tcache_lock held)
static void tcache_insert(const TransEntry *e) {
    int s = tcache_slot(e->key);
    if (s < 0 || tcache_tab[s] || tcache_n >= TCACHE_TAB / 2) return;
    static uint8_t buf[sizeof(TransEntry) + sizeof(TransEntry) / 8 + 64];
    TransRec *r = tcache_rec(e->key, buf, (uint32_t)tcache_pack(e, buf));
    if (!r) return;
    tcache_tab[s] = r;
    tcache_n++;
    tcache_write(r);
}

static uint64_t tcache_key_with(uint64_t stamp, const ShaderKey *vkey, const ShaderKey *fkey, const uint64_t code[2],
                                const uint64_t cmax[2]) {
    uint64_t h = hash_words(stamp, vkey, sizeof *vkey);
    h = hash_words(h, fkey, sizeof *fkey);
    uint64_t extra[4] = {cmax[1] == 0x200, maxwell_gmem_base, maxwell_gmem_size, 0};
    h = hash_words(h, extra, sizeof extra);
    for (int i = 0; i < 2; i++) {
        size_t n = maxwell_code_extent((const uint8_t *)(uintptr_t)code[i], cmax[i], i ? STAGE_FRAGMENT : STAGE_VERTEX);
        uint64_t len = n;
        h = hash_words(h, &len, sizeof len);
        h = hash_words(h, (const void *)(uintptr_t)code[i], n);
    }
    return h ? h : 1;
}
static uint64_t tcache_key_code(const ShaderKey *vkey, const ShaderKey *fkey, const uint64_t code[2], const uint64_t cmax[2]) {
    return tcache_key_with(maxwell_translator_stamp(), vkey, fkey, code, cmax);
}
static uint64_t tcache_key(const Prog *p) { return tcache_key_code(&p->vkey, &p->fkey, p->code, p->cmax); }

// (the setup's shader pass, pc_worker) a program it translated, saved under the key the game looks it up by
// (tcache_key: the same code bytes, keys and translator), so a first start doesn't translate it again: each was ~4.6
// ms of a worker's time, ~12,600 in the owner's first 3 minutes of a 100% save (2026-11-19), and its draws skipped
// until it was done. CTOAD_SETUP_TRANSLATIONS=0: not saved.
static void tcache_put_setup(const ShaderKey *vkey, const ShaderKey *fkey, const uint8_t *vc, size_t vsz, const uint8_t *fc,
                             size_t fsz, const ShaderInfo *vi, const ShaderInfo *fi, uint64_t kv, uint64_t kf,
                             const uint32_t *sv, size_t nv, const uint32_t *sf, size_t nf, bool huge) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CTOAD_SETUP_TRANSLATIONS"); on = !e || atoi(e) != 0; }
    uint64_t code[2] = {(uint64_t)(uintptr_t)vc, (uint64_t)(uintptr_t)fc}, cmax[2] = {vsz, fsz};
    {   // CTOAD_PREP_SPV_MAP=<file> (the release's pipeline seed, tools/make_pipeline_seed.py --mesa): each program's
        // SPIR-V keys under a name without the translator's build or mode - the same program in a preparation of the
        // other mode (maxwell_switch_break: Mesa's drivers) gives that mode's keys. A line each: name, vertex, fragment.
        static const char *map = (const char *)1;
        if (map == (const char *)1) map = getenv("CTOAD_PREP_SPV_MAP");
        if (map && *map && kv && kf) {
            char line[64];
            int n = snprintf(line, sizeof line, "%016llx %016llx %016llx\n",
                             (unsigned long long)tcache_key_with(0x5EED, vkey, fkey, code, cmax), (unsigned long long)kv,
                             (unsigned long long)kf);
            FILE *f = fopen(map, "ab");  // (append: the preparation's workers write one whole line each)
            if (f) { fwrite(line, 1, (size_t)n, f); fclose(f); }
        }
    }
    if (!on || !tcache_enabled() || !kv || !kf) return;
    TransEntry *e = calloc(1, sizeof *e);
    if (!e) return;
    e->key = tcache_key_code(vkey, fkey, code, cmax);
    e->vi = *vi;
    e->fi = *fi;
    e->vi.msl = e->fi.msl = NULL;
    e->spv[0] = kv, e->spv[1] = kf;
    e->nbinds = vk_reflect(sv, nv, e->binds, MAX_BIND);
    e->nbinds += vk_reflect(sf, nf, e->binds + e->nbinds, MAX_BIND - e->nbinds);
    e->vs_uses_vid = vi->msl && strstr(vi->msl, "gl_VertexIndex") != NULL;
    e->huge = huge;
    pthread_mutex_lock(&tcache_lock);
    tcache_load();
    if (e->nbinds >= 0) tcache_insert(e);
    pthread_mutex_unlock(&tcache_lock);
    free(e);
}

static void tcache_save(const Prog *p) {
    if (!tcache_enabled() || !p->tkey || !p->spv_key[0] || !p->spv_key[1] || p->nbinds < 0 || p->nbinds > MAX_BIND) return;
    TransEntry *e = calloc(1, sizeof *e);
    e->key = p->tkey;
    e->vi = *p->vi;
    e->fi = *p->fi;
    e->vi.msl = e->fi.msl = NULL;
    e->spv[0] = p->spv_key[0], e->spv[1] = p->spv_key[1];
    e->nbinds = p->nbinds;
    memcpy(e->binds, p->binds, sizeof e->binds);
    e->vs_uses_vid = p->vs_uses_vid, e->huge = p->huge;
    pthread_mutex_lock(&tcache_lock);
    tcache_load();
    tcache_insert(e);
    pthread_mutex_unlock(&tcache_lock);
    free(e);
}

// The saved translation of key, unpacked into *out (out NULL: only whether there is one)
static bool tcache_get(uint64_t key, TransEntry *out) {
    pthread_mutex_lock(&tcache_lock);
    tcache_load();
    int s = tcache_slot(key);
    const TransRec *r = s >= 0 ? tcache_tab[s] : NULL;  // (records are never changed or freed)
    pthread_mutex_unlock(&tcache_lock);
    if (!r) return false;
    if (out) {
        if (!tcache_unpack(r->data, r->len, out)) return false;
        out->vi.msl = out->fi.msl = NULL;
    }
    return true;
}

// A compute shader's: its ShaderInfo and the key of its SPIR-V (its prepared pipeline's recipe), in vi / spv[0]
static void tcache_put_compute(uint64_t key, const ShaderInfo *si, uint64_t spv) {
    if (!tcache_enabled() || !key || !spv || tcache_get(key, NULL)) return;
    TransEntry *e = calloc(1, sizeof *e);
    e->key = key;
    e->vi = *si;
    e->vi.msl = NULL;
    e->spv[0] = spv;
    pthread_mutex_lock(&tcache_lock);
    tcache_insert(e);
    pthread_mutex_unlock(&tcache_lock);
    free(e);
}

// A saved translation for p: taken (true) when both of its SPIR-V are still in the disk cache
static bool tcache_use(Prog *p) {
    static __thread TransEntry got;  // (~4.6 KB: not on a worker's stack)
    const TransEntry *e = &got;
    if (!tcache_get(p->tkey, &got) || !vk_spirv_has_key(e->spv[0]) || !vk_spirv_has_key(e->spv[1])) return false;
    p->vi = malloc(sizeof *p->vi);
    p->fi = malloc(sizeof *p->fi);
    *p->vi = e->vi;
    *p->fi = e->fi;
    p->fkey.vs_out_mask = p->vi->out_mask;
    p->spv_key[0] = e->spv[0], p->spv_key[1] = e->spv[1];
    p->nbinds = e->nbinds;
    memcpy(p->binds, e->binds, sizeof p->binds);
    p->vs_uses_vid = e->vs_uses_vid, p->huge = e->huge;
    p->from_tcache = true;
    return true;
}

static bool preload_room(void);
static void build_census(const Prog *p, int kind, uint64_t t0);
static void compile_program(void *arg) {
    Prog *p = arg;
    int e = PSTEP_COMPILE;
    if (!atomic_compare_exchange_strong(&p->step, &e, PSTEP_COMPILING)) return;  // (done by someone else)
    size_t nv = 0, nf = 0;
    uint64_t t0 = plat_now_ns();
    uint32_t *sv = NULL, *sf = NULL;
    bool lazy = lazy_modules();
    if (p->from_tcache) {  // (bindings and SPIR-V keys saved: the SPIR-V itself only for modules made now)
        if (!lazy) {
            sv = vk_spirv_by_key(p->spv_key[0], &nv);
            sf = sv ? vk_spirv_by_key(p->spv_key[1], &nf) : NULL;
            if (!sv || !sf) { free(sv); free(sf); prog_failed(p); return; }
        }
    } else {
        sv = vk_glsl_to_spirv(p->vi->msl, STAGE_VERTEX, "vs", &nv);
        p->spv_key[0] = vk_spirv_last_key;
        sf = sv ? vk_glsl_to_spirv(p->fi->msl, STAGE_FRAGMENT, "fs", &nf) : NULL;
        p->spv_key[1] = sf ? vk_spirv_last_key : 0;
        shader_time_log("spirv vs+fs", p->code[1], t0);
        build_census(p, 0, t0);
        // the sources aren't needed any more (hundreds of programs are set up ahead: tens of KB each)
        free(p->vi->msl); p->vi->msl = NULL;
        free(p->fi->msl); p->fi->msl = NULL;
        if (!sv || !sf) { free(sv); free(sf); prog_failed(p); return; }
        p->nbinds = vk_reflect(sv, nv, p->binds, MAX_BIND);
        p->nbinds += vk_reflect(sf, nf, p->binds + p->nbinds, MAX_BIND - p->nbinds);
        tcache_save(p);
    }
    if (!lazy) {
        p->vs = vk_module(sv, nv);
        p->fs = vk_module(sf, nf);
    }
    free(sv);
    free(sf);
    p->layout = make_layout(p, 2, VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT);
    atomic_fetch_add(&stat_compiles, 1);
    {   // CTOAD_LOG_PROGRAMS=<frame>: every program set up from that frame on (code addresses, ahead or for a draw,
        // saved translation or new)
        static long from = -2;
        static _Atomic unsigned n;
        if (from == -2) from = getenv("CTOAD_LOG_PROGRAMS") && *getenv("CTOAD_LOG_PROGRAMS") ? atol(getenv("CTOAD_LOG_PROGRAMS")) : -1;
        if (from >= 0 && vk_frame_counter() >= (uint64_t)from && atomic_fetch_add(&n, 1) < 3000)
            LOG("[prog] set up vs %llx fs %llx%s%s%s, frame %llu\n", (unsigned long long)p->code[0], (unsigned long long)p->code[1],
                p->ahead ? " ahead" : "", atomic_load(&p->urgent) ? " urgent" : "", p->from_tcache ? " saved" : " new",
                (unsigned long long)vk_frame_counter());
    }
    if (!lazy && (!p->vs || !p->fs)) { prog_failed(p); return; }
    if (p->huge) {
        static int n;
        if (n++ < 8) LOG("[shader] huge program vs=%llx fs=%llx (SPIR-V %zu + %zu KB): compiled unoptimized when drawn\n",
                         (unsigned long long)p->code[0], (unsigned long long)p->code[1], nv / 256, nf / 256);
    }
    // Set up ahead and no draw waits for it: the libraries (the driver's compile) wait for its first draw. NVIDIA keeps
    // ~17 MB per pair of libraries never linked, and also when they are destroyed (2026-10-27, driver 610.88): ~800
    // programs set up ahead in a stage load, half of them drawn, cost +5 GB. Translation and SPIR-V are cheap; the modules
    // aren't (prog_modules: made at the first build).
    static int huge_ahead = -1;  // (CTOAD_HUGE_AHEAD=1, tests: built ahead anyway, to time its compile)
    if (huge_ahead < 0) huge_ahead = getenv("CTOAD_HUGE_AHEAD") != NULL;
    // (menu, Video: Preload area shaders - the libraries of everything a stage sets up, right away: from the saved
    // binaries a few ms each on the low-priority workers, so nothing is left to load at a first draw)
    bool preload = g_settings.shader_preload && !settings_low_memory() && !g_vk.headless && preload_room();
    if (g_vk.gpl && p->ahead && ((!atomic_load(&p->urgent) && !preload) || (p->huge && !p->drawn && !huge_ahead))) {
        atomic_store(&p->step, PSTEP_LIBS);
        return;
    }
    if (g_vk.gpl) {
        atomic_store(&p->step, PSTEP_LIBSING);
        make_shader_libs(p, false);
    }
    if (p->huge && huge_ahead) huge_link_test(p);
    atomic_store(&p->step, PSTEP_DONE);
    atomic_store(&p->state, 1);
}

// Preload area shaders, within a memory budget: the driver keeps its libraries for good (NVIDIA: ~17 MB a program,
// also once destroyed), and most programs a stage sets up are never drawn - with it on, a few stages took the process
// to 48 GB in RAM (61 GB committed; 10 GB without it, 2026-11-12). It stops once the process holds a quarter of the
// machine's RAM or 8 GB, whichever is less (CTOAD_PRELOAD_MEM_MB=<MB> sets it); from then on a program's libraries
// are built at its first draw (from the driver's cache: 1-3 ms), as without the setting.
static bool preload_room(void) {
    static uint64_t budget, checked_ns;
    static _Atomic bool full;
    if (!budget) {
        const char *e = getenv("CTOAD_PRELOAD_MEM_MB");
        uint64_t ram = plat_total_ram(), b = ram / 4;
        if (!b || b > (8ull << 30)) b = 8ull << 30;
        budget = e ? strtoull(e, NULL, 10) << 20 : b;
    }
    uint64_t now = plat_now_ns();
    if (now - checked_ns < 200000000ull) return !atomic_load(&full);  // (looked at 5 times a second)
    checked_ns = now;
    uint64_t used = plat_resident_bytes();
    bool over = used && used > budget;
    if (over && !atomic_exchange(&full, true))
        LOG("[shader] preloading stopped: the game holds %llu MB in RAM (budget %llu MB); libraries build at first draws\n",
            (unsigned long long)(used >> 20), (unsigned long long)(budget >> 20));
    if (!over) atomic_store(&full, false);
    return !over;
}

// A draw that waited a second or more for its program (always logged: players' logs then say what a long black
// screen waited for), and the stall watch: a thread that writes what the game is doing whenever no frame has been
// shown for 5 s, then 10, 20, 40 .. s - a draw waiting for a build, shader jobs queued, the start-up warm-up, the CPU
// the process used meanwhile (cores busy with no waits: the game's own code, loading or computing).
static void wait_report(Prog *p, double ms, int state) {
    static _Atomic int n;
    if (atomic_fetch_add(&n, 1) >= 200) return;
    LOG("[wait] frame %llu: a draw waited %.0f ms for its shaders%s - program vs %llx fs %llx, step %d, %d shader jobs queued or running\n",
        (unsigned long long)renderer_present_count(), ms, state == 0 ? " and gave up" : state == 2 ? " (they failed)" : "",
        p ? (unsigned long long)p->code[0] : 0ull, p ? (unsigned long long)p->code[1] : 0ull, p ? atomic_load(&p->step) : -1,
        atomic_load(&g_shader_jobs));
}
static _Atomic bool g_stall_bg;  // (the background warm-up running: set where g_warm_bg is)
static void *stall_watch(void *a) {
    (void)a;
    uint64_t last = renderer_present_count(), since = plat_now_ns(), next = 5000000000ull, cpu0 = plat_process_cpu_ns(), t_cpu = since;
    bool told = false;
    for (;;) {
        SDL_Delay(500);
        uint64_t n = renderer_present_count(), now = plat_now_ns();
        if (n != last) {
            if (told) LOG("[stall] frames again after %.1f s (frame %llu)\n", (now - since) / 1e9, (unsigned long long)n);
            last = n, since = now, next = 5000000000ull, told = false;
            cpu0 = plat_process_cpu_ns(), t_cpu = now;
            continue;
        }
        if (now - since < next) continue;
        next *= 2;
        told = true;
        uint64_t cpu = plat_process_cpu_ns(), ws = atomic_load(&g_wait_since);
        Prog *p = (Prog *)atomic_load(&g_wait_prog);
        char wait[160] = "no draw waiting for shaders";
        if (ws) snprintf(wait, sizeof wait, "a draw waiting %.1f s for program fs %llx (step %d)", (now - ws) / 1e9,
                         p ? (unsigned long long)p->code[1] : 0ull, p ? atomic_load(&p->step) : -1);
        LOG("[stall] no frame for %.0f s (frame %llu): %s; %d shader jobs queued or running; start-up warm-up %s; CPU used meanwhile: %.1f cores\n",
            (now - since) / 1e9, (unsigned long long)n, wait, atomic_load(&g_shader_jobs), atomic_load(&g_stall_bg) ? "running in the background" : "not running",
            now > t_cpu ? (double)(cpu - cpu0) / (double)(now - t_cpu) : 0.0);
        // (once a session, 20 s in: what each game thread waits on and where - #188's hang at the 82nd picture said
        // only that one core stayed busy; a player's log then shows where it is stuck)
        static bool dumped;
        if (!dumped && now - since >= 20000000000ull) {
            dumped = true;
            LOG("[stall] the game's threads:\n");
            kernel_dump_threads();
        }
        cpu0 = cpu, t_cpu = now;
    }
    return NULL;
}
void vk_stall_watch_start(void) {  // (the first frame the game shows: device.c)
    static _Atomic bool started;
    if (atomic_exchange(&started, true) || getenv("CTOAD_NO_STALL_WATCH")) return;
    pthread_t t;
    if (pthread_create(&t, NULL, stall_watch, NULL) == 0) pthread_detach(t);
}

// The libraries of a program set up ahead, for its first draw (a job, or the draw itself while builds block)
static void build_libs(void *arg) {
    Prog *p = arg;
    int e = PSTEP_LIBS;
    if (!atomic_compare_exchange_strong(&p->step, &e, PSTEP_LIBSING)) return;
    make_shader_libs(p, false);
    atomic_store(&p->step, PSTEP_DONE);
    atomic_store(&p->state, 1);  // (no libraries: whole pipelines, from its modules)
}

// ... or right in the draw when the driver has them already (pipeline cache, its own shader cache: 1-3 ms, no compile)
static bool libs_from_cache(Prog *p) {
    if (!g_vk.cache_control || p->cache_tried) return false;
    p->cache_tried = true;
    int e = PSTEP_LIBS;
    if (!atomic_compare_exchange_strong(&p->step, &e, PSTEP_LIBSING)) return false;
    make_shader_libs(p, true);
    bool ok = p->lib_pr[1] && p->lib_fs;
    if (ok) atomic_store(&p->state, 1);
    atomic_store(&p->step, ok ? PSTEP_DONE : PSTEP_LIBS);
    return ok;
}

static uint64_t hmix(uint64_t h, const void *p, size_t n);
static uint64_t code_sum(uint64_t code) { return hmix(1469598103934665603ull, (const void *)(uintptr_t)(code + 0x80), 64); }

// A failed translation is logged when a draw needs the program (not for the thousands compiled ahead, most never drawn).
static void prog_tell_failure(Prog *p) {
    if (p->fail_told || !p->vi) return;
    p->fail_told = true;
    if (!p->vi->msl && p->vi->error[0]) LOG("[shader] VS translate failed: %s (code %llx)\n", p->vi->error, (unsigned long long)p->code[0]);
    else if (p->fi && !p->fi->msl && p->fi->error[0])
        LOG("[shader] FS translate failed: %s (code %llx)\n", p->fi->error, (unsigned long long)p->code[1]);
}

// ---- shader variants: the settings' own versions of programs, so the shader preparation makes them too
// The preparation translates every program of the game's archives with the default keys. A setting can make a draw ask
// for another version of its program (ShaderKey: Shadow edges Soft - soft_shadow; HUD quality High - hud_filter; Bloom
// quality High - glow_chain; the HDR composite - glow_comp; the window copy dithered or in HDR - rt_kind 3 / 4), which a
// new player then translated and compiled while playing - at the first draw, a hitch. Each such version the game
// translates is recorded here (cache/shader-variants.bin: the two shaders by their code bytes, and both keys; a
// release may have a list of its own next to the program, none ships now): the next preparation makes each of them for the driver's own disk cache and saves its translation, so the game finds it ready. Only what the player's
// settings ask for is ever loaded into memory (no pipeline of them in the start-up warm-up; the game's pipeline cache
// isn't grown).
typedef struct { uint32_t magic, key_size, count, reserved; } VariantHeader;
typedef struct { uint64_t vh, fh; ShaderKey vkey, fkey; } VariantRec;
#define VARIANT_MAGIC 0x31524156u  // "VAR1"
static uint64_t variant_code_hash(const uint8_t *code, size_t max, int stage) {
    size_t n = maxwell_code_extent(code, max, stage);
    uint64_t len = n;
    return hash_words(hash_words(0x51ADE5ull, &len, sizeof len), code, n);
}
static bool key_has_variant(const ShaderKey *k) {
    bool rt = false;
    for (int i = 0; i < 8; i++) rt |= k->rt_kind[i] >= 3;
    return k->hud_filter || k->glow_comp || k->glow_chain || k->soft_shadow || k->alpha_func || k->shadow_sharp || k->wipe_mask || rt;
}
static void variant_append(const VariantRec *r);
static void variant_record(const Prog *p) {
    if (!key_has_variant(&p->vkey) && !key_has_variant(&p->fkey)) return;
    VariantRec r;
    memset(&r, 0, sizeof r);
    r.vh = variant_code_hash((const uint8_t *)(uintptr_t)p->code[0], p->cmax[0], STAGE_VERTEX);
    r.fh = variant_code_hash((const uint8_t *)(uintptr_t)p->code[1], p->cmax[1], STAGE_FRAGMENT);
    r.vkey = p->vkey, r.fkey = p->fkey;
    r.fkey.vs_out_mask = 0;  // (the key as the game looks the translation up: set from the vertex shader only after)
    variant_append(&r);
}
static void variant_append(const VariantRec *rp) {  // (cache/shader-variants.bin, once per process each)
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t seen[4096];
    static int nseen;
    VariantRec r = *rp;
    uint64_t id = hash_words(1, &r, sizeof r);
    pthread_mutex_lock(&lock);
    bool dup = false;
    for (int i = 0; i < nseen && !dup; i++) dup = seen[i] == id;
    if (!dup && nseen < 4096) {
        seen[nseen++] = id;
        mkdir("cache", 0755);
        FILE *f = fopen("cache/shader-variants.bin", "ab");
        if (f) {
            // (the file's size, not ftell after opening: in append mode that is 0 until the first write on Windows,
            // and each process wrote a header of its own in the middle of the list)
            fseek(f, 0, SEEK_END);
            if (ftell(f) == 0) {
                VariantHeader h = {VARIANT_MAGIC, sizeof(ShaderKey), 0, 0};
                fwrite(&h, sizeof h, 1, f);
            }
            fwrite(&r, sizeof r, 1, f);
            fclose(f);
        }
    }
    pthread_mutex_unlock(&lock);
}
static VariantRec *variants_load(int *n);

// ---- shader fill versions: programs drawn with depth clamp (the sun's shadow maps) or as lines, so the shader
// preparation makes those pre-rasterization libraries too. A library is compiled per fill mode (PipeKey.poly_fill:
// bit 0 fill, bit 1 depth clamp), and the preparation made only the usual one (fill, no clamp): a shadow map's first
// draw of a program compiled its depth-clamp version then. A few ms on most GPUs; on RTX 50-series cards some took
// seconds - #160, 1.0.6, RTX 5070 Ti: the picture stood 30 s on arriving in Metro Kingdom, six such compiles
// (census "compiled other 6 (30427 ms)") during its first shadow-map frame. Each one a draw asks for is recorded here
// (cache/shader-fills.bin: the program as VariantRec, and the fill modes it was drawn with; a release may have
// a list of its own, none ships now), and the next preparation makes them (pc_fills). One not made yet is
// compiled on a worker while its draws are skipped (draw_), never on the render thread.
typedef struct { VariantRec prog; uint32_t fills, reserved; } FillRec;  // (fills: bit f = poly_fill f)
#define FILLS_MAGIC 0x314C4946u  // "FIL1"
static void fill_record(const Prog *p, int fill) {
    if (g_vk.headless || fill == 1 || fill < 0 || fill > 3) return;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t seen[4096];
    static int nseen;
    FillRec r;
    memset(&r, 0, sizeof r);
    r.prog.vh = variant_code_hash((const uint8_t *)(uintptr_t)p->code[0], p->cmax[0], STAGE_VERTEX);
    r.prog.fh = variant_code_hash((const uint8_t *)(uintptr_t)p->code[1], p->cmax[1], STAGE_FRAGMENT);
    r.prog.vkey = p->vkey, r.prog.fkey = p->fkey;
    r.prog.fkey.vs_out_mask = 0;  // (as variant_record)
    r.fills = 1u << fill;
    uint64_t id = hash_words(2, &r, sizeof r);
    pthread_mutex_lock(&lock);
    static bool loaded;  // (what the file has from earlier runs: not written again - it grew by the same records each start)
    if (!loaded) {
        loaded = true;
        FILE *f = fopen("cache/shader-fills.bin", "rb");
        VariantHeader h;
        if (f && fread(&h, sizeof h, 1, f) == 1 && h.magic == FILLS_MAGIC && h.key_size == sizeof(ShaderKey))
            for (FillRec o; nseen < 4096 && fread(&o, sizeof o, 1, f) == 1;) seen[nseen++] = hash_words(2, &o, sizeof o);
        if (f) fclose(f);
    }
    bool dup = false;
    for (int i = 0; i < nseen && !dup; i++) dup = seen[i] == id;
    if (!dup && nseen < 4096) {
        seen[nseen++] = id;
        mkdir("cache", 0755);
        FILE *f = fopen("cache/shader-fills.bin", "ab");
        if (f) {
            fseek(f, 0, SEEK_END);  // (see variant_append)
            if (ftell(f) == 0) {
                VariantHeader h = {FILLS_MAGIC, sizeof(ShaderKey), 0, 0};
                fwrite(&h, sizeof h, 1, f);
            }
            fwrite(&r, sizeof r, 1, f);
            fclose(f);
        }
    }
    pthread_mutex_unlock(&lock);
}
// the shipped list and this install's, one record per program (its fill modes merged); n: how many
static FillRec *fills_load(int *n) {
    *n = 0;
    FillRec *out = NULL;
    int cap = 0;
    char shipped[1100];
    const char *files[2] = {rt_resource("shader-fills.bin", NULL, shipped, sizeof shipped) ? shipped : NULL,
                            "cache/shader-fills.bin"};
    for (int fi = 0; fi < 2; fi++) {
        FILE *f = files[fi] ? fopen(files[fi], "rb") : NULL;
        if (!f) continue;
        VariantHeader h;
        if (fread(&h, sizeof h, 1, f) == 1 && h.magic == FILLS_MAGIC && h.key_size == sizeof(ShaderKey)) {
            FillRec r;
            while (fread(&r, sizeof r, 1, f) == 1) {
                int i = 0;
                while (i < *n && memcmp(&out[i].prog, &r.prog, sizeof r.prog)) i++;
                if (i < *n) { out[i].fills |= r.fills & 0xDu; continue; }
                if (*n == cap) {
                    FillRec *m = realloc(out, (size_t)(cap = cap ? cap * 2 : 64) * sizeof *out);
                    if (!m) break;
                    out = m;
                }
                r.fills &= 0xDu;  // (0, 2, 3: fill mode 1 is made anyway)
                r.reserved = 0;
                out[(*n)++] = r;
            }
        }
        fclose(f);
    }
    return out;
}
// (device.c: the marks of what a preparation made) each list's identity, 0 when there is none
uint64_t vk_variants_hash(void) {
    int n;
    VariantRec *v = variants_load(&n);
    uint64_t h = n ? hash_words(0x7A41ull, v, (size_t)n * sizeof *v) : 0;
    free(v);
    return h;
}
uint64_t vk_fills_hash(void) {
    int n;
    FillRec *fl = fills_load(&n);
    uint64_t h = n ? hash_words(0xF111ull, fl, (size_t)n * sizeof *fl) : 0;
    free(fl);
    return h;
}
// the shipped list and this install's (duplicates kept once); n: how many
static VariantRec *variants_load(int *n) {
    *n = 0;
    VariantRec *out = NULL;
    int cap = 0;
    char shipped[1100];
    const char *files[2] = {rt_resource("shader-variants.bin", NULL, shipped, sizeof shipped) ? shipped : NULL,
                            "cache/shader-variants.bin"};
    for (int fi = 0; fi < 2; fi++) {
        FILE *f = files[fi] ? fopen(files[fi], "rb") : NULL;
        if (!f) continue;
        VariantHeader h;
        if (fread(&h, sizeof h, 1, f) == 1 && h.magic == VARIANT_MAGIC && h.key_size == sizeof(ShaderKey)) {
            VariantRec r;
            while (fread(&r, sizeof r, 1, f) == 1) {
                bool dup = false;
                for (int i = 0; i < *n && !dup; i++) dup = !memcmp(&out[i], &r, sizeof r);
                if (dup) continue;
                if (*n == cap) {
                    VariantRec *m = realloc(out, (size_t)(cap = cap ? cap * 2 : 64) * sizeof *out);
                    if (!m) break;
                    out = m;
                }
                out[(*n)++] = r;
            }
        }
        fclose(f);
    }
    return out;
}

static void translate_program(void *arg) {
    Prog *p = arg;
    int e = PSTEP_TRANSLATE;
    if (!atomic_compare_exchange_strong(&p->step, &e, PSTEP_TRANSLATING)) return;
    if (p->ahead && (code_sum(p->code[0]) != p->code_sum[0] || code_sum(p->code[1]) != p->code_sum[1])) {
        static int n;
        if (n++ < 10) LOG("[prog] shader code at %llx / %llx changed since it was set up (translating what is there now)\n",
                          (unsigned long long)p->code[0], (unsigned long long)p->code[1]);
    }
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    uint64_t t0 = plat_now_ns();
    if (tcache_enabled()) {
        p->tkey = tcache_key(p);
        if (tcache_use(p)) {
            variant_record(p);  // (also when saved before: the list is of what the settings use)
            shader_time_log("saved translation vs+fs", p->code[1], t0);
            atomic_store(&p->step, PSTEP_COMPILE);
            if (t_build_here && !p->huge) compile_program(p);
            else queue_job(compile_program, p, atomic_load(&p->urgent) ? 0 : 1);
            return;
        }
    }
    p->vi = prog_translate(p, 0, &p->vkey);
    if (p->vi->msl) {
        p->fkey.vs_out_mask = p->vi->out_mask;
        p->fi = prog_translate(p, 1, &p->fkey);
    }
    shader_time_log("translate vs+fs", p->code[1], t0);
    {   // CTOAD_LOG_GLSL=<code address, hex>: the GLSL a vertex or fragment shader at that address becomes
        static uint64_t wants[8];
        static int nwant = -1;
        if (nwant < 0) {  // (several: comma separated)
            nwant = 0;
            const char *e = getenv("CTOAD_LOG_GLSL");
            while (e && *e && nwant < 8) {
                char *end;
                wants[nwant++] = strtoull(e, &end, 16);
                e = *end == ',' ? end + 1 : NULL;
            }
        }
        for (int k = 0; k < nwant; k++) {
            uint64_t want = wants[k];
            if (!want || (p->code[0] != want && p->code[1] != want)) continue;
            const ShaderInfo *si = p->code[0] == want ? p->vi : p->fi;
            int ix = p->code[0] == want ? 0 : 1;
            // (the FNV-1a the translator recognises programs by: bytes 0x30 to the code's end, maxwell_code_extent)
            size_t ext = maxwell_code_extent((const uint8_t *)(uintptr_t)p->code[ix], p->cmax[ix], ix ? STAGE_FRAGMENT : STAGE_VERTEX);
            uint64_t h = 1469598103934665603ull;
            for (size_t i = 0x30; i < ext; i++) h = (h ^ ((const uint8_t *)(uintptr_t)p->code[ix])[i]) * 1099511628211ull;
            LOG("[glsl] %s %llx (max %#llx, extent %#zx, hash %016llx):\n%s\n", ix ? "fs" : "vs", (unsigned long long)want,
                (unsigned long long)p->cmax[ix], ext, (unsigned long long)h, si && si->msl ? si->msl : "(none)");
            wants[k] = 0;  // (once)
        }
    }
    if (!p->vi->msl) {
        if (atomic_load(&p->urgent)) prog_tell_failure(p);
        prog_failed(p);
        return;
    }
    if (!p->fi->msl) {
        if (atomic_load(&p->urgent)) prog_tell_failure(p);
        if (getenv("CTOAD_SAVE_MSL")) {  // the raw words, to look at what failed: build/glsl/<addr>_fs.hex
            char path[256];
            mkdir("build/glsl", 0755);
            snprintf(path, sizeof path, "build/glsl/%llx_fs.hex", (unsigned long long)p->code[1]);
            FILE *f = fopen(path, "w");
            const uint64_t *w = (const uint64_t *)(uintptr_t)(p->code[1] + 0x80);  // (after the 0x80-byte header)
            for (size_t i = 0; f && i < 512 && i * 8 + 0x80 < p->cmax[1]; i++) fprintf(f, "%04zx %016llx\n", i * 8, (unsigned long long)w[i]);
            if (f) fclose(f);
        }
        prog_failed(p);
        return;
    }
    p->vs_uses_vid = strstr(p->vi->msl, "gl_VertexIndex") != NULL;
    variant_record(p);  // (a setting's own version: for the shader preparation - see variants_load)
    // A huge shader: Odyssey has a fragment shader of ~35,700 instructions (~380 KB of code: 3 MB of GLSL, 6.8 MB of
    // SPIR-V; every other one is under 1 MB of SPIR-V). NVIDIA's and AMD's compilers worked on it for minutes and took
    // ~11 GB (it was in players' lists of programs drawn in a scene's first frames: built at every boot). So it is
    // compiled without the driver's optimizations, only once a draw needs it, never blocking (its draws are skipped
    // until it is ready). CTOAD_HUGE_SHADER=<GLSL bytes>: the limit (0: none).
    {
        static long lim = -1;
        if (lim < 0) lim = getenv("CTOAD_HUGE_SHADER") ? atol(getenv("CTOAD_HUGE_SHADER")) : 1536 * 1024;
        p->huge = lim > 0 && (strlen(p->vi->msl) > (size_t)lim || strlen(p->fi->msl) > (size_t)lim);
    }
    save_glsl(p->vi->msl, p->code[0], "vs");
    save_glsl(p->fi->msl, p->code[1], "fs");
    atomic_store(&p->step, PSTEP_COMPILE);
    if (t_build_here && !p->huge) compile_program(p);
    else queue_job(compile_program, p, atomic_load(&p->urgent) ? 0 : 1);
}

// Its next step to the urgent queues (once per step: a step queued twice runs once anyway, the step claim). A step
// running now goes on to the next one urgently itself (it reads p->urgent when done).
static void prog_urge(Prog *p) {
    atomic_store(&p->urgent, true);
    int s = atomic_load(&p->step);
    if ((s != PSTEP_TRANSLATE && s != PSTEP_COMPILE && s != PSTEP_LIBS) || atomic_exchange(&p->urged, s + 1) == s + 1) return;
    if (s == PSTEP_TRANSLATE) queue_translate(translate_program, p, 0);
    else if (s == PSTEP_COMPILE) queue_job(compile_program, p, 0);
    else queue_job(build_libs, p, 0);
}

// Only restore libraries on the render thread when the draw has opted into waiting.
// Even a driver cache hit can take longer than a frame.
static void prog_need(Prog *p) {
    if (!sync_shaders() || p->huge) { prog_urge(p); return; }
    if (atomic_load(&p->step) == PSTEP_LIBS && libs_from_cache(p)) return;
    atomic_store(&p->urgent, true);
    t_build_here = true;
    if (atomic_load(&p->step) == PSTEP_TRANSLATE) translate_program(p);  // (a huge one goes on off-thread from there)
    if (atomic_load(&p->step) == PSTEP_COMPILE && !p->huge) compile_program(p);
    // The libraries the driver has saved are taken here; one it must compile goes to a worker - the draw waits for it
    // within the frame's budget (built). Compiled here, one after another, a scene's first frame stood 41 s on an
    // RTX 5070 Ti (#210: 18 libraries, ~3 s each on RTX 50-series drivers; the workers make them side by side).
    // CTOAD_SYNC_LIBS_HERE=1: compiled here, as before.
    static int libs_here = -1;
    if (libs_here < 0) libs_here = getenv("CTOAD_SYNC_LIBS_HERE") && atoi(getenv("CTOAD_SYNC_LIBS_HERE"));
    if (atomic_load(&p->step) == PSTEP_LIBS && !p->huge) {
        if (libs_here) build_libs(p);
        else if (!libs_from_cache(p)) prog_urge(p);
    }
    t_build_here = false;
}

#define PROG_TAB 65536  // (open addressing, never shrinks: a full table skips new programs instead of hanging)
static struct { uint64_t key; Prog *prog; } prog_tab[PROG_TAB];
static pthread_mutex_t prog_lock = PTHREAD_MUTEX_INITIALIZER;  // (draws: render thread; set-ups: the game's threads)
static _Atomic int stat_ahead, stat_ahead_drawn;

// The program for these shaders and keys, created (and its build queued) when new: for a draw (while builds block, built
// right here), set up by the game ahead of its first draw (renderer_program_hint: low priority), or bound by a
// submission about to run (prefetch_programs: urgent, never right here).
enum { PF_DRAW, PF_AHEAD, PF_AHEAD_WARM, PF_PREFETCH };  // (warm: drawn in a scene's first frames before: urgent)
static Prog *program_for(NvnProgram *np, const ShaderKey *vkey, const ShaderKey *fkey, int how) {
    bool ahead = how == PF_AHEAD || how == PF_AHEAD_WARM;
    if (!(np->stage_mask & 1) || !(np->stage_mask & 2)) return NULL;
    // (the table's key, in memory only: 8 bytes a step - byte by byte over the code addresses and the whole vertex key
    // it was ~0.45% of the game's CPU time on a handheld PC, at every draw)
    extern uint64_t prog_key_hash(const NvnProgram *np, const ShaderKey *vkey, const ShaderKey *fkey);
    uint64_t h = prog_key_hash(np, vkey, fkey);
    pthread_mutex_lock(&prog_lock);
    uint32_t slot = (uint32_t)(h ^ (h >> 31)) & (PROG_TAB - 1), probes = 0;
    while (prog_tab[slot].key && prog_tab[slot].key != h && ++probes < PROG_TAB) slot = (slot + 1) & (PROG_TAB - 1);
    if (prog_tab[slot].key == h) {
        Prog *p = prog_tab[slot].prog;
        pthread_mutex_unlock(&prog_lock);
        return p;
    }
    if (prog_tab[slot].key) {
        pthread_mutex_unlock(&prog_lock);
        static int full;
        if (!full++) LOG("[vk] program table full (%d)\n", PROG_TAB);
        return NULL;
    }
    Prog *p = calloc(1, sizeof *p);
    atomic_fetch_add(&dbg_progs, 1);
    for (int i = 0; i < 2; i++) {
        p->code[i] = np->stages[i].code_addr;
        p->cmax[i] = np->stages[i].const_offset ? np->stages[i].const_offset : 0x10000;
        p->csize[i] = np->stages[i].const_offset ? np->stages[i].const_size : 0;
    }
    p->vkey = *vkey;
    p->fkey = *fkey;
    p->ahead = ahead;
    if (ahead) for (int i = 0; i < 2; i++) p->code_sum[i] = code_sum(p->code[i]);
    if (how != PF_AHEAD) atomic_store(&p->urgent, true);
    prog_tab[slot].key = h;
    prog_tab[slot].prog = p;
    pthread_mutex_unlock(&prog_lock);
    static int logp = -1;
    if (logp < 0) logp = getenv("CTOAD_LOG_PROGS") != NULL;
    if (logp && !ahead) {
        uint32_t rk = 0;
        for (int i = 0; i < 8; i++) if (fkey->rt_kind[i]) rk |= 1u << i;
        LOG("[prog] draw vs=%llx fs=%llx frame %llu rk %x (not set up ahead)\n", (unsigned long long)p->code[0],
            (unsigned long long)p->code[1], (unsigned long long)renderer_present_count(), rk);
    }
    if (ahead) atomic_fetch_add(&stat_ahead, 1);
    // (here too: a program restored from the saved pipelines is never translated - soft shadow edges came only that way)
    if (!ahead) variant_record(p);
    if (how == PF_AHEAD) queue_translate(translate_program, p, 1);
    else if (how == PF_DRAW && sync_shaders()) prog_need(p);
    else prog_urge(p);
    return p;
}

// What a draw puts in the shader keys besides its render target kinds (draw_)
static void base_keys(ShaderKey *vkey, ShaderKey *fkey) {
    memset(vkey, 0, sizeof *vkey);
    memset(fkey, 0, sizeof *fkey);
    vkey->glsl = fkey->glsl = 1;
    vkey->flip_y = fkey->flip_y = nvn_window_origin() == 0;
    vkey->depth_minus_one = nvn_depth_mode() == 0;
}

// Programs drawn before: a hash of the start of both shaders' code each (a collision only compiles one more program),
// and whether it was drawn while builds block or held a frame during gameplay. What this player's runs drew:
// cache/drawn_programs.bin (bit 0 of each hash = warm). A release may
// have such a list next to the program (known_programs.txt, tools/known_programs.py: hashes only, no game data); none
// ships now - every program is prepared (pc_all). Bulk set-ups of these are compiled ahead, warm ones with their libraries
// right away (renderer_program_hint).
#define DRAWN_TAB 32768
static uint64_t drawn_tab[DRAWN_TAB];  // (hash | 1)
static bool drawn_warm[DRAWN_TAB];
static int drawn_n, drawn_new;
static pthread_mutex_t drawn_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t hash_words(uint64_t h, const void *p, size_t n);

static uint64_t prog_code_hash(uint64_t vs, uint64_t vmax, uint64_t fs, uint64_t fmax) {
    uint64_t h = hash_words(0x9e3779b97f4a7c15ull, (const void *)(uintptr_t)vs, vmax < 2048 ? vmax : 2048);
    h = hash_words(h, (const void *)(uintptr_t)fs, fmax < 2048 ? fmax : 2048);
    return h | 1;
}

static int drawn_slot(uint64_t h) {  // (drawn_lock held) its slot, or a free one; -1: full
    uint32_t slot = (uint32_t)(h ^ (h >> 31)) & (DRAWN_TAB - 1), probes = 0;
    while (drawn_tab[slot] && drawn_tab[slot] != h && ++probes < DRAWN_TAB) slot = (slot + 1) & (DRAWN_TAB - 1);
    return drawn_tab[slot] == h || (!drawn_tab[slot] && drawn_n < DRAWN_TAB / 2) ? (int)slot : -1;
}

static bool drawn_insert(uint64_t h, bool warm) {  // (drawn_lock held) true: new to the table, or now warm
    int s = drawn_slot(h | 1);
    if (s < 0 || (drawn_tab[s] && (drawn_warm[s] || !warm))) return false;
    if (!drawn_tab[s]) { drawn_tab[s] = h | 1; drawn_n++; }
    drawn_warm[s] |= warm;
    return true;
}

static void drawn_load(void) {  // (drawn_lock held, once)
    static bool loaded;
    if (loaded) return;
    loaded = true;
    char path[1100];
    if (rt_resource("known_programs.txt", NULL, path, sizeof path)) {
        FILE *f = fopen(path, "r");
        char line[128];
        unsigned long long h;
        int w;
        while (f && fgets(line, sizeof line, f))
            if (line[0] != '#' && sscanf(line, "%llx %d", &h, &w) == 2) drawn_insert(h, w != 0);
        if (f) fclose(f);
    }
    int shipped = drawn_n;
    FILE *f = fopen("cache/drawn_programs.bin", "rb");
    uint64_t h;
    while (f && fread(&h, 8, 1, f) == 1) if (h) drawn_insert(h, h & 1);
    if (f) fclose(f);
    LOG("[vk] programs drawn before: %d shipped, %d more from earlier runs (compiled ahead when the game sets them up)\n",
        shipped, drawn_n - shipped);
}

static bool drawn_has(uint64_t h, bool *warm) {
    pthread_mutex_lock(&drawn_lock);
    drawn_load();
    int s = drawn_slot(h | 1);
    bool r = s >= 0 && drawn_tab[s];
    *warm = r && drawn_warm[s];
    pthread_mutex_unlock(&drawn_lock);
    return r;
}

// Builds while playing, by cause (stutter work, 2026-11-19): what had to be translated (kind 0: GLSL -> SPIR-V) or
// compiled by the driver (1: a library compile; 2: a library found in the pipeline cache) - for a program not in the
// lists setup prepares (cause 0), for a program the setup prepared in its float-output version but drawn into an
// integer target or the dithered final copy (1: another output version), or for neither (2). Logged every 100.
static _Atomic uint32_t census_n[3][3];
static _Atomic uint64_t census_us[3][3];
void vk_census_report(void);
static void build_census(const Prog *p, int kind, uint64_t t0) {
    if (g_vk.headless) return;  // (the setup's own process)
    bool warm, known = drawn_has(prog_code_hash(p->code[0], p->cmax[0], p->code[1], p->cmax[1]), &warm);
    bool variant = false;
    for (int i = 0; i < 8; i++) variant |= p->fkey.rt_kind[i] != 0;
    int cause = !known ? 0 : variant ? 1 : 2;
    atomic_fetch_add(&census_n[kind][cause], 1);
    atomic_fetch_add(&census_us[kind][cause], (plat_now_ns() - t0) / 1000);
    static _Atomic uint32_t total;
    if (atomic_fetch_add(&total, 1) % 100 == 99) vk_census_report();
}
// (also at the quit: tools/release.sh reads the last one - a new player's play must not translate shaders)
void vk_census_report(void) {
    static const char *const k[3] = {"translated", "compiled", "from cache"};
    for (int i = 0; i < 3; i++)
        LOG("[census] %-10s: not prepared %u (%.0f ms), output version %u (%.0f ms), other %u (%.0f ms)\n", k[i],
            census_n[i][0], census_us[i][0] / 1e3, census_n[i][1], census_us[i][1] / 1e3, census_n[i][2], census_us[i][2] / 1e3);
    extern _Atomic uint32_t g_lib_hits, g_lib_miss;
    extern _Atomic uint64_t g_lib_miss_us;
    LOG("[census] libraries : %u from the game's pipeline cache, %u made by the driver (%.0f ms)\n", atomic_load(&g_lib_hits),
        atomic_load(&g_lib_miss), atomic_load(&g_lib_miss_us) / 1e3);
}

void vk_drawn_programs_save(void) {
    pthread_mutex_lock(&drawn_lock);
    if (drawn_new) {
        mkdir("cache", 0755);
        FILE *f = fopen("cache/drawn_programs.bin.tmp", "wb");
        bool ok = f != NULL;
        for (int i = 0; ok && i < DRAWN_TAB; i++) {
            uint64_t h = drawn_tab[i] ? (drawn_tab[i] & ~1ull) | drawn_warm[i] : 0;
            if (h) ok = fwrite(&h, 8, 1, f) == 1;
        }
        if (f) fclose(f);
        if (ok) { remove("cache/drawn_programs.bin"); rename("cache/drawn_programs.bin.tmp", "cache/drawn_programs.bin"); drawn_new = 0; }
    }
    pthread_mutex_unlock(&drawn_lock);
}

static void drawn_add(Prog *p, bool held) {
    uint64_t h = prog_code_hash(p->code[0], p->cmax[0], p->code[1], p->cmax[1]);
    pthread_mutex_lock(&drawn_lock);
    drawn_load();
    bool changed = drawn_insert(h, held || builds_block());
    bool save = changed && ++drawn_new >= 100 && !held;  // (also now and then: a killed run keeps it)
    pthread_mutex_unlock(&drawn_lock);
    if (save) vk_drawn_programs_save();
    if (changed && held) {
        atomic_fetch_add(&g_lists_dirty, 1);  // (saved by the autosave, without the pipeline cache)
    }
}

static void remember_frame_hold(Prog *p) {
    if (p->frame_hold_recorded) return;
    p->frame_hold_recorded = true;
    if (shader_time_ms() >= 0)
        LOG("[shtime] frame %llu held for vs=%llx fs=%llx (program step %d) - target %ux%u fmt %#x, blend %08x%s%s\n",
            (unsigned long long)renderer_present_count(), (unsigned long long)p->code[0],
            (unsigned long long)p->code[1], atomic_load(&p->step), g_draw_rt_w, g_draw_rt_h, g_draw_rt_fmt, g_draw_blend,
            g_draw_clipped ? ", clipped" : "", g_draw_overlay ? ", overlay" : "");
    drawn_add(p, true);
}

// Programs set up ahead: the game sets up its programs (nvnProgramSetShaders, objects.c) before it draws them, a model's
// material variations as the model loads (mostly while a stage loads, a few frames before their first draw), layout
// and font shaders at boot. Each is translated and turned into SPIR-V modules right then in the background, with the
// keys a draw will use (the vertex formats no longer matter: translate.c vattr; float render targets assumed); the
// driver's compile (its libraries) waits for the first draw (compile_program: memory), which takes them from the
// driver's cache when it has them, else moves them to the front (prog_need) - except for programs drawn warm before
// (drawn_tab: in a scene's first frames, which wait for them), built whole right away and urgently: a stage loading
// compiles the programs its first frames need. Bulk set-ups (bulk: every variation of agl's shader archives, every
// shader of an effect resource - ~25,000 at boot, a few hundred ever drawn) only when drawn before.
// A model's material set up as a stage loads that was drawn before (in any run, any scene) is built whole right away
// too: a new player's first frame of the Sand Kingdom (2026-11-02, cold caches) stood 2.4 s for the 450 libraries of
// such programs (all drawn then), the loading screen before it 10 s long. Off by default since 2026-11-17: with the
// pipeline binaries and the warm-up that came after, only warm programs (drawn in a scene's first frames) are built whole;
// the others get their libraries at their first draw. Each built whole holds ~4 MB of NVIDIA driver memory and the boot
// alone set up ~1,450 of them: 16 GB PC settings, Cap -> Sand -> Metro -> Wooded, 2 runs each with an empty driver
// cache: in RAM 11.7 -> 10.3 GB at start, 13.6-14.2 -> 11.7-12.3 GB after three kingdoms; worst frames and frames over
// 50 ms the same (437 / 439 ms vs 428 / 496 ms once, an empty-cache effect in both). CTOAD_PREWARM_KNOWN=1: built whole.
// CTOAD_PREWARM=0: programs build when first drawn; =2: bulk ones too.
static _Atomic uint64_t prog_setups;  // programs the game set up so far (backend_execute: when to prefetch)
void renderer_program_hint(NvnProgram *np, bool bulk) {
    atomic_fetch_add(&prog_setups, 1);
    static int on = -1, known_whole = -1;
    if (on < 0) { const char *e = getenv("CTOAD_PREWARM"); on = e ? atoi(e) : 1; }
    if (known_whole < 0) { const char *e = getenv("CTOAD_PREWARM_KNOWN"); known_whole = e ? atoi(e) != 0 : 0; }
    if (!on || !g_vk.dev || (np->stage_mask & 3) != 3) return;
    // Low memory (settings: Memory use): nothing set up ahead - each program is translated and built at its first draw
    // (from the driver's cache when it has it: a few ms; 6.5 GB in RAM instead of 9.4, Cascade, NVIDIA)
    if (settings_low_memory() && !getenv("CTOAD_PREWARM")) return;
    bool warm = false;
    bool known = drawn_has(prog_code_hash(np->stages[0].code_addr, np->stages[0].const_offset ? np->stages[0].const_offset : 0x10000,
                                          np->stages[1].code_addr, np->stages[1].const_offset ? np->stages[1].const_offset : 0x10000),
                           &warm);
    if (bulk && !known && on < 2) return;
    // CTOAD_PREWARM_BULK=0 (tests): no bulk set-ups at all, also those drawn before - the boot hands over every
    // kingdom's programs at once; a stage load still sets up its own
    static int bulk_on = -1;
    if (bulk_on < 0) { const char *e = getenv("CTOAD_PREWARM_BULK"); bulk_on = e ? atoi(e) != 0 : 1; }
    if (bulk && !bulk_on) return;
    // CTOAD_PREWARM=3: only programs drawn before (in any run: drawn_tab). A stage load hands over thousands of
    // programs (every material of every model), most never drawn; a handheld PC sets them up at ~70 a second on its 4
    // cores - about a core busy for minutes after each kingdom change. Handheld, 3 tours each (2026-11-16): Metro 52.3 ->
    // 57.2 FPS and fewer frames over 33 ms, but more 20-33 ms frames in Sand (first draws). Not the default: the
    // Shaders option "Only set up shaders seen before" (settings shader_known_only) turns it on when CTOAD_PREWARM
    // isn't set.
    if ((on == 3 || (on == 1 && g_settings.shader_known_only && !getenv("CTOAD_PREWARM"))) && !known) return;
    ShaderKey vkey, fkey;
    base_keys(&vkey, &fkey);
    static int warm_whole = -1;  // (CTOAD_PREWARM_WARM=0, tests: warm programs too get their libraries at their first draw)
    if (warm_whole < 0) { const char *e = getenv("CTOAD_PREWARM_WARM"); warm_whole = e ? atoi(e) != 0 : 1; }
    program_for(np, &vkey, &fkey, (warm && warm_whole) || (known && !bulk && known_whole) ? PF_AHEAD_WARM : PF_AHEAD);
}

static Prog *get_program(NvnProgram *np, ShaderKey *vkey, ShaderKey *fkey) {
    Prog *p = program_for(np, vkey, fkey, PF_DRAW);
    if (!p) return NULL;
    if (!p->brx_checked && maxwell_brx_table && atomic_load(&p->state) == 1) {
        // (which places draw the shaders the BRX tables changed - translate.c brx_table: none seen in play so far)
        p->brx_checked = true;
        if (p->fi && p->fi->brx_table)
            LOG("[brx] used: vs=%llx fs=%llx spv=%016llx (frame %llu)\n", (unsigned long long)p->code[0], (unsigned long long)p->code[1],
                (unsigned long long)p->spv_key[1], (unsigned long long)renderer_present_count());
    }
    if (!p->drawn) {
        p->drawn = true;
        drawn_add(p, false);
        static int logp = -1;  // (CTOAD_LOG_PROGS: how far it got before its first draw)
        if (logp < 0) logp = getenv("CTOAD_LOG_PROGS") != NULL;
        if (logp && p->ahead) {
            int n = atomic_fetch_add(&stat_ahead_drawn, 1) + 1;
            static int ready, modules;
            ready += atomic_load(&p->state) == 1;
            modules += atomic_load(&p->step) == PSTEP_LIBS;
            LOG("[prog] first draw vs=%llx fs=%llx frame %llu: %s (set up ahead: %d, drawn %d, built %d, to its libraries %d)\n",
                (unsigned long long)p->code[0], (unsigned long long)p->code[1], (unsigned long long)renderer_present_count(),
                atomic_load(&p->state) == 1 ? "built" : atomic_load(&p->step) == PSTEP_LIBS ? "modules" : "building",
                atomic_load(&stat_ahead), n, ready, modules);
        }
    }
    if (atomic_load(&p->state) == 0) prog_need(p);
    return p;
}

// ================================================================== vertex formats / fixed function tables
// How the vertex shader receives an attribute: 0 float, 1 signed int, 2 unsigned int (the raw integer), 3 / 4 an
// unsigned / signed 32-bit integer the hardware converts to float (NVN's *32_UI2F / *32_I2F: Vulkan has no 32-bit
// SCALED formats, so the shader converts; runtime/nvn/maxwell/translate.c).
static int attr_kind(uint32_t fmt) {
    switch (fmt) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x1B: case 0x20: case 0x23:
    case 0x27: case 0x2C: case 0x2F: case 0x3E: case 0x6F: case 0x74: case 0x77:
        return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x1C: case 0x21: case 0x24:
    case 0x28: case 0x2D: case 0x30: case 0x6A: case 0x70: case 0x75: case 0x78:
        return 1;
    case 0x55: case 0x5B: case 0x61: case 0x67:  // R / RG / RGB / RGBA 32 UI2F
        return 3;
    case 0x56: case 0x5C: case 0x62: case 0x68:  // ... 32 I2F
        return 4;
    default: return 0;
    }
}

static VkFormat vertex_format(uint32_t f) {
    switch (f) {
    case 0x01: return VK_FORMAT_R8_UNORM;
    case 0x02: return VK_FORMAT_R8_SNORM;
    case 0x03: return VK_FORMAT_R8_UINT;
    case 0x04: return VK_FORMAT_R8_SINT;
    case 0x05: return VK_FORMAT_R16_SFLOAT;
    case 0x06: return VK_FORMAT_R16_UNORM;
    case 0x07: return VK_FORMAT_R16_SNORM;
    case 0x08: return VK_FORMAT_R16_UINT;
    case 0x09: return VK_FORMAT_R16_SINT;
    case 0x0A: return VK_FORMAT_R32_SFLOAT;
    case 0x0B: return VK_FORMAT_R32_UINT;
    case 0x0C: return VK_FORMAT_R32_SINT;
    case 0x0D: return VK_FORMAT_R8G8_UNORM;
    case 0x0E: return VK_FORMAT_R8G8_SNORM;
    case 0x0F: return VK_FORMAT_R8G8_UINT;
    case 0x10: return VK_FORMAT_R8G8_SINT;
    case 0x11: return VK_FORMAT_R16G16_SFLOAT;
    case 0x12: return VK_FORMAT_R16G16_UNORM;
    case 0x13: return VK_FORMAT_R16G16_SNORM;
    case 0x14: return VK_FORMAT_R16G16_UINT;
    case 0x15: return VK_FORMAT_R16G16_SINT;
    case 0x16: return VK_FORMAT_R32G32_SFLOAT;
    case 0x17: return VK_FORMAT_R32G32_UINT;
    case 0x18: return VK_FORMAT_R32G32_SINT;
    case 0x19: return VK_FORMAT_R8G8B8_UNORM;
    case 0x1A: return VK_FORMAT_R8G8B8_SNORM;
    case 0x1B: return VK_FORMAT_R8G8B8_UINT;
    case 0x1C: return VK_FORMAT_R8G8B8_SINT;
    case 0x1D: return VK_FORMAT_R16G16B16_SFLOAT;
    case 0x1E: return VK_FORMAT_R16G16B16_UNORM;
    case 0x1F: return VK_FORMAT_R16G16B16_SNORM;
    case 0x20: return VK_FORMAT_R16G16B16_UINT;
    case 0x21: return VK_FORMAT_R16G16B16_SINT;
    case 0x22: return VK_FORMAT_R32G32B32_SFLOAT;
    case 0x23: return VK_FORMAT_R32G32B32_UINT;
    case 0x24: return VK_FORMAT_R32G32B32_SINT;
    case 0x25: return VK_FORMAT_R8G8B8A8_UNORM;
    case 0x26: return VK_FORMAT_R8G8B8A8_SNORM;
    case 0x27: return VK_FORMAT_R8G8B8A8_UINT;
    case 0x28: return VK_FORMAT_R8G8B8A8_SINT;
    case 0x29: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 0x2A: return VK_FORMAT_R16G16B16A16_UNORM;
    case 0x2B: return VK_FORMAT_R16G16B16A16_SNORM;
    case 0x2C: return VK_FORMAT_R16G16B16A16_UINT;
    case 0x2D: return VK_FORMAT_R16G16B16A16_SINT;
    case 0x2E: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 0x2F: return VK_FORMAT_R32G32B32A32_UINT;
    case 0x30: return VK_FORMAT_R32G32B32A32_SINT;
    case 0x3D: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 0x3E: return VK_FORMAT_A2B10G10R10_UINT_PACK32;
    case 0x69: return VK_FORMAT_A2B10G10R10_SNORM_PACK32;
    case 0x6A: return VK_FORMAT_A2B10G10R10_SINT_PACK32;
    case 0x6B: return VK_FORMAT_A2B10G10R10_USCALED_PACK32;
    case 0x6C: return VK_FORMAT_A2B10G10R10_SSCALED_PACK32;
    case 0x3F: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case 0x40: return VK_FORMAT_E5B9G9R9_UFLOAT_PACK32;
    // integer to float (UI2F / I2F): SCALED formats; the 32-bit ones read as integers, the shader converts (attr_kind)
    case 0x51: return VK_FORMAT_R8_USCALED;
    case 0x52: return VK_FORMAT_R8_SSCALED;
    case 0x53: return VK_FORMAT_R16_USCALED;
    case 0x54: return VK_FORMAT_R16_SSCALED;
    case 0x55: return VK_FORMAT_R32_UINT;
    case 0x56: return VK_FORMAT_R32_SINT;
    case 0x57: return VK_FORMAT_R8G8_USCALED;
    case 0x58: return VK_FORMAT_R8G8_SSCALED;
    case 0x59: return VK_FORMAT_R16G16_USCALED;
    case 0x5A: return VK_FORMAT_R16G16_SSCALED;
    case 0x5B: return VK_FORMAT_R32G32_UINT;
    case 0x5C: return VK_FORMAT_R32G32_SINT;
    case 0x5D: return VK_FORMAT_R8G8B8_USCALED;
    case 0x5E: return VK_FORMAT_R8G8B8_SSCALED;
    case 0x5F: return VK_FORMAT_R16G16B16_USCALED;
    case 0x60: return VK_FORMAT_R16G16B16_SSCALED;
    case 0x61: return VK_FORMAT_R32G32B32_UINT;
    case 0x62: return VK_FORMAT_R32G32B32_SINT;
    case 0x63: return VK_FORMAT_R8G8B8A8_USCALED;
    case 0x64: return VK_FORMAT_R8G8B8A8_SSCALED;
    case 0x65: return VK_FORMAT_R16G16B16A16_USCALED;
    case 0x66: return VK_FORMAT_R16G16B16A16_SSCALED;
    case 0x67: return VK_FORMAT_R32G32B32A32_UINT;
    case 0x68: return VK_FORMAT_R32G32B32A32_SINT;
    // RGBX: the RGBA layout (the shader doesn't read the X)
    case 0x6D: return VK_FORMAT_R8G8B8A8_UNORM;
    case 0x6E: return VK_FORMAT_R8G8B8A8_SNORM;
    case 0x6F: return VK_FORMAT_R8G8B8A8_UINT;
    case 0x70: return VK_FORMAT_R8G8B8A8_SINT;
    case 0x71: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 0x72: return VK_FORMAT_R16G16B16A16_UNORM;
    case 0x73: return VK_FORMAT_R16G16B16A16_SNORM;
    case 0x74: return VK_FORMAT_R16G16B16A16_UINT;
    case 0x75: return VK_FORMAT_R16G16B16A16_SINT;
    case 0x76: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 0x77: return VK_FORMAT_R32G32B32A32_UINT;
    case 0x78: return VK_FORMAT_R32G32B32A32_SINT;
    case 0x98: case 0x99: return VK_FORMAT_B8G8R8A8_UNORM;
    default: {
        static uint8_t told[256];
        if (f < 256 && !told[f]++) LOG("[vk] vertex format %#x not mapped: read as 4 floats\n", f);
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
    }
}

// 3-component 8/16-bit vertex formats aren't universally supported: read 4 components instead.
// (GLSL contract, runtime/nvn/maxwell/shader.h) what an NVN vertex format is bound as - a float format keeping the value -
// and the kind the vertex shader turns it back with (push constant): integers of 8 / 16 bits as SCALED (exact), of 32
// bits as SFLOAT (the bits; NVN's *32_UI2F / *32_I2F the shader converts). Programs so compile without the formats.
static VkFormat vertex_input_format(uint32_t fmt, uint32_t *kind) {
    VkFormat f = vertex_format(fmt);
    *kind = 0;
    switch (f) {
    case VK_FORMAT_R8_UINT: *kind = 2; return VK_FORMAT_R8_USCALED;
    case VK_FORMAT_R8_SINT: *kind = 1; return VK_FORMAT_R8_SSCALED;
    case VK_FORMAT_R16_UINT: *kind = 2; return VK_FORMAT_R16_USCALED;
    case VK_FORMAT_R16_SINT: *kind = 1; return VK_FORMAT_R16_SSCALED;
    case VK_FORMAT_R8G8_UINT: *kind = 2; return VK_FORMAT_R8G8_USCALED;
    case VK_FORMAT_R8G8_SINT: *kind = 1; return VK_FORMAT_R8G8_SSCALED;
    case VK_FORMAT_R16G16_UINT: *kind = 2; return VK_FORMAT_R16G16_USCALED;
    case VK_FORMAT_R16G16_SINT: *kind = 1; return VK_FORMAT_R16G16_SSCALED;
    case VK_FORMAT_R8G8B8_UINT: *kind = 2; return VK_FORMAT_R8G8B8_USCALED;
    case VK_FORMAT_R8G8B8_SINT: *kind = 1; return VK_FORMAT_R8G8B8_SSCALED;
    case VK_FORMAT_R16G16B16_UINT: *kind = 2; return VK_FORMAT_R16G16B16_USCALED;
    case VK_FORMAT_R16G16B16_SINT: *kind = 1; return VK_FORMAT_R16G16B16_SSCALED;
    case VK_FORMAT_R8G8B8A8_UINT: *kind = 2; return VK_FORMAT_R8G8B8A8_USCALED;
    case VK_FORMAT_R8G8B8A8_SINT: *kind = 1; return VK_FORMAT_R8G8B8A8_SSCALED;
    case VK_FORMAT_R16G16B16A16_UINT: *kind = 2; return VK_FORMAT_R16G16B16A16_USCALED;
    case VK_FORMAT_R16G16B16A16_SINT: *kind = 1; return VK_FORMAT_R16G16B16A16_SSCALED;
    case VK_FORMAT_A2B10G10R10_UINT_PACK32: *kind = 2; return VK_FORMAT_A2B10G10R10_USCALED_PACK32;
    case VK_FORMAT_A2B10G10R10_SINT_PACK32: *kind = 1; return VK_FORMAT_A2B10G10R10_SSCALED_PACK32;
    case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: f = VK_FORMAT_R32_SFLOAT; break;
    case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R32G32_SINT: f = VK_FORMAT_R32G32_SFLOAT; break;
    case VK_FORMAT_R32G32B32_UINT: case VK_FORMAT_R32G32B32_SINT: f = VK_FORMAT_R32G32B32_SFLOAT; break;
    case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT: f = VK_FORMAT_R32G32B32A32_SFLOAT; break;
    default: return f;
    }
    int ak = attr_kind(fmt);
    *kind = ak == 3 || ak == 4 ? (uint32_t)ak : 0;
    return f;
}

static VkFormat vertex_format_supported(VkFormat f) {
    static uint8_t known[256];  // 1 ok, 2 not
    uint32_t i = f < 256 ? f : 0;
    if (!known[i]) {
        VkFormatProperties p;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, f, &p);
        known[i] = (p.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) ? 1 : 2;
    }
    if (known[i] == 1) return f;
    { static uint8_t told[256]; if (!told[i]++) LOG("[vk] vertex format %d unsupported: read as 4 components\n", f); }
    switch (f) {
    case VK_FORMAT_R8G8B8_UNORM: return VK_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_R8G8B8_SNORM: return VK_FORMAT_R8G8B8A8_SNORM;
    case VK_FORMAT_R8G8B8_UINT: return VK_FORMAT_R8G8B8A8_UINT;
    case VK_FORMAT_R8G8B8_SINT: return VK_FORMAT_R8G8B8A8_SINT;
    case VK_FORMAT_R16G16B16_SFLOAT: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case VK_FORMAT_R16G16B16_UNORM: return VK_FORMAT_R16G16B16A16_UNORM;
    case VK_FORMAT_R16G16B16_SNORM: return VK_FORMAT_R16G16B16A16_SNORM;
    case VK_FORMAT_R16G16B16_UINT: return VK_FORMAT_R16G16B16A16_UINT;
    case VK_FORMAT_R16G16B16_SINT: return VK_FORMAT_R16G16B16A16_SINT;
    case VK_FORMAT_R8G8B8_USCALED: return VK_FORMAT_R8G8B8A8_USCALED;
    case VK_FORMAT_R8G8B8_SSCALED: return VK_FORMAT_R8G8B8A8_SSCALED;
    case VK_FORMAT_R16G16B16_USCALED: return VK_FORMAT_R16G16B16A16_USCALED;
    case VK_FORMAT_R16G16B16_SSCALED: return VK_FORMAT_R16G16B16A16_SSCALED;
    default: return VK_FORMAT_R32G32B32A32_SFLOAT;
    }
}

static VkBlendFactor blend_factor(uint8_t f) {
    switch (f) {
    case 1: return VK_BLEND_FACTOR_ZERO;
    case 2: return VK_BLEND_FACTOR_ONE;
    case 3: return VK_BLEND_FACTOR_SRC_COLOR;
    case 4: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 5: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 6: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_DST_ALPHA;
    case 8: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 9: return VK_BLEND_FACTOR_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 11: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x10: return VK_BLEND_FACTOR_SRC1_COLOR;
    case 0x11: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;
    case 0x12: return VK_BLEND_FACTOR_SRC1_ALPHA;
    case 0x13: return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;
    case 0x61: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x62: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x63: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x64: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: {
        static uint8_t warned[256];
        if (!warned[f]++) LOG("[vk] unknown blend factor %#x\n", f);
        return VK_BLEND_FACTOR_ONE;
    }
    }
}

static VkBlendOp blend_op(uint8_t e) {
    switch (e) {
    case 2: return VK_BLEND_OP_SUBTRACT;
    case 3: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 4: return VK_BLEND_OP_MIN;
    case 5: return VK_BLEND_OP_MAX;
    default: return VK_BLEND_OP_ADD;
    }
}

static VkCompareOp compare_fn(uint8_t f) {
    switch (f) {
    case 1: return VK_COMPARE_OP_NEVER;
    case 2: return VK_COMPARE_OP_LESS;
    case 3: return VK_COMPARE_OP_EQUAL;
    case 4: return VK_COMPARE_OP_LESS_OR_EQUAL;
    case 5: return VK_COMPARE_OP_GREATER;
    case 6: return VK_COMPARE_OP_NOT_EQUAL;
    case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL;
    default: return VK_COMPARE_OP_ALWAYS;
    }
}

static VkStencilOp stencil_op(uint8_t o) {
    switch (o) {
    case 2: return VK_STENCIL_OP_ZERO;
    case 3: return VK_STENCIL_OP_REPLACE;
    case 4: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 5: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 6: return VK_STENCIL_OP_INVERT;
    case 7: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 8: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

static int rt_kind(uint32_t f) {
    switch (f) {
    case 0x03: case 0x08: case 0x0B: case 0x0F: case 0x14: case 0x17: case 0x27: case 0x2C: case 0x2F: case 0x3E: return 2;
    case 0x04: case 0x09: case 0x0C: case 0x10: case 0x15: case 0x18: case 0x28: case 0x2D: case 0x30: return 1;
    default: return 0;
    }
}

// ================================================================== graphics pipelines
// Everything a pipeline bakes in, captured by value so it can be built on a worker thread.
#define ZERO_BINDING 16
typedef struct {
    Prog *prog;
    VkFormat color[8], depth, stencil;
    uint32_t ncolor, samples;
    uint32_t attr_fmt[32], attr_off[32], attr_bind[32];
    uint32_t attr_mask;
    uint32_t stride[17], divisor[17], used_streams;
    uint8_t blend[8][8];
    uint8_t blend_on, a2c, topo_class, poly_fill;
    uint32_t write_mask[8];
} PipeKey;

// state: 0 building, 1 ready, 2 failed. async_link: built on a worker and its draws skipped until ready, never waited
// for (the huge shader; a fill mode's first library - see FillRec)
typedef struct { PipeKey k; VkPipeline pipe; _Atomic int state; bool recorded, async_link; } Pipe;
#define PIPE_TAB 65536  // (as PROG_TAB)
static struct { uint64_t key; Pipe *pipe; } pipe_tab[PIPE_TAB];

// 8 bytes a step (PipeKey is ~700 bytes, hashed per draw); in-memory tables only - hmix values are compared with
// stored constants (fragment-shader hashes) and must not change.
static uint64_t hash_words(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (; n >= 8; n -= 8, b += 8) { uint64_t w; memcpy(&w, b, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    for (; n; n--, b++) { h = (h ^ *b) * 0x100000001B3ull; }
    return h ^ (h >> 32);
}

static uint64_t hash_words(uint64_t h, const void *p, size_t n);
uint64_t prog_key_hash(const NvnProgram *np, const ShaderKey *vkey, const ShaderKey *fkey) {
    uint64_t a[2] = {np->stages[0].code_addr, np->stages[1].code_addr};
    uint64_t h = hash_words(0xcbf29ce484222325ull, a, sizeof a);
    h = hash_words(h, vkey, sizeof *vkey);
    h = hash_words(h, fkey->rt_kind, 8);
    // (and the fragment key's own switches: Shadow edges Soft is set on the fragment key alone - without these its
    // draws got the program without soft edges)
    uint8_t fs_bits[4] = {fkey->hud_filter, fkey->glow_comp, fkey->glow_chain, fkey->soft_shadow};
    h = hash_words(h, fs_bits, sizeof fs_bits);
    if (fkey->alpha_func) h = hash_words(h, &fkey->alpha_func, 1);  // (only then: the other keys hash as before)
    if (fkey->shadow_sharp) h = hash_words(h, &fkey->shadow_sharp, 1);  // (the same)
    if (fkey->wipe_mask) h = hash_words(h, &fkey->wipe_mask, 1);  // (the same)
    h ^= h >> 32;
    return h ? h : 1;
}
static uint64_t hmix(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001B3ull; }
    return h;
}

static VkPrimitiveTopology topo_class_base(uint8_t c) {
    return c == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : c == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

static void build_pipeline(void *arg) {
    Pipe *pp = arg;
    PipeKey *k = &pp->k;
    // (made here when its set-up didn't. None: this pipeline fails - not created with a null module, which the handheld
    // PC's driver crashes on, #180)
    if (!prog_modules(k->prog)) {
        atomic_store(&pp->state, 2);
        return;
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = k->prog->vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = k->prog->fs, .pName = "main"}};
    VkVertexInputAttributeDescription va[32];
    VkVertexInputBindingDescription vb[17];
    VkVertexInputBindingDivisorDescriptionEXT vd[17];
    uint32_t na = 0, nb = 0, nd = 0;
    for (int i = 0; i < 32; i++)
        if (k->attr_mask & (1u << i)) va[na++] = (VkVertexInputAttributeDescription){(uint32_t)i, k->attr_bind[i], k->attr_fmt[i], k->attr_off[i]};
    for (uint32_t s = 0; s < 17; s++) {
        if (!(k->used_streams & (1u << s))) continue;
        bool inst = k->divisor[s] != 0;
        vb[nb++] = (VkVertexInputBindingDescription){s, k->stride[s], inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        if (inst && k->divisor[s] > 1 && g_vk.divisor) vd[nd++] = (VkVertexInputBindingDivisorDescriptionEXT){s, k->divisor[s]};
    }
    VkPipelineVertexInputDivisorStateCreateInfoEXT dvi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
                                                          .vertexBindingDivisorCount = nd, .pVertexBindingDivisors = vd};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .pNext = nd ? &dvi : NULL,
                                               .vertexBindingDescriptionCount = nb, .pVertexBindingDescriptions = vb,
                                               .vertexAttributeDescriptionCount = na, .pVertexAttributeDescriptions = va};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = topo_class_base(k->topo_class)};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = k->poly_fill & 1 ? VK_POLYGON_MODE_FILL : VK_POLYGON_MODE_LINE,
                                                 // (only where the GPU has it on: a recipe recorded elsewhere - the
                                                 // shipped seed, the preparation lists - may ask for it on Intel's
                                                 // Windows driver, where it is off: device.c)
                                                 .depthClampEnable = (k->poly_fill & 2) && g_vk.features_depth_clamp, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)k->samples, .alphaToCoverageEnable = k->a2c};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < k->ncolor; i++) {
        cba[i].colorWriteMask = k->write_mask[i];
        if ((k->blend_on >> i) & 1) {
            const uint8_t *b = k->blend[i];
            cba[i].blendEnable = VK_TRUE;
            cba[i].srcColorBlendFactor = blend_factor(b[1]);
            cba[i].dstColorBlendFactor = blend_factor(b[2]);
            cba[i].srcAlphaBlendFactor = blend_factor(b[3]);
            cba[i].dstAlphaBlendFactor = blend_factor(b[4]);
            cba[i].colorBlendOp = blend_op(b[5]);
            cba[i].alphaBlendOp = blend_op(b[6]);
        }
    }
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = k->ncolor, .pAttachments = cba};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                           .dynamicStateCount = NDYN, .pDynamicStates = DYN};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = k->ncolor,
                                        .pColorAttachmentFormats = k->color, .depthAttachmentFormat = k->depth,
                                        .stencilAttachmentFormat = k->stencil};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = k->prog->layout};
    if (k->prog->huge) pi.flags |= VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
    PCACHE_FEEDBACK(fb);
    fb_ci.pNext = pi.pNext;
    pi.pNext = &fb_ci;
    uint64_t t0 = plat_now_ns();
    VkResult r = vkCreateGraphicsPipelines(g_vk.dev, k->prog->huge ? VK_NULL_HANDLE : g_vk.pcache, 1, &pi, NULL, &pp->pipe);  // (huge_cache)
    shader_time_log("pipeline", k->prog->code[1], t0);
    if (r != VK_SUCCESS) {
        static int n;
        if (n++ < 10) LOG("[vk] pipeline creation failed: %d\n", r);
    }
    pcache_note(&fb);
    atomic_fetch_add(&stat_compiles, 1);
    atomic_store(&pp->state, r == VK_SUCCESS ? 1 : 2);
}

// ---- pipeline libraries (g_vk.gpl, VK_EXT_graphics_pipeline_library)
// A pipeline in four parts: vertex input (layout of the vertex streams), pre-rasterization (the vertex shader), fragment
// shader, fragment output (target formats, blending). The two shader parts are compiled once per program
// (make_shader_libs, on the worker that built its SPIR-V); the cheap interface parts once per state (tables below); a
// draw's pipeline is those four linked without link-time optimization, which the driver promises to be fast
// (graphicsPipelineLibraryFastLinking): done right in the draw, so a new combination never waits or skips.
// Each dynamic state goes with the part it belongs to (DYN, the whole pipelines, has them all).
static const VkDynamicState DYN_VI[] = {VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE};
static const VkDynamicState DYN_PR[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS,
                                        VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE};
static const VkDynamicState DYN_FS[] = {
    VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
    VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP};
static const VkDynamicState DYN_FO[] = {VK_DYNAMIC_STATE_BLEND_CONSTANTS};
#define DYN_INFO(a) {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = sizeof a / sizeof a[0], .pDynamicStates = a}

static __thread VkResult t_lib_result;  // (the last create_lib_in's on this thread)
static __thread bool t_lib_hit;  // (the last library this thread made came from the game's pipeline cache)
// Link-time-optimized links (#103, #174, #26, #66). AMD's Windows driver gets a depth-only pipeline whose fragment shader
// discards (alpha-tested shadow casters: the sun shadow map's foliage, fences, Mario's dust) wrong when it is fast-linked
// from libraries: the discard is lost and every quad is written whole - the dust under Mario on sand cast dark squares,
// other alpha-tested casters blocky shadows (reproduced on a Radeon 780M, Adrenalin; NVIDIA and the handheld's driver fine).
// Found by linking halves of the 395 programs a Sand Kingdom run draws with link-time optimization: the dust's
// instanced shadow-map draw. So on AMD's Windows driver such pipelines are linked with link-time optimization (a real
// compile, of a small depth-only shader: the warm-up or the first draw); every library keeps what such a link needs.
// CTOAD_GPL_LTO=0: never, 1: every pipeline, 2: depth-only pipelines that discard - on any GPU.
static int gpl_lto(void) {
    static int mode = -1;
    if (mode < 0) {
        const char *e = getenv("CTOAD_GPL_LTO");
#ifdef _WIN32
        mode = e && *e ? atoi(e) : g_vk.props.vendorID == 0x1002 ? 2 : 0;
#else
        mode = e && *e ? atoi(e) : 0;
#endif
        if (mode) LOG("[vk] link-time-optimized links: %s\n", mode == 1 ? "every pipeline" : "depth-only pipelines whose fragment shader discards");
    }
    return mode;
}
// Whether SPIR-V can discard a fragment (OpKill, OpTerminateInvocation, OpDemoteToHelperInvocation)
static bool spirv_discards(const uint32_t *w, size_t n) {
    for (size_t i = 5; w && i < n;) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffff;
        if (!wc || i + wc > n) break;
        if (op == 252 || op == 4416 || op == 5380) return true;
        i += wc;
    }
    return false;
}
static VkPipeline create_lib_in(VkPipelineCache cache, VkGraphicsPipelineCreateInfo *pi, VkGraphicsPipelineLibraryFlagsEXT part) {
    const void *next = pi->pNext;
    VkPipelineCreateFlags flags = pi->flags;
    VkGraphicsPipelineLibraryCreateInfoEXT li = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
                                                 .pNext = (void *)pi->pNext, .flags = part};
    PCACHE_FEEDBACK(fb);
    fb_ci.pNext = li.pNext;
    li.pNext = &fb_ci;
    pi->pNext = &li;
    pi->flags |= VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
    if (gpl_lto()) pi->flags |= VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT;
    VkPipeline lib = VK_NULL_HANDLE;
    VkResult r = vkCreateGraphicsPipelines(g_vk.dev, cache, 1, pi, NULL, &lib);
    t_lib_result = r;
    pi->pNext = next;
    pi->flags = flags;
    if (r != VK_SUCCESS) {
        static int n;
        if (r != VK_PIPELINE_COMPILE_REQUIRED && n++ < 10) LOG("[vk] pipeline library (part %#x) failed: %d\n", part, r);
        return VK_NULL_HANDLE;
    }
    if (cache) pcache_note(&fb);
    {   // CTOAD_LOG_LIBCACHE=1: each library made - from the game's pipeline cache (hit) or compiled by the driver -,
        // its part, flags and time; the totals with the census
        static int lc = -1;
        if (lc < 0) lc = getenv("CTOAD_LOG_LIBCACHE") != NULL;
        bool valid = fb.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT;
        bool hit = valid && (fb.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT);
        extern _Atomic uint32_t g_lib_hits, g_lib_miss;
        extern _Atomic uint64_t g_lib_miss_us;
        t_lib_hit = hit;
        if (hit) atomic_fetch_add(&g_lib_hits, 1);
        else atomic_fetch_add(&g_lib_miss, 1), atomic_fetch_add(&g_lib_miss_us, fb.duration / 1000);
        if (lc)
            LOG("[libcache] %s part %#x flags %#x cache %s: %s, %.1f ms\n", hit ? "hit " : "miss", part, flags,
                cache ? "game" : "none", valid ? "" : "(no feedback)", fb.duration / 1e6);
    }
    return lib;
}
_Atomic uint32_t g_lib_hits, g_lib_miss;
_Atomic uint64_t g_lib_miss_us;
// (the setup's shader pass, pm_worker) a program compiled only for the driver's own disk cache: not into the game's
// pipeline cache, which the game loads whole at every start - see pc_worker
static __thread bool t_driver_cache_only;
// (draw_: a fill mode's library at its first draw, see FillRec) cached_only also takes the library's saved pipeline
// binary - a file read and the driver's creation from it, a few ms; no compile
static __thread bool t_cached_takes_binary;
// The huge shader (translate_program) is built without the game's pipeline cache, by the driver's own disk cache only:
// the compile of it - unoptimized, still 40-70 s on RTX 50-series cards - held that cache while it ran, and every other
// pipeline the game needed meanwhile waited on it, on the render thread: the picture stopped at a scene's first frames,
// one core busy, "no draw waiting for shaders" (a 2026-11-28 player's log, RTX 5070 Ti, game 1.0.0: 70 s, then 40 s at
// the next area - census "compiled 11 (70185 ms)"; kertel1991's #188, RTX 5080, never came back)
static VkPipelineCache huge_cache(const Prog *p) { return p && p->huge ? VK_NULL_HANDLE : g_vk.pcache; }
static VkPipeline create_lib(VkGraphicsPipelineCreateInfo *pi, VkGraphicsPipelineLibraryFlagsEXT part) {
    return create_lib_in(t_driver_cache_only ? VK_NULL_HANDLE : g_vk.pcache, pi, part);
}

// ---- pipeline binaries (g_vk.pbin, VK_KHR_pipeline_binary): a compiled shader library as data of our own,
// cache/pbin/<key>.bin, created from it later - in another run or another process - without a compile. The key: both
// shaders' SPIR-V (the layout comes from them), the stage, line / fill, unoptimized. The data holds the driver's
// global key: another driver version doesn't take it (then compiled again). Capturing and creating from data go
// without the pipeline cache (the extension's rule), and with the same create info (flags as flags2).
static PFN_vkCreatePipelineBinariesKHR pf_create_bins;
static PFN_vkDestroyPipelineBinaryKHR pf_destroy_bin;
static PFN_vkGetPipelineBinaryDataKHR pf_bin_data;
static PFN_vkReleaseCapturedPipelineDataKHR pf_release_captured;
static PFN_vkGetPipelineKeyKHR pf_pipeline_key;
static VkPipelineBinaryKeyKHR pbin_global = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};
#define PBIN_MAGIC 0x4e494250u  // "PBIN"
#define PBIN_VERSION 3u
#define PBIN_BLOB_MIN (1u << 20)

// Data many libraries share is saved once, as cache/pbin/blob-<hash>.bin, and kept in memory once read: NVIDIA puts
// the same 2 MB compression dictionary ("_NVDICT_") into every library's binaries (3.4 GB for 1,600 libraries).
static struct { uint64_t hash; void *data; size_t size; } blobs[64];
static int nblobs;
static pthread_mutex_t blob_lock = PTHREAD_MUTEX_INITIALIZER;

static const void *blob_get(uint64_t h, size_t size) {
    pthread_mutex_lock(&blob_lock);
    for (int i = 0; i < nblobs; i++)
        if (blobs[i].hash == h) {
            const void *d = blobs[i].size == size ? blobs[i].data : NULL;
            pthread_mutex_unlock(&blob_lock);
            return d;
        }
    char path[64];
    snprintf(path, sizeof path, "cache/pbin/blob-%016llx.bin", (unsigned long long)h);
    FILE *f = fopen(path, "rb");
    void *d = f && nblobs < 64 ? malloc(size) : NULL;
    if (d && fread(d, 1, size, f) == size) blobs[nblobs++] = (typeof(blobs[0])){h, d, size};
    else free(d), d = NULL;
    if (f) fclose(f);
    pthread_mutex_unlock(&blob_lock);
    return d;
}

static bool blob_put(uint64_t h, const void *data, size_t size) {
    pthread_mutex_lock(&blob_lock);
    bool ok = false;
    for (int i = 0; i < nblobs && !ok; i++) ok = blobs[i].hash == h;
    if (!ok) {
        char path[64], tmp[80];
        snprintf(path, sizeof path, "cache/pbin/blob-%016llx.bin", (unsigned long long)h);
        struct stat st;
        if (stat(path, &st) == 0 && (size_t)st.st_size == size) ok = true;  // (an earlier run's)
        else {
            snprintf(tmp, sizeof tmp, "%s.tmp", path);
            FILE *f = fopen(tmp, "wb");
            ok = f && fwrite(data, 1, size, f) == size;
            if (f) ok = fclose(f) == 0 && ok;
            if (ok) { remove(path); ok = rename(tmp, path) == 0; }
            if (!ok) remove(tmp);
        }
        void *d = ok && nblobs < 64 ? malloc(size) : NULL;
        if (d) { memcpy(d, data, size); blobs[nblobs++] = (typeof(blobs[0])){h, d, size}; }
    }
    pthread_mutex_unlock(&blob_lock);
    return ok;
}

static bool pbin_init(void) {
    static int ok = -1;
    if (ok >= 0) return ok;
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    if (ok < 0) {
        pf_create_bins = (PFN_vkCreatePipelineBinariesKHR)vkGetDeviceProcAddr(g_vk.dev, "vkCreatePipelineBinariesKHR");
        pf_destroy_bin = (PFN_vkDestroyPipelineBinaryKHR)vkGetDeviceProcAddr(g_vk.dev, "vkDestroyPipelineBinaryKHR");
        pf_bin_data = (PFN_vkGetPipelineBinaryDataKHR)vkGetDeviceProcAddr(g_vk.dev, "vkGetPipelineBinaryDataKHR");
        pf_release_captured = (PFN_vkReleaseCapturedPipelineDataKHR)vkGetDeviceProcAddr(g_vk.dev, "vkReleaseCapturedPipelineDataKHR");
        PFN_vkGetPipelineKeyKHR key = (PFN_vkGetPipelineKeyKHR)vkGetDeviceProcAddr(g_vk.dev, "vkGetPipelineKeyKHR");
        pf_pipeline_key = key;
        bool have = pf_create_bins && pf_destroy_bin && pf_bin_data && pf_release_captured && key &&
                    key(g_vk.dev, NULL, &pbin_global) == VK_SUCCESS && pbin_global.keySize <= VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR;
        if (have) {
            mkdir("cache", 0755), mkdir("cache/pbin", 0755);
            // (binaries by library content since 0.2.2: the files before that - by program - are no use, they go once)
            struct stat st;
            if (stat("cache/pbin/content-keys", &st) != 0) {
                DIR *d = opendir("cache/pbin");
                for (struct dirent *e; d && (e = readdir(d)) != NULL;) {
                    if (e->d_name[0] == '.' || !strncmp(e->d_name, "blob-", 5)) continue;  // (the shared dictionaries stay)
                    char path[600];
                    snprintf(path, sizeof path, "cache/pbin/%s", e->d_name);
                    remove(path);
                }
                if (d) closedir(d);
                FILE *f = fopen("cache/pbin/content-keys", "w");
                if (f) fclose(f);
            }
        }
        else LOG("[vk] pipeline binaries: the driver's functions are missing - off\n");
        ok = have;
    }
    pthread_mutex_unlock(&m);
    return ok;
}

// The driver's key of a library's create info (as create_lib_in makes it): saved with its binaries, compared when
// creating from them - a different key means the create info isn't the one they were made from.
static bool lib_key(VkGraphicsPipelineCreateInfo *pi, VkGraphicsPipelineLibraryFlagsEXT part, VkPipelineBinaryKeyKHR *out) {
    const void *next = pi->pNext;
    VkPipelineCreateFlags flags = pi->flags;
    VkGraphicsPipelineLibraryCreateInfoEXT li = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
                                                 .pNext = (void *)pi->pNext, .flags = part};
    pi->pNext = &li;
    pi->flags |= VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
    if (gpl_lto()) pi->flags |= VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT;  // (as create_lib_in makes it)
    VkPipelineCreateInfoKHR pc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_INFO_KHR, .pNext = pi};
    *out = (VkPipelineBinaryKeyKHR){.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};
    bool ok = pf_pipeline_key(g_vk.dev, &pc, out) == VK_SUCCESS && out->keySize <= VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR;
    pi->pNext = next;
    pi->flags = flags;
    return ok;
}

// (by the library's content - its shader, the layout, the state - not the program's: one file serves every program with
// that library, as shader_lib shares it in memory; the layout from the program's reflection)
static void pbin_key(const Prog *p, bool frag, int fill, uint64_t k[3]);
static void pbin_path(char *out, size_t n, const Prog *p, bool frag, int fill, const VkPipelineBinaryKeyKHR *driver_key) {
    uint64_t k[3];
    pbin_key(p, frag, fill, k);
    uint64_t hash = hash_words(0x9e3779b97f4a7c15ull ^ 2, k, sizeof k);
    if (driver_key) {
        hash = hash_words(hash, pbin_global.key, pbin_global.keySize);
        hash = hash_words(hash, driver_key->key, driver_key->keySize);
    }
    snprintf(out, n, "cache/pbin/%016llx.bin", (unsigned long long)hash);
}

// The library from its data (VK_NULL_HANDLE: none, or the driver refused it). pi: the create info as for a compile,
// its flags2 (f2) without the capture or fail bits.
static VkPipeline lib_from_binary(const Prog *p, VkGraphicsPipelineCreateInfo *pi, bool frag, int fill,
                                  VkGraphicsPipelineLibraryFlagsEXT part, bool *driver_miss) {
    VkPipelineBinaryKeyKHR now;
    if (!lib_key(pi, part, &now)) return VK_NULL_HANDLE;
    char path[64];
    pbin_path(path, sizeof path, p, frag, fill, &now);
    FILE *f = fopen(path, "rb");
    bool legacy = !f;
    if (legacy) {
        pbin_path(path, sizeof path, p, frag, fill, NULL);
        f = fopen(path, "rb");
    }
    if (!f) { atomic_fetch_add(&stat_bin_absent, 1); return VK_NULL_HANDLE; }
    uint32_t head[3], n = 0;  // magic, version, count
    VkPipelineBinaryKeyKHR gk = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};
    VkPipelineBinaryKeyKHR keys[8];
    VkPipelineBinaryDataKHR data[8] = {0};
    VkPipelineBinaryKHR bins[8] = {0};
    bool owned[8] = {0};  // (else a shared blob's)
    VkPipelineBinaryKeyKHR pk = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};  // (the create info's, when saved)
    bool ok = fread(head, 4, 3, f) == 3 && head[0] == PBIN_MAGIC && head[1] == PBIN_VERSION && (n = head[2]) && n <= 8 &&
              fread(&gk.keySize, 4, 1, f) == 1 && gk.keySize == pbin_global.keySize && gk.keySize <= VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR &&
              fread(gk.key, 1, gk.keySize, f) == gk.keySize && !memcmp(gk.key, pbin_global.key, gk.keySize) &&
              fread(&pk.keySize, 4, 1, f) == 1 && pk.keySize <= VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR &&
              fread(pk.key, 1, pk.keySize, f) == pk.keySize;
    bool same_key = ok && now.keySize == pk.keySize && !memcmp(now.key, pk.key, pk.keySize);
    VkResult rb = VK_SUCCESS;
    for (uint32_t i = 0; ok && same_key && i < n; i++) {  // each: key size, key, data size, 0 + data | 1 + its blob's hash
        uint64_t size = 0, bh = 0;
        uint8_t kind = 0;
        keys[i] = (VkPipelineBinaryKeyKHR){.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};
        ok = fread(&keys[i].keySize, 4, 1, f) == 1 && keys[i].keySize <= VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR &&
             fread(keys[i].key, 1, keys[i].keySize, f) == keys[i].keySize && fread(&size, 8, 1, f) == 1 && size &&
             size < (64u << 20) && fread(&kind, 1, 1, f) == 1;
        if (ok && kind == 1) ok = fread(&bh, 8, 1, f) == 1 && (data[i].pData = (void *)blob_get(bh, size));
        else if (ok) ok = kind == 0 && (owned[i] = (data[i].pData = malloc(size)) != NULL) && fread(data[i].pData, 1, size, f) == size;
        data[i].dataSize = size;
    }
    fclose(f);
    VkPipeline lib = VK_NULL_HANDLE;
    if (ok && same_key) {
        VkPipelineBinaryKeysAndDataKHR kd = {.binaryCount = n, .pPipelineBinaryKeys = keys, .pPipelineBinaryData = data};
        VkPipelineBinaryCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR, .pKeysAndDataInfo = &kd};
        VkPipelineBinaryHandlesInfoKHR hi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR, .pipelineBinaryCount = n,
                                             .pPipelineBinaries = bins};
        if ((rb = pf_create_bins(g_vk.dev, &ci, NULL, &hi)) == VK_SUCCESS) {
            VkPipelineBinaryInfoKHR bi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_INFO_KHR, .pNext = pi->pNext,
                                          .binaryCount = n, .pPipelineBinaries = bins};
            const void *next = pi->pNext;
            pi->pNext = &bi;
            lib = create_lib_in(VK_NULL_HANDLE, pi, part);
            pi->pNext = next;
        }
    }
    if (ok && !lib) {
        static int nlog;
        if (nlog++ < 12) {
            char a[72] = "", b[72] = "";
            for (uint32_t i = 0; i < pk.keySize && i < 32; i++) sprintf(a + 2 * i, "%02x", pk.key[i]);
            for (uint32_t i = 0; i < now.keySize && i < 32; i++) sprintf(b + 2 * i, "%02x", now.key[i]);
            LOG("[vk] pipeline binary %s: binaries %d, library %d, key when saved %s, now %s (%s)\n", path, rb,
                rb == VK_SUCCESS ? t_lib_result : 0, a, b, same_key ? "same" : "DIFFERENT");
        }
    }
    for (uint32_t i = 0; i < n && i < 8; i++) {
        if (bins[i]) pf_destroy_bin(g_vk.dev, bins[i], NULL);
        if (owned[i]) free(data[i].pData);
    }
    if (lib) atomic_fetch_add(&stat_bin_loads, 1);
    else {
        atomic_fetch_add(&stat_bin_refused, 1);
        static int nlog;
        if (nlog++ < 5) LOG("[vk] pipeline binary %s not taken (%s)\n", path,
                             !ok ? "unreadable / other driver" : !same_key ? "pipeline key changed" : "the driver refused it");
        *driver_miss = ok && same_key && rb == VK_SUCCESS && t_lib_result == VK_PIPELINE_COMPILE_REQUIRED;
        if (!legacy || same_key) remove(path);  // a different driver key may still use the legacy file
    }
    return lib;
}

// Saves a library compiled with the capture bit as cache/pbin/<key>.bin, then lets the driver drop the captured data.
static bool lib_save_binary(const Prog *p, VkPipeline lib, bool frag, int fill, const VkPipelineBinaryKeyKHR *pk) {
    VkPipelineBinaryCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR, .pipeline = lib};
    VkPipelineBinaryKHR bins[8] = {0};
    VkPipelineBinaryHandlesInfoKHR hi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR};
    bool ok = pf_create_bins(g_vk.dev, &ci, NULL, &hi) == VK_SUCCESS && hi.pipelineBinaryCount && hi.pipelineBinaryCount <= 8;
    uint32_t n = ok ? hi.pipelineBinaryCount : 0;
    if (ok) {
        hi.pPipelineBinaries = bins;
        ok = pf_create_bins(g_vk.dev, &ci, NULL, &hi) == VK_SUCCESS;
    }
    char path[64], tmp[80];
    pbin_path(path, sizeof path, p, frag, fill, pk);
    snprintf(tmp, sizeof tmp, "%s.%llx.tmp", path, (unsigned long long)(uintptr_t)lib);
    FILE *f = ok ? fopen(tmp, "wb") : NULL;
    if (f) {
        uint32_t head[3] = {PBIN_MAGIC, PBIN_VERSION, n};
        ok = fwrite(head, 4, 3, f) == 3 && fwrite(&pbin_global.keySize, 4, 1, f) == 1 &&
             fwrite(pbin_global.key, 1, pbin_global.keySize, f) == pbin_global.keySize &&
             fwrite(&pk->keySize, 4, 1, f) == 1 && fwrite(pk->key, 1, pk->keySize, f) == pk->keySize;
        for (uint32_t i = 0; ok && i < n; i++) {
            VkPipelineBinaryDataInfoKHR di = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_DATA_INFO_KHR, .pipelineBinary = bins[i]};
            VkPipelineBinaryKeyKHR k = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};
            size_t size = 0;
            void *buf = NULL;
            ok = pf_bin_data(g_vk.dev, &di, &k, &size, NULL) == VK_SUCCESS && size && (buf = malloc(size)) &&
                 pf_bin_data(g_vk.dev, &di, &k, &size, buf) == VK_SUCCESS;
            uint64_t s64 = size, bh = 0;
            uint8_t kind = 0;
            if (ok && size >= PBIN_BLOB_MIN) {  // (shared data: saved once; a blob already known is found by comparing)
                pthread_mutex_lock(&blob_lock);
                for (int b = 0; b < nblobs && !bh; b++)
                    if (blobs[b].size == size && !memcmp(blobs[b].data, buf, size)) bh = blobs[b].hash;
                pthread_mutex_unlock(&blob_lock);
                if (!bh) bh = hash_words(0x2545f4914f6cdd1dull, buf, size & ~(size_t)7) ^ size;
                kind = blob_put(bh, buf, size);
            }
            ok = ok && fwrite(&k.keySize, 4, 1, f) == 1 && fwrite(k.key, 1, k.keySize, f) == k.keySize &&
                 fwrite(&s64, 8, 1, f) == 1 && fwrite(&kind, 1, 1, f) == 1 &&
                 (kind ? fwrite(&bh, 8, 1, f) == 1 : fwrite(buf, 1, size, f) == size);
            free(buf);
        }
        ok = fclose(f) == 0 && ok;
        if (ok) ok = SDL_RenamePath(tmp, path);
        if (!ok) remove(tmp);
    }
    for (uint32_t i = 0; i < n; i++) if (bins[i]) pf_destroy_bin(g_vk.dev, bins[i], NULL);
    VkReleaseCapturedPipelineDataInfoKHR ri = {.sType = VK_STRUCTURE_TYPE_RELEASE_CAPTURED_PIPELINE_DATA_INFO_KHR, .pipeline = lib};
    pf_release_captured(g_vk.dev, &ri, NULL);
    if (ok) atomic_fetch_add(&stat_bin_saves, 1);
    else {
        static int nlog;
        if (nlog++ < 8) LOG("[vk] pipeline binary %s not saved (%u binaries)\n", path, n);
    }
    return ok;
}

// Libraries the driver's pipeline cache had (from runs before the pipeline binaries, or saved when a binary wasn't):
// taken from there in 20-60 ms (NVIDIA, 4K Cascade) every run, where a binary takes 1-3 ms - and a full-screen pass
// holds the picture meanwhile (the same few hitches at the same places every session). Each one taken from the cache
// is compiled once more in the background with the capture bit and saved as a binary (a low-priority worker; the
// driver's own shader cache makes that 3-8 ms each; at most 640 a run). CTOAD_PBIN_MIGRATE=0: off.
static VkPipeline shader_lib_make(Prog *p, bool frag, int fill, bool cached_only, bool capture_only);
static void pbin_key(const Prog *p, bool frag, int fill, uint64_t k[3]);
typedef struct { Prog *p; bool frag; int fill; } PbinMigrate;
static void pbin_migrate_job(void *arg) {
    PbinMigrate *m = arg;
    VkPipeline lib = shader_lib_make(m->p, m->frag, m->fill, false, true);
    if (lib) vkDestroyPipeline(g_vk.dev, lib, NULL);
    free(m);
}
static void pbin_migrate(Prog *p, bool frag, int fill) {
    static int on = -1;
    if (on < 0) on = !getenv("CTOAD_PBIN_MIGRATE") || atoi(getenv("CTOAD_PBIN_MIGRATE")) != 0;
    if (!on || g_vk.headless) return;
    uint64_t k[3];
    pbin_key(p, frag, fill, k);
    uint64_t h = hash_words(0x51ed270b27f3a6c1ull, k, sizeof k) | 1;
    static uint64_t seen[640];
    static int nseen;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    bool dup = false;
    for (int i = 0; i < nseen; i++) dup |= seen[i] == h;
    bool go = !dup && nseen < 640;
    if (go) seen[nseen++] = h;
    pthread_mutex_unlock(&lock);
    if (!go) return;
    PbinMigrate *m = malloc(sizeof *m);
    *m = (PbinMigrate){p, frag, fill};
    queue_job(pbin_migrate_job, m, 1);
}

// cached_only: only if the driver has it compiled already (otherwise VK_NULL_HANDLE right away)
bool g_pcache_had_data;  // (device.c) cache/vk_pipelines.bin had data at the start
static VkPipeline shader_lib_make(Prog *p, bool frag, int fill, bool cached_only, bool capture_only) {
    if (!prog_modules(p)) return VK_NULL_HANDLE;
    VkPipelineShaderStageCreateInfo stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                             .stage = frag ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT,
                                             .module = frag ? p->fs : p->vs, .pName = "main"};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};  // (view mask 0)
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = fill & 1 ? VK_POLYGON_MODE_FILL : VK_POLYGON_MODE_LINE,
                                                 .depthClampEnable = (fill & 2) && g_vk.features_depth_clamp, .lineWidth = 1};  // (see build_pipeline)
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineDynamicStateCreateInfo dpr = DYN_INFO(DYN_PR), dfs = DYN_INFO(DYN_FS);
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 1,
                                       .pStages = &stage, .layout = p->layout};
    // (input assembly: ignored by the spec in a pre-rasterization library, but NVIDIA's driver reads it there in some
    // cases - left NULL, a new player's first library compile crashed it reading NULL + 0x18, 2026-11-04)
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    if (frag) { pi.pDepthStencilState = &ds; pi.pDynamicState = &dfs; }
    else { pi.pViewportState = &vs; pi.pRasterizationState = &rs; pi.pDynamicState = &dpr; pi.pInputAssemblyState = &ia; }
    VkGraphicsPipelineLibraryFlagsEXT part = frag ? VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT
                                                  : VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;
    VkPipelineCreateFlags base = p->huge ? VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT : 0;
    pi.flags = base | (cached_only ? VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT : 0);
    uint64_t t0 = plat_now_ns();
    t_lib_cpu0 = thread_cpu_ns();
    // its saved data (pipeline binaries), with the flags as flags2: the capture bit has no 32-bit form
    bool pbin = g_vk.pbin && p->spv_key[0] && p->spv_key[1] && pbin_init();
    VkPipelineCreateFlags2CreateInfoKHR f2 = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR,
                                              .pNext = pi.pNext, .flags = base | VK_PIPELINE_CREATE_LIBRARY_BIT_KHR |
                                                       (gpl_lto() ? VK_PIPELINE_CREATE_2_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT : 0)};
    // (not on the render thread at a first draw - a file read and the driver's work, 1-50 ms: hundreds at a stage's start
    // stalled it; a worker does it while the draw waits a frame - except for a full-screen pass, whose wait holds the
    // whole picture)
    bool driver_miss = false;
    if (capture_only && !pbin) return VK_NULL_HANDLE;
    if (pbin && !capture_only && (!cached_only || g_draw_must_wait || t_cached_takes_binary)) {
        pi.pNext = &f2;
        VkPipeline lib = lib_from_binary(p, &pi, frag, fill, part, &driver_miss);
        pi.pNext = f2.pNext;
        if (lib) {
            shader_time_log(frag ? "binary library fs" : "binary library vs", p->code[1], t0);
            return lib;
        }
    }
    static int log_libs = -1;  // CTOAD_LOG_LIBS=1: each library compile as it starts (one that never ends shows)
    if (log_libs < 0) log_libs = getenv("CTOAD_LOG_LIBS") != NULL;
    if (log_libs && !cached_only && !capture_only) {
        uint64_t lay = 0;  // (the layout's content: sets, bindings, types - in any order)
        for (int i = 0; i < p->nbinds; i++)
            lay += (((uint64_t)p->binds[i].set << 40 | (uint64_t)p->binds[i].binding << 8 | (uint64_t)p->binds[i].type) + 1) * 0x9E3779B97F4A7C15ull;
        LOG("[lib] start %s vs=%llx fs=%llx spv=%016llx lay=%016llx (ram %llu MB)\n", frag ? "fs" : "vs", (unsigned long long)p->code[0],
            (unsigned long long)p->code[1], (unsigned long long)p->spv_key[frag ? 1 : 0], (unsigned long long)lay,
            (unsigned long long)(plat_private_bytes() >> 20));
    }
    VkPipeline lib = VK_NULL_HANDLE;
    if (driver_miss && !cached_only) {
        // This driver returned COMPILE_REQUIRED for a matching binary. Persist its fallback in VkPipelineCache
        // so the next launch can use the cache lookup instead of recapturing a binary the driver will refuse again.
        lib = create_lib(&pi, part);
    } else if (pbin && !cached_only) {
        // in the pipeline cache from runs before the binaries: taken from there (not saved); otherwise compiled with
        // the capture bit (without the pipeline cache) and saved
        // (only with a pipeline cache from an earlier run: a new player's first compiles crashed NVIDIA's driver in that
        // lookup - an empty cache, FAIL_ON_PIPELINE_COMPILE_REQUIRED, 2026-11-04, depending on how the code was laid out)
        if (g_pcache_had_data && !g_vk.headless && !capture_only) {
            pi.flags = base | VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
            lib = create_lib(&pi, part);
            pi.flags = base;
            if (lib) pbin_migrate(p, frag, fill);  // (saved as a binary in the background, for the next runs)
        }
        if (!lib) {
            VkPipelineBinaryKeyKHR pk;  // (as the create info will be for its creation from the binaries: no capture bit)
            pi.pNext = &f2;
            bool keyed = lib_key(&pi, part, &pk);
            f2.flags |= VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR;
            lib = create_lib_in(VK_NULL_HANDLE, &pi, part);
            pi.pNext = f2.pNext;
            if (lib && keyed) {
                if (!lib_save_binary(p, lib, frag, fill, &pk) && !capture_only) {
                    // (not saved: into the pipeline cache as well, so the next run isn't a compile again)
                    VkPipeline again = create_lib(&pi, part);
                    if (again) vkDestroyPipeline(g_vk.dev, again, NULL);
                }
            } else if (lib) {
                VkReleaseCapturedPipelineDataInfoKHR ri = {.sType = VK_STRUCTURE_TYPE_RELEASE_CAPTURED_PIPELINE_DATA_INFO_KHR, .pipeline = lib};
                pf_release_captured(g_vk.dev, &ri, NULL);
            }
        }
    } else lib = create_lib(&pi, part);
    if (log_libs && !cached_only && !capture_only)
        LOG("[lib] done %s vs=%llx fs=%llx %.1f ms (ram %llu MB)\n", frag ? "fs" : "vs", (unsigned long long)p->code[0],
            (unsigned long long)p->code[1], (plat_now_ns() - t0) / 1e6, (unsigned long long)(plat_private_bytes() >> 20));
    if (capture_only) {
        static _Atomic int nmig;
        if (log_libs || atomic_fetch_add(&nmig, 1) < 3)
            LOG("[vk] library %s vs=%llx fs=%llx saved as a pipeline binary in the background (%.1f ms)\n", frag ? "fs" : "vs",
                (unsigned long long)p->code[0], (unsigned long long)p->code[1], (plat_now_ns() - t0) / 1e6);
        return lib;
    }
    shader_time_log(cached_only ? (frag ? "cached library fs" : "cached library vs") : frag ? "library fs" : "library vs",
                    p->code[1], t0);
    // (a library the driver found in the game's pipeline cache counts as "from cache", as a cached_only one: they were all
    // "compiled" before - 1,456 in a new player's opening that were cache hits, 2026-11-24)
    {   // CTOAD_TEST_LIB_DELAY_MS=<ms> (tests): each library the driver compiles takes this much longer - an RTX 50-series
        // driver's ~3 s on a fast PC (#210)
        static double delay = -1;
        if (delay < 0) delay = getenv("CTOAD_TEST_LIB_DELAY_MS") ? atof(getenv("CTOAD_TEST_LIB_DELAY_MS")) : 0;
        if (delay > 0 && lib && !capture_only && !cached_only && !t_lib_hit && !g_vk.headless) SDL_DelayNS((uint64_t)(delay * 1e6));
    }
    if (!capture_only) build_census(p, cached_only || (lib && t_lib_hit) ? 2 : 1, t0);
    return lib;
}

// Libraries by content: one shader (its SPIR-V) with an identically defined layout and the same state (fill, huge) in
// several programs - material variants sharing a vertex shader, a fragment shader drawn with several vertex shaders -
// was compiled once per program: a quarter of a first session's compiles (Cap Kingdom, 100 s: 1924 compiles, 1461
// distinct). A library made once now serves every program with that content (libraries are never destroyed; layouts
// with the same sets, bindings and types are compatible). CTOAD_SHARED_LIBS=0: one per program, as before.
#define SLBITS 14
static struct { uint64_t k[3]; VkPipeline lib; bool busy; } slib_tab[1 << SLBITS];
static uint32_t slib_n;
static pthread_mutex_t slib_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t slib_cv = PTHREAD_COND_INITIALIZER;
static _Atomic uint32_t stat_lib_shared;
uint32_t vk_libs_shared_take(void) { return atomic_exchange(&stat_lib_shared, 0); }  // (the stats line)
// The layout part of the key. For sharing in memory (slib_key): every binding's set, number and type in order. The old
// one - a sum - is linear in the binding numbers: a vertex shader's uniform buffers 6 and 15 summed as 7 and 14 do, so
// two programs whose layouts differed shared a library, and a pipeline linked libraries made with differently defined
// layouts - invalid (the validation layer: "differently defined VkPipelineLayout at pSetLayouts[0]", 5 in a minute of
// Cap Kingdom; 0 with this key). The preparation makes every program's own libraries, so the ones no longer shared are
// in the pipeline cache already. The saved binaries keep their names from the sum (pbin_key): their files stay found.
// CTOAD_OLD_SLIB_KEY=1: the sum for sharing too, as before.
static void slib_key_as(const Prog *p, bool frag, int fill, uint64_t k[3], bool sum);
static void slib_key(const Prog *p, bool frag, int fill, uint64_t k[3]) {
    static int old = -1;
    if (old < 0) old = getenv("CTOAD_OLD_SLIB_KEY") && atoi(getenv("CTOAD_OLD_SLIB_KEY"));
    slib_key_as(p, frag, fill, k, old);
}
static void pbin_key(const Prog *p, bool frag, int fill, uint64_t k[3]) { slib_key_as(p, frag, fill, k, true); }
static void slib_key_as(const Prog *p, bool frag, int fill, uint64_t k[3], bool old) {
    uint64_t lay = old ? 0 : 0xcbf29ce484222325ull;
    for (int i = 0; i < p->nbinds; i++) {
        uint64_t e = (uint64_t)p->binds[i].set << 40 | (uint64_t)p->binds[i].binding << 8 | (uint64_t)p->binds[i].type;
        lay = old ? lay + (e + 1) * 0x9E3779B97F4A7C15ull : (lay ^ e) * 0x100000001b3ull;
    }
    k[0] = p->spv_key[frag ? 1 : 0];
    k[1] = lay ^ (uint64_t)p->nbinds << 56;
    k[2] = (uint64_t)frag | (uint64_t)(fill & 1) << 1 | (uint64_t)p->huge << 2 | (uint64_t)(fill >> 1) << 3;  // (bit 3: depth clamp)
}
static int slib_find(const uint64_t k[3], bool add) {  // (slib_lock) the entry's index, -1: none (or no room)
    uint32_t h = (uint32_t)(((k[0] ^ k[1] * 0x9E3779B97F4A7C15ull ^ k[2] * 0xff51afd7ed558ccdull) * 0x9E3779B97F4A7C15ull) >> (64 - SLBITS));
    for (int i = 0; i < 64; i++, h = (h + 1) & ((1 << SLBITS) - 1)) {
        if (!slib_tab[h].lib && !slib_tab[h].busy && !slib_tab[h].k[0]) {
            if (!add || slib_n >= (3u << SLBITS) / 4) return -1;
            memcpy(slib_tab[h].k, k, sizeof slib_tab[h].k);
            slib_n++;
            return (int)h;
        }
        if (!memcmp(slib_tab[h].k, k, sizeof slib_tab[h].k)) return (int)h;
    }
    return -1;
}
// The library with that content when one was made - or, while another thread makes it, once it has (cached_only: not
// waited for); else VK_NULL_HANDLE and *mine: this thread makes it (slib_done)
static VkPipeline slib_claim(const uint64_t k[3], bool cached_only, bool *mine) {
    *mine = false;
    pthread_mutex_lock(&slib_lock);
    int e = slib_find(k, true);
    VkPipeline r = VK_NULL_HANDLE;
    if (e >= 0) {
        while (slib_tab[e].busy && !slib_tab[e].lib && !cached_only) pthread_cond_wait(&slib_cv, &slib_lock);
        r = slib_tab[e].lib;
        if (!r && !slib_tab[e].busy) slib_tab[e].busy = true, *mine = true;
    }
    pthread_mutex_unlock(&slib_lock);
    return r;
}
static void slib_done(const uint64_t k[3], VkPipeline lib) {
    pthread_mutex_lock(&slib_lock);
    int e = slib_find(k, false);
    if (e >= 0) slib_tab[e].lib = lib, slib_tab[e].busy = false;  // (none made: the next one tries)
    pthread_cond_broadcast(&slib_cv);
    pthread_mutex_unlock(&slib_lock);
}
static VkPipeline shader_lib(Prog *p, bool frag, int fill, bool cached_only) {
    static int on = -1;
    if (on < 0) on = !getenv("CTOAD_SHARED_LIBS") || atoi(getenv("CTOAD_SHARED_LIBS")) != 0;
    uint64_t k[3];
    bool mine = false;
    if (on && !g_vk.headless && p->spv_key[frag ? 1 : 0]) {  // (the preparation's process destroys what it made)
        slib_key(p, frag, fill, k);
        VkPipeline s = slib_claim(k, cached_only, &mine);
        if (s) { atomic_fetch_add(&stat_lib_shared, 1); return s; }
    }
    VkPipeline lib = shader_lib_make(p, frag, fill, cached_only, false);
    if (mine) slib_done(k, lib);
    return lib;
}

// The two it lacks (a library made once is kept: destroying it gives NVIDIA's memory back only in part, see
// compile_program). Not cached_only: no libraries = whole pipelines from its modules (no_gpl).
static void make_shader_libs(Prog *p, bool cached_only) {
    // (the huge shader: not through the game's pipeline cache - see huge_cache below)
    bool was = t_driver_cache_only;
    if (p->huge) t_driver_cache_only = true;
    if (!p->lib_pr[1]) p->lib_pr[1] = shader_lib(p, false, true, cached_only);
    if (!p->lib_fs) p->lib_fs = shader_lib(p, true, true, cached_only);
    if (!cached_only) p->no_gpl = !p->lib_pr[1] || !p->lib_fs;
    t_driver_cache_only = was;
}

// ---- shader preparation: translate the game archives and prepare their pipeline libraries before a fresh install boots.
typedef struct { uint64_t spv[2]; } PrepItem;
// huge: bit 0 the huge shader, bit 1 for the driver's own disk cache only, bits 4-7 fill modes, bit 8 only those (pc_fills)
typedef struct { PrepItem program; uint32_t local[3], huge; } FullPrepItem;
#define PREP_FILLS_SHIFT 4
#define PREP_FILLS_ONLY 0x100u
#define PRECOMPILE_LIST "cache/precompile-v3.list"  // (v3: device.c PREPARED_MARK)
#define PRECOMPILE_NEXT "cache/precompile-v3.next"

// The preparation's process: CaptainToadRecomp --prepare-shaders <list> (runtime/main.c). The game's GPU and device
// (device.c vk_headless_init), each listed program's SPIR-V from the disk cache, its libraries compiled and saved as
// pipeline binaries (shader_lib), then gone (with what the driver kept).
static FullPrepItem *pm_items;
#define PREPARED_COMPUTE "cache/prepared-compute.bin"
static int pm_n, pm_base;           // (pm_base: where this round started - the precompile goes in rounds)
// A round of one program alone (the second number in PRECOMPILE_NEXT): the program a round ended on before any other
// was done (pm_out_of_memory) is tried again by itself, one worker, before it is left for the game (Legion Go 2,
// 2026-12-14: 207 of 292 rounds ended so, ~24 of the setup's 33 minutes)
static int pm_solo;
static _Atomic int pm_next, pm_done, pm_exited, pm_compute_built, pm_failed;
static long long pm_mem_limit;      // (the precompile: a round ends once the process holds this much - NVIDIA keeps memory
                                    // for every library compiled and destroyed unlinked; the next round's process starts clean)

static VkPipeline create_compute_pipeline(VkShaderModule module, VkPipelineLayout layout, const uint32_t local[3]);

static bool compute_local_supported(const uint32_t local[3]) {
    for (int i = 0; i < 3; i++)
        if (!local[i] || local[i] > g_vk.props.limits.maxComputeWorkGroupSize[i]) return false;
    return (uint64_t)local[0] * local[1] * local[2] <= g_vk.props.limits.maxComputeWorkGroupInvocations;
}

static bool compute_split_x(const uint32_t local[3]) {
    return local[0] == 1536 && local[1] == 1 && local[2] == 1;
}

static bool compute_bindings_supported(const Prog *p) {
    if (g_vk.storage_write_without_format) return true;
    for (int i = 0; i < p->nbinds; i++)
        if (p->binds[i].type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) return false;
    return true;
}

static bool pm_build_compute(Prog *p, const uint32_t *spv, size_t size, const uint32_t local[3]) {
    if (!compute_local_supported(local)) return false;
    p->nbinds = vk_reflect(spv, size, p->binds, MAX_BIND);
    if (!compute_bindings_supported(p)) return false;
    VkShaderModule module = vk_module(spv, size);
    if (!module) return false;
    p->layout = make_layout(p, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0);
    VkPipeline pipeline = create_compute_pipeline(module, p->layout, local);
    if (pipeline) vkDestroyPipeline(g_vk.dev, pipeline, NULL);
    vkDestroyShaderModule(g_vk.dev, module, NULL);
    vkDestroyPipelineLayout(g_vk.dev, p->layout, NULL);
    vkDestroyDescriptorSetLayout(g_vk.dev, p->set_layout[0], NULL);
    return pipeline != VK_NULL_HANDLE;
}

static _Atomic int pm_driver_only;
// The program each worker is on (-1: none) - where the next round starts when this one is ended for the system's
// memory (pm_out_of_memory)
static _Atomic int pm_cur[NT_MAX];
static void *pm_worker(void *arg) {
    int slot = (int)(intptr_t)arg;
    for (bool first = true;; first = false) {  // (each worker takes one at least: every round gets somewhere)
        if (!first && pm_mem_limit && (long long)plat_private_bytes() > pm_mem_limit) break;
        int i = atomic_fetch_add(&pm_next, 1);
        if (i >= pm_n || (pm_solo && i > pm_base)) break;
        atomic_store(&pm_cur[slot], i);
        Prog *p = calloc(1, sizeof *p);
        const FullPrepItem *item = &pm_items[i];
        p->spv_key[0] = item->program.spv[0];
        p->spv_key[1] = item->program.spv[1];
        p->huge = (item->huge & 1) != 0;
        size_t nv = 0, nf = 0;
        uint32_t *sv = vk_spirv_by_key(p->spv_key[0], &nv);
        uint32_t *sf = sv && p->spv_key[1] ? vk_spirv_by_key(p->spv_key[1], &nf) : NULL;
        bool ok = false;
        // The huge shader (see translate_program) is left to the game: there it is compiled unoptimized when first
        // drawn, in the background, its draws skipped meanwhile. Here it was the setup's last program, and a weak
        // driver worked on it for so long that the setup looked stuck at its last one (issue #31: 31569 of 31570 on
        // an Intel N150). CTOAD_PREP_HUGE=1: built here too.
        static int prep_huge = -1;
        if (prep_huge < 0) prep_huge = getenv("CTOAD_PREP_HUGE") && atoi(getenv("CTOAD_PREP_HUGE"));
        if (p->huge && !prep_huge && !item->local[0]) {
            static _Atomic int said;
            if (!atomic_exchange(&said, 1)) LOG("[prep] the huge shader is left for the game to build when it draws it\n");
            ok = true;
        } else if (item->local[0]) {
            ok = sv && pm_build_compute(p, sv, nv, item->local);
            if (ok) atomic_fetch_add(&pm_compute_built, 1);
        } else if (sf && g_vk.gpl) {
            p->nbinds = vk_reflect(sv, nv, p->binds, MAX_BIND);
            p->nbinds += vk_reflect(sf, nf, p->binds + p->nbinds, MAX_BIND - p->nbinds);
            // A cache file can outlive the driver or have a different pipeline key.
            // Restore each library during explicit preparation, so unusable files get rebuilt here.
            p->vs = vk_module(sv, nv);
            p->fs = vk_module(sf, nf);
            if (p->vs && p->fs) {
                p->layout = make_layout(p, 2, VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT);
                t_driver_cache_only = (item->huge & 2) != 0;
                VkPipeline libs[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
                if (item->huge & PREP_FILLS_ONLY) {
                    // (pc_fills: the program's pre-rasterization library in its other fill modes - a shadow map's depth
                    // clamp; its usual libraries come from its own entry)
                    ok = true;
                    for (int f = 0; f < 4; f++) {
                        if (!(item->huge >> PREP_FILLS_SHIFT & (1u << f)) || f == 1) continue;
                        VkPipeline lib = shader_lib(p, false, f, false);
                        ok = ok && lib;
                        if (lib) vkDestroyPipeline(g_vk.dev, lib, NULL);
                    }
                } else {
                    libs[0] = shader_lib(p, false, true, false), libs[1] = shader_lib(p, true, true, false);
                    ok = libs[0] && libs[1];
                }
                t_driver_cache_only = false;
                if (item->huge & 2) atomic_fetch_add(&pm_driver_only, 1);
                for (int k = 0; k < 2; k++) if (libs[k]) vkDestroyPipeline(g_vk.dev, libs[k], NULL);
                vkDestroyPipelineLayout(g_vk.dev, p->layout, NULL);
                for (int k = 0; k < 2; k++) vkDestroyDescriptorSetLayout(g_vk.dev, p->set_layout[k], NULL);
            }
            if (p->vs) vkDestroyShaderModule(g_vk.dev, p->vs, NULL);
            if (p->fs) vkDestroyShaderModule(g_vk.dev, p->fs, NULL);
        }
        if (!ok) atomic_fetch_add(&pm_failed, 1);
        free(sv);
        free(sf);
        free(p);
        atomic_fetch_add(&pm_done, 1);
        atomic_store(&pm_cur[slot], -1);
    }
    atomic_fetch_add(&pm_exited, 1);
    return NULL;
}

// The system running out of memory during a round of the precompile. The round's own limit (pm_mem_limit) is only
// looked at between programs, and a driver can take far more than that while it compiles: a Legion Go 2 (Radeon
// 780M, Mesa with Vulkan 1.4.363, 2026-12-13) went to 7.7 GB in 19 s with 15 workers, none of their programs done -
// the kernel killed the round, and the setup with it (SIGBUS: its AppImage could no longer be read), closing the
// window with nothing in the log. Now the round ends itself first, while the system still has pm_mem_floor: the
// next round starts at the lowest program in progress; a round that ends on its own first program leaves that one
// for the game to build when it draws it, so every round gets past where the last one ended.
static uint64_t pm_mem_floor;
static void pm_out_of_memory(int workers) {
    int low = pm_n;
    for (int s = 0; s < workers; s++) {
        int c = atomic_load(&pm_cur[s]);
        if (c >= 0 && c < low) low = c;
    }
    if (low == pm_n) low = atomic_load(&pm_next) < pm_n ? atomic_load(&pm_next) : pm_n;
    bool skip = low == pm_base && low < pm_n;
    // (on its first program: that one alone next, one worker; alone and still out of memory: left for the game)
    bool solo = skip && !pm_solo;
    int next = skip && !solo ? low + 1 : low;
    {   // (what was being compiled: each worker's program - the log of a test, 2026-12-14)
        char at[NT_MAX * 8] = "", *o = at;
        for (int s = 0; s < workers && o < at + sizeof at - 8; s++) {
            int c = atomic_load(&pm_cur[s]);
            if (c >= 0) o += snprintf(o, (size_t)(at + sizeof at - o), " %d", c);
        }
        LOG("[prep] the system is low on memory (%llu MB left, this process %llu MB, %d done this round): round ended at program %d of %d%s; in progress:%s\n",
            (unsigned long long)(plat_available_ram() >> 20), (unsigned long long)(plat_resident_bytes() >> 20),
            atomic_load(&pm_done), low, pm_n,
            solo ? " - that one alone next" : skip ? " - that one left for the game to build when it draws it" : "", at);
    }
    FILE *f = fopen(PRECOMPILE_NEXT, "w");
    if (f) { fprintf(f, "%d %d\n", next, solo ? 1 : 0); fclose(f); }
    fflush(stderr);
    fflush(stdout);
    _Exit(2);  // (the workers are in the driver: no clean way out - the next round's process starts clean)
}

// The game's RomFS contains NintendoWare BNSH and agl BAHS programs, some inside Yaz0/SARC containers.
typedef struct { const uint8_t *code; uint32_t size, smem, csize; } PcStage;  // (smem: a compute shader's shared memory, bytes;
// csize: its compiler constants, right after the code: translate.c brx_table)

// A compute shader's shared memory at its own size. The translator declares the most a Maxwell kernel gets (48 KB,
// maxwell/translate.c SMEM_WORDS) - over the 32 KB of AMD and Adreno GPUs (a validation layer error at every start).
// The size the shader asks for is in its control section (@0x754, bytes: 384 to 2312 in the game's three that use
// shared memory, 0 in the rest). Fitted here, in the translated text (both numbers the same width), not in the
// translator: a translator change re-prepares every player's shaders. A power of two, for the translator's index
// masks; with no size known, 48 KB as before, or the GPU's most when that is less. CTOAD_SMEM_FIT=0: 48 KB always.
static void compute_smem_fit(char *glsl, uint32_t bytes) {
    static const char decl[] = "shared uint smem[12288];";
    char *d = glsl ? strstr(glsl, decl) : NULL;
    if (!d) return;
    static int on = -1;
    if (on < 0) on = !getenv("CTOAD_SMEM_FIT") || atoi(getenv("CTOAD_SMEM_FIT")) != 0;
    uint32_t most = g_vk.props.limits.maxComputeSharedMemorySize / 4, words = 1;
    if (!most) most = 12288;  // (no device yet: its limit unknown)
    uint32_t need = bytes && bytes <= 12288 * 4 ? (bytes + 3) / 4 : 12288;
    if (getenv("CTOAD_LOG_COMPUTE")) LOG("[compute] shared memory: %u bytes asked, GPU most %u words%s\n", bytes, most, on ? "" : " (off)");
    if (!on || (need == 12288 && most >= 12288)) return;
    while (words < need) words <<= 1;
    while (words > 1 && words > most) words >>= 1;
    char num[8];
    snprintf(num, sizeof num, "%5u", words);
    memcpy(d + 17, num, 5);  // (the 5 digits of 12288)
    snprintf(num, sizeof num, "%5u", words - 1);
    for (char *m = glsl; (m = strstr(m, "& 12287u")) != NULL; m += 8) memcpy(m + 2, num, 5);  // (smem index masks)
}
typedef struct { PcStage stages[2]; uint32_t local[3]; bool known; uint16_t file; } PcProg;  // (known: compiled for the GPU, pc_add; file: pc_files)
static const char *pc_files[4096];  // (the game's files the programs came from: CTOAD_PREP_LIST_VARIANTS logs them)
static int pc_nfiles;

enum { PC_SEEN_SIZE = 1 << 18, PC_ASSET_LIMIT = 512u << 20 };
static PcProg *pc_progs;
static uint64_t pc_seen[PC_SEEN_SIZE];
static int pc_n, pc_cap, pc_bnsh, pc_bahs, pc_compute;
static _Atomic int pc_next, pc_done, pc_items_n, pc_compute_translated;
static FullPrepItem *pc_items;
static int pc_items_cap;
static long pc_huge_limit;
// (variants_load: the settings' versions of programs, made here too - see there)
static VariantRec *pc_vars;
static int pc_nvars;
static _Atomic int pc_vars_made;
// (fills_load: programs drawn in other fill modes - shadow maps' depth clamp - their libraries in those made too:
// FullPrepItem.huge bits 4-7 = the fill modes, bit 8 = only those, see pm_worker)
static FillRec *pc_fills_list;
static int pc_nfills;
static _Atomic int pc_fills_made;
// A program of the archives translated with its compiler constants (translate.c brx_table)
static ShaderInfo *pc_translate(const PcStage *st, int stage, const ShaderKey *key) {
    maxwell_consts(st->code + st->size, st->csize);
    ShaderInfo *si = maxwell_translate(st->code, st->size, stage, key);
    maxwell_consts(NULL, 0);
    return si;
}
static void pc_fills(const PcProg *pp) {
    const PcStage *st = pp->stages;
    uint64_t vh = variant_code_hash(st[0].code, st[0].size, STAGE_VERTEX), fh = 0;
    for (int i = 0; i < pc_nfills; i++) {
        const FillRec *r = &pc_fills_list[i];
        if (r->prog.vh != vh || !r->fills) continue;
        if (!fh) fh = variant_code_hash(st[1].code, st[1].size, STAGE_FRAGMENT);
        if (r->prog.fh != fh) continue;
        ShaderKey vk = r->prog.vkey, fk = r->prog.fkey;
        ShaderInfo *vi = pc_translate(&st[0], STAGE_VERTEX, &vk), *fi = NULL;
        if (vi && vi->msl) {
            fk.vs_out_mask = vi->out_mask;
            fi = pc_translate(&st[1], STAGE_FRAGMENT, &fk);
        }
        if (vi && vi->msl && fi && fi->msl) {
            bool huge = pc_huge_limit > 0 &&
                        (strlen(vi->msl) > (size_t)pc_huge_limit || strlen(fi->msl) > (size_t)pc_huge_limit);
            size_t nv = 0, nf = 0;
            uint32_t *sv = huge ? NULL : vk_glsl_to_spirv(vi->msl, STAGE_VERTEX, "vs", &nv);  // (the huge one: the game's)
            uint64_t kv = vk_spirv_last_key;
            uint32_t *sf = sv ? vk_glsl_to_spirv(fi->msl, STAGE_FRAGMENT, "fs", &nf) : NULL;
            uint64_t kf = vk_spirv_last_key;
            if (sv && sf) {
                int slot = atomic_fetch_add(&pc_items_n, 1);
                // (into the game's pipeline cache as its usual library is: a few dozen, small)
                if (slot < pc_items_cap)
                    pc_items[slot] = (FullPrepItem){.program = {{kv, kf}}, .huge = (r->fills << PREP_FILLS_SHIFT) | PREP_FILLS_ONLY};
                else atomic_fetch_sub(&pc_items_n, 1);
                tcache_put_setup(&r->prog.vkey, &r->prog.fkey, st[0].code, st[0].size, st[1].code, st[1].size, vi, fi, kv, kf,
                                 sv, nv, sf, nf, false);
                atomic_fetch_add(&pc_fills_made, 1);
            }
            free(sv);
            free(sf);
        }
        if (vi) maxwell_free(vi);
        if (fi) maxwell_free(fi);
    }
}
static void pc_variants(const PcProg *pp) {
    const PcStage *st = pp->stages;
    uint64_t vh = variant_code_hash(st[0].code, st[0].size, STAGE_VERTEX), fh = 0;
    for (int i = 0; i < pc_nvars; i++) {
        const VariantRec *r = &pc_vars[i];
        if (r->vh != vh) continue;
        if (!fh) fh = variant_code_hash(st[1].code, st[1].size, STAGE_FRAGMENT);
        if (r->fh != fh) continue;
        ShaderKey vk = r->vkey, fk = r->fkey;
        ShaderInfo *vi = pc_translate(&st[0], STAGE_VERTEX, &vk), *fi = NULL;
        if (vi && vi->msl) {
            fk.vs_out_mask = vi->out_mask;
            fi = pc_translate(&st[1], STAGE_FRAGMENT, &fk);
        }
        if (vi && vi->msl && fi && fi->msl) {
            bool huge = pc_huge_limit > 0 &&
                        (strlen(vi->msl) > (size_t)pc_huge_limit || strlen(fi->msl) > (size_t)pc_huge_limit);
            size_t nv = 0, nf = 0;
            uint32_t *sv = vk_glsl_to_spirv(vi->msl, STAGE_VERTEX, "vs", &nv);
            uint64_t kv = vk_spirv_last_key;
            uint32_t *sf = sv ? vk_glsl_to_spirv(fi->msl, STAGE_FRAGMENT, "fs", &nf) : NULL;
            uint64_t kf = vk_spirv_last_key;
            if (sv && sf) {
                int slot = atomic_fetch_add(&pc_items_n, 1);
                // (for the driver's own disk cache only, flag 2: not into the game's pipeline cache, read whole into
                // memory at every start - a player's settings use few of them)
                if (slot < pc_items_cap) pc_items[slot] = (FullPrepItem){.program = {{kv, kf}}, .huge = huge | 2u};
                else atomic_fetch_sub(&pc_items_n, 1);
                tcache_put_setup(&r->vkey, &r->fkey, st[0].code, st[0].size, st[1].code, st[1].size, vi, fi, kv, kf, sv, nv,
                                 sf, nf, huge);
                atomic_fetch_add(&pc_vars_made, 1);
            }
            free(sv);
            free(sf);
        }
        if (vi) maxwell_free(vi);
        if (fi) maxwell_free(fi);
    }
}
// CTOAD_PREP_LIST_VARIANTS=1 (a developer's run, to make a list of variants for a release): every program of the game whose
// fragment shader has a shadow-map texture gets its Shadow edges Soft record (cache/shader-variants.bin) - the game asks
// for exactly those (exec.c draw_) - and the files of the programs the list has are logged, for the variants that depend
// on how a program is drawn (HUD quality, bloom).
static void pc_list_variants(const PcProg *pp, const ShaderKey *vkey, const ShaderKey *fkey, const ShaderInfo *fi) {
    static int on = -1;
    if (on < 0) on = getenv("CTOAD_PREP_LIST_VARIANTS") && atoi(getenv("CTOAD_PREP_LIST_VARIANTS"));
    if (!on) return;
    const PcStage *st = pp->stages;
    VariantRec r;
    memset(&r, 0, sizeof r);
    r.vh = variant_code_hash(st[0].code, st[0].size, STAGE_VERTEX);
    r.fh = variant_code_hash(st[1].code, st[1].size, STAGE_FRAGMENT);
    const char *file = pp->file < pc_nfiles ? pc_files[pp->file] : "?";
    for (int i = 0; i < pc_nvars; i++)
        if (pc_vars[i].vh == r.vh && pc_vars[i].fh == r.fh)
            LOG("[variants] listed: %s%s%s%s in %s\n", pc_vars[i].fkey.hud_filter ? "hud " : "", pc_vars[i].fkey.glow_chain ? "chain " : "",
                pc_vars[i].fkey.glow_comp ? "comp " : "", pc_vars[i].fkey.soft_shadow ? "soft " : "", file);
    bool shadow = false;
    for (int i = 0; i < fi->ntex && !shadow; i++) shadow = fi->tex[i].shadow;
    if (!shadow) return;
    r.vkey = *vkey, r.fkey = *fkey;
    r.fkey.vs_out_mask = 0;
    r.fkey.soft_shadow = 1;
    variant_append(&r);
    LOG("[variants] shadow-map program in %s\n", file);
}

// Which programs the GPU compile takes (as Odyssey Recomp 0.2.6 / 0.2.7 does, github.com/rwwo8/OdysseyRecomp, MIT): every
// program is translated and its SPIR-V kept, but the driver compiles - a binary each, minutes on slower PCs, and most
// of the cache - only the programs drawn before (this player's own list, and a release's if it has one:
// drawn_has), the compute programs, and the whole effects archive (EffectPtcl / EffectDataBase: a first box smashed
// or enemy hit could freeze where no tour drew that effect). The rest compile if the game ever draws them.
// Captain Toad (owner 2026-12-07): every program of the game's archives, drawn or not - the owner plays only some
// levels, so no list from play covers the game (7,295 graphics programs, against Odyssey's 32,773).
// CTOAD_PRECOMPILE_ALL=0: the lists only, as Odyssey's.
static bool pc_file_all;     // (the file being scanned is the effects archive)
static int pc_all = -1, pc_known_n;

static uint32_t pc_le32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t pc_le64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static bool pc_span(size_t size, uint64_t off, uint64_t len) { return off <= size && len <= size - off; }

// ---- the preparation's index: which of the game's files holds each graphics program - its vertex shader's code hash
// (as the lists have it, variant_code_hash) and the file's name and size (prep_file_id; the same in every copy of a
// game version). A full pass saves this install's (cache/prep-index.bin).
typedef struct { uint64_t vh, file; } PrepIndexRec;
typedef struct { uint32_t magic, count, reserved[2]; } PrepIndexHeader;
#define PREP_INDEX_MAGIC 0x31584950u  // "PIX1"
static PrepIndexRec *pi_recs;
static int pi_n, pi_cap;
static uint64_t pc_cur_file;   // (pc_scan_asset: the game's file being read)
static uint64_t *pi_want;      // (the short pass: the files to read, sorted)
static int pi_nwant;
static uint64_t prep_file_id(const char *name, uint64_t size) {
    return hash_words(size + 0x5F11Eull, name, strlen(name)) | 1;
}
static int pi_cmp(const void *a, const void *b) {
    const PrepIndexRec *x = a, *y = b;
    return x->vh != y->vh ? (x->vh < y->vh ? -1 : 1) : x->file != y->file ? (x->file < y->file ? -1 : 1) : 0;
}
static int u64_cmp(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x != y ? (x < y ? -1 : 1) : 0;
}
static void pi_add(uint64_t vh, uint64_t file) {
    if (pi_n == pi_cap) {
        PrepIndexRec *m = realloc(pi_recs, (size_t)(pi_cap = pi_cap ? pi_cap * 2 : 8192) * sizeof *pi_recs);
        if (!m) return;
        pi_recs = m;
    }
    pi_recs[pi_n++] = (PrepIndexRec){vh, file};
}
static int pi_unique(PrepIndexRec *r, int n) {
    qsort(r, (size_t)n, sizeof *r, pi_cmp);
    int u = 0;
    for (int i = 0; i < n; i++) if (!u || pi_cmp(&r[i], &r[u - 1])) r[u++] = r[i];
    return u;
}
static void prep_index_save(void) {
    pi_n = pi_unique(pi_recs, pi_n);
    FILE *f = pi_n ? fopen("cache/prep-index.bin.tmp", "wb") : NULL;
    if (!f) return;
    PrepIndexHeader h = {PREP_INDEX_MAGIC, (uint32_t)pi_n, {0, 0}};
    bool ok = fwrite(&h, sizeof h, 1, f) == 1 && fwrite(pi_recs, sizeof *pi_recs, (size_t)pi_n, f) == (size_t)pi_n;
    ok = fclose(f) == 0 && ok;
    if (ok) { remove("cache/prep-index.bin"); ok = rename("cache/prep-index.bin.tmp", "cache/prep-index.bin") == 0; }
    if (!ok) remove("cache/prep-index.bin.tmp");
}
static PrepIndexRec *prep_index_load(int *n) {  // (the shipped index and this install's, sorted by vh)
    *n = 0;
    PrepIndexRec *out = NULL;
    char shipped[1100];
    const char *files[2] = {rt_resource("prep-index.bin", NULL, shipped, sizeof shipped) ? shipped : NULL,
                            "cache/prep-index.bin"};
    for (int fi = 0; fi < 2; fi++) {
        FILE *f = files[fi] ? fopen(files[fi], "rb") : NULL;
        if (!f) continue;
        PrepIndexHeader h;
        if (fread(&h, sizeof h, 1, f) == 1 && h.magic == PREP_INDEX_MAGIC && h.count && h.count < (1u << 22)) {
            PrepIndexRec *m = realloc(out, (size_t)(*n + (int)h.count) * sizeof *out);
            if (m) { out = m; *n += (int)fread(out + *n, sizeof *out, h.count, f); }
        }
        fclose(f);
    }
    if (*n) *n = pi_unique(out, *n);
    return out;
}
// (the short pass) the files holding the listed programs, from the index; false: no index - every file is read
static bool prep_want_files(void) {
    int n;
    PrepIndexRec *idx = prep_index_load(&n);
    if (!n || (!pc_nvars && !pc_nfills)) { free(idx); return false; }
    int nl = pc_nvars + pc_nfills, unknown = 0;
    pi_want = malloc(sizeof *pi_want * (size_t)(n < 4096 ? n : 4096));
    for (int i = 0; pi_want && i < nl; i++) {
        uint64_t vh = i < pc_nvars ? pc_vars[i].vh : pc_fills_list[i - pc_nvars].prog.vh;
        int lo = 0, hi = n;  // (the first record with this vh)
        while (lo < hi) { int mid = (lo + hi) / 2; if (idx[mid].vh < vh) lo = mid + 1; else hi = mid; }
        if (lo == n || idx[lo].vh != vh) { unknown++; continue; }
        for (int j = lo; j < n && idx[j].vh == vh && pi_nwant < 4096; j++) pi_want[pi_nwant++] = idx[j].file;
    }
    free(idx);
    if (!pi_nwant) { free(pi_want), pi_want = NULL; return false; }
    qsort(pi_want, (size_t)pi_nwant, sizeof *pi_want, u64_cmp);
    int u = 0;
    for (int i = 0; i < pi_nwant; i++) if (!u || pi_want[i] != pi_want[u - 1]) pi_want[u++] = pi_want[i];
    pi_nwant = u;
    LOG("[precompile] %d of the game's files hold the %d listed programs%s\n", pi_nwant, nl - unknown,
        unknown ? " (some listed programs are in none of the indexed files)" : "");
    return true;
}
static bool prep_file_wanted(const char *name, uint64_t size) {
    uint64_t id = prep_file_id(name, size);
    return bsearch(&id, pi_want, (size_t)pi_nwant, sizeof *pi_want, u64_cmp) != NULL;
}

static bool pc_add(PcStage first, PcStage second, const uint32_t local[3]) {
    if (!first.size || (!second.size && !local)) return true;
    if (second.size) pi_add(variant_code_hash(first.code, first.size, STAGE_VERTEX), pc_cur_file);  // (prep_index)
    uint64_t h = hash_words(first.size, first.code, first.size);
    h = hash_words(h ^ second.size, second.code, second.size);
    if (local) h = hash_words(h, local, 3 * sizeof *local);
    h |= 1;
    uint32_t slot = (uint32_t)(h >> 32) & (PC_SEEN_SIZE - 1);
    while (pc_seen[slot] && pc_seen[slot] != h) slot = (slot + 1) & (PC_SEEN_SIZE - 1);
    if (pc_seen[slot]) return true;
    if (pc_n == pc_cap) {
        int capacity = pc_cap ? pc_cap * 2 : 4096;
        if (capacity >= PC_SEEN_SIZE) return false;
        PcProg *more = realloc(pc_progs, sizeof *pc_progs * (size_t)capacity);
        if (!more) return false;
        pc_progs = more;
        pc_cap = capacity;
    }
    size_t f1 = (size_t)first.size + first.csize, f2 = (size_t)second.size + second.csize;  // (each with its constants)
    uint8_t *code = malloc(f1 + f2);
    if (!code) return false;
    memcpy(code, first.code, f1);
    if (second.size) memcpy(code + f1, second.code, f2);
    PcProg *prog = &pc_progs[pc_n++];
    *prog = (PcProg){.stages = {{code, first.size, first.smem, first.csize}, {code + f1, second.size, 0, second.size ? second.csize : 0}},
                     .file = (uint16_t)(pc_nfiles ? pc_nfiles - 1 : 0)};
    if (pc_all < 0) pc_all = !getenv("CTOAD_PRECOMPILE_ALL") || atoi(getenv("CTOAD_PRECOMPILE_ALL"));
    if (local || pc_all || pc_file_all) prog->known = true;
    else {  // (hashed as a draw hashes it: prog_code_hash, the first 2 KB of each stage up to its constants)
        bool warm;
        uint64_t ph = hash_words(0x9e3779b97f4a7c15ull, first.code, first.size < 2048 ? first.size : 2048);
        ph = hash_words(ph, second.code, second.size < 2048 ? second.size : 2048);
        prog->known = drawn_has(ph | 1, &warm);
    }
    if (prog->known) pc_known_n++;
    if (local) { memcpy(prog->local, local, sizeof prog->local); pc_compute++; }
    pc_seen[slot] = h;
    return true;
}

static bool pc_read_stage(const uint8_t *code, uint32_t size, const uint8_t *ctl, uint32_t ctlsz,
                          uint32_t stage, PcStage *out, uint32_t local[3]) {
    if (ctlsz < 0x704 || size < 0x80 || pc_le32(ctl) != 0x98761234) return false;
    uint32_t end = pc_le32(ctl + 0x700), smem = 0, csz = pc_le32(ctl + 0x6fc);
    const uint8_t *code0 = code;
    if (!end || end > size) end = size;
    if (stage == 3) {
        if (ctlsz < 0x754 || pc_le32(code) == 0x12345678) return false;
        for (int i = 0; i < 3; i++) {
            local[i] = pc_le32(ctl + 0x748 + 4 * i);
            if (!local[i]) return false;
        }
        if (pc_le32(code) == 0x12345679) {
            if (end <= 0x108) return false;
            code += 0x100;
            end -= 0x100;
        }
        smem = ctlsz >= 0x758 ? pc_le32(ctl + 0x754) : 0;
    } else if (end < 0x50 || pc_le32(code) != 0x12345678 ||
               ((pc_le32(code + 0x30) >> 10) & 15) != (stage == 0 ? 1 : 5)) return false;
    if (end < 8) return false;
    size_t room = (size_t)(code0 + size - (code + end));  // (the constants: within the record)
    *out = (PcStage){code, end, smem, csz <= room ? csz : (uint32_t)room};
    return true;
}

static bool pc_bnsh_stage(const uint8_t *bn, size_t size, uint64_t rec, uint32_t stage,
                          PcStage *out, uint32_t local[3]) {
    if (!rec || !pc_span(size, rec, 0x20)) return false;
    uint64_t ctl = pc_le64(bn + rec + 8), code = pc_le64(bn + rec + 0x10);
    uint32_t len = pc_le32(bn + rec + 0x18), ctlsz = pc_le32(bn + rec + 0x1c);
    return pc_span(size, ctl, ctlsz) && pc_span(size, code, len) &&
           pc_read_stage(bn + code, len, bn + ctl, ctlsz, stage, out, local);
}

static bool pc_scan_bnsh(const uint8_t *bn, size_t size) {
    if (size < 0x80) return true;
    uint32_t grsc = (uint32_t)bn[0x16] | (uint32_t)bn[0x17] << 8;
    if (!pc_span(size, grsc, 0x28) || memcmp(bn + grsc, "grsc", 4)) return true;
    uint32_t count = pc_le32(bn + grsc + 0x1c);
    uint64_t vars = pc_le64(bn + grsc + 0x20);
    if (!pc_span(size, vars, (uint64_t)count * 64)) return true;
    pc_bnsh++;
    for (uint32_t v = 0; v < count; v++) {
        uint64_t prog = pc_le64(bn + vars + (uint64_t)v * 64 + 0x10);
        if (!prog || !pc_span(size, prog, 0x38)) continue;
        uint64_t vs = pc_le64(bn + prog + 8), fs = pc_le64(bn + prog + 0x28), cs = pc_le64(bn + prog + 0x30);
        PcStage vertex, fragment, compute;
        uint32_t local[3];
        if (cs && pc_bnsh_stage(bn, size, cs, 3, &compute, local) && !pc_add(compute, (PcStage){0}, local)) return false;
        if (pc_le64(bn + prog + 0x10) || pc_le64(bn + prog + 0x18) || pc_le64(bn + prog + 0x20)) continue;
        if (pc_bnsh_stage(bn, size, vs, 0, &vertex, NULL) &&
            pc_bnsh_stage(bn, size, fs, 1, &fragment, NULL) && !pc_add(vertex, fragment, NULL)) return false;
    }
    return true;
}

static bool pc_bahs_stage(const uint8_t *ba, uint32_t region, uint32_t region_size, size_t entry,
                          uint32_t kind, PcStage *out, uint32_t local[3]) {
    uint32_t offset = pc_le32(ba + entry), ctlsz = pc_le32(ba + entry + 8);
    int64_t ctl = (int64_t)entry + (int32_t)pc_le32(ba + entry + 12);
    if (pc_le32(ba + entry + 4) || offset % 0x100 || ctlsz < 0x708 || ctlsz > 0x900 ||
        ctl < 0 || !pc_span(region, (uint64_t)ctl, ctlsz) || pc_le32(ba + ctl) != 0x98761234) return false;
    uint32_t len = pc_le32(ba + ctl + 0x704);
    return pc_span(region_size, offset, len) &&
           pc_read_stage(ba + region + offset, len, ba + ctl, ctlsz, kind, out, local);
}

static bool pc_scan_bahs(const uint8_t *ba, size_t size) {
    if (size < 0x20) return true;
    uint32_t region_size = pc_le32(ba + 0x18), region = pc_le32(ba + 0x1c);
    if (!pc_span(size, region, region_size)) return true;

    // Find the binary table by its first NVN entry. The program table that follows groups the
    // ordinal vertex and fragment entries into variations.
    for (size_t table = 0x20; table + 0x28 <= region; table += 4) {
        size_t bytes = pc_le32(ba + table);
        uint32_t count = pc_le32(ba + table + 4), kind = pc_le32(ba + table + 12);
        PcStage first;
        uint32_t local[3];
        if (!count || bytes < 8 + (uint64_t)count * 0x20 || !pc_span(region, table, bytes + 8) ||
            (kind > 1 && kind != 3) || !pc_bahs_stage(ba, region, region_size, table + 0x18, kind, &first, local)) continue;
        size_t programs = table + bytes, pbytes = pc_le32(ba + programs);
        uint32_t nprog = pc_le32(ba + programs + 4);
        if (!nprog || pbytes < 8 + (uint64_t)nprog * 16 || !pc_span(region, programs, pbytes)) continue;

        size_t at = table + 8;
        uint32_t records = 0;
        for (; records < count && pc_span(programs, at, 0x20); records++) {
            uint32_t len = pc_le32(ba + at);
            if (len < 0x20 || !pc_span(programs, at, len)) break;
            at += len;
        }
        if (records != count || at != programs) continue;
        size_t end = programs + pbytes;
        size_t row = programs + 8;
        uint32_t prev = 0;
        uint32_t rows = 0;
        for (; rows < nprog && pc_span(end, row, 16); rows++) {
            uint32_t len = pc_le32(ba + row), base = pc_le32(ba + row + 12);
            if (len < 16 || !pc_span(end, row, len) || base < prev || base > count || (!rows && base)) break;
            prev = base;
            row += len;
        }
        if (rows != nprog || row != end) continue;

        PcStage *vs = calloc(count, sizeof *vs), *fs = calloc(count, sizeof *fs);
        bool ok = vs && fs;
        at = table + 8;
        row = programs + 8;
        uint32_t base = 0;
        for (uint32_t i = 0; ok && i < nprog; i++) {
            row += pc_le32(ba + row);
            uint32_t limit = i + 1 == nprog ? count : pc_le32(ba + row + 12);
            uint32_t nv = 0, nf = 0;
            for (; ok && base < limit; base++, at += pc_le32(ba + at)) {
                kind = pc_le32(ba + at + 4);
                PcStage stage = {0};
                if (kind == 0) {
                    pc_bahs_stage(ba, region, region_size, at + 0x10, kind, &stage, NULL);
                    vs[nv++] = stage;
                } else if (kind == 1) {
                    pc_bahs_stage(ba, region, region_size, at + 0x10, kind, &stage, NULL);
                    fs[nf++] = stage;
                } else if (kind == 3 && pc_bahs_stage(ba, region, region_size, at + 0x10, kind, &stage, local)) {
                    ok = pc_add(stage, (PcStage){0}, local);
                }
            }
            for (uint32_t v = 0; ok && v < nv && v < nf; v++)
                if (vs[v].size && fs[v].size) ok = pc_add(vs[v], fs[v], NULL);
        }
        free(vs);
        free(fs);
        pc_bahs++;
        return ok;
    }
    return true;
}

// Why a scan stopped, and in which of the game's files (each level of an archive that holds it logs too: the deepest is
// the first line). romfs_visit_name is the RomFS file's name; an exefs module's scan has the last one visited.
static bool pc_scan_fail(const char *why, unsigned depth) {
    LOG("[precompile] stopped: %s at depth %u (in %s)\n", why, depth, romfs_visit_name ? romfs_visit_name : "?");
    return false;
}

static bool pc_scan_asset(const uint8_t *data, size_t size, void *arg) {
    unsigned depth = *(const unsigned *)arg;
    if (size < 4) return true;
    unsigned next = depth + 1;
    if (!depth) pc_file_all = !strncmp(romfs_visit_name, "EffectPtcl", 10) || !strncmp(romfs_visit_name, "EffectDataBase", 14);
    if (!depth && pc_nfiles < 4096) pc_files[pc_nfiles++] = strdup(romfs_visit_name);
    if (!depth) pc_cur_file = prep_file_id(romfs_visit_name, size);  // (romfs_visit_files gives the whole file at depth 0)
    if (!memcmp(data, "Yaz0", 4)) {
        if (depth == 8 || size < 16 || data[4] >= PC_ASSET_LIMIT >> 24) return pc_scan_fail("Yaz0 too deep or too big", depth);
        size_t n;
        uint8_t *decoded = yaz0_decode(data, size, &n);
        if (!decoded) return pc_scan_fail("Yaz0 not decodable", depth);
        bool ok = pc_scan_asset(decoded, n, &next);
        free(decoded);
        return ok;
    }
    if (!memcmp(data, "SARC", 4)) {
        if (depth >= 8) return pc_scan_fail("SARC too deep", depth);
        return sarc_visit_files(data, size, pc_scan_asset, &next) || pc_scan_fail("SARC not readable", depth);
    }
    if (!memcmp(data, "BAHS", 4)) return pc_scan_bahs(data, size) || pc_scan_fail("BAHS not readable", depth);
    const uint8_t *end = data + size - 3;
    while (data < end) {
        data = memchr(data, 'B', (size_t)(end - data));
        if (!data) break;
        size_t remaining = (size_t)(end - data) + 3;
        if (!memcmp(data, "BNSH", 4) && !pc_scan_bnsh(data, remaining)) return pc_scan_fail("BNSH not readable", depth);
        if (!memcmp(data, "BAHS", 4) && !pc_scan_bahs(data, remaining)) return pc_scan_fail("BAHS not readable", depth);
        data++;
    }
    return true;
}

static void *pc_worker(void *arg) {
    (void)arg;
    ShaderKey vkey, fkey;
    memset(&vkey, 0, sizeof vkey);
    memset(&fkey, 0, sizeof fkey);
    vkey.glsl = fkey.glsl = 1;
    vkey.flip_y = fkey.flip_y = false;   // (Odyssey: nvnDeviceSetWindowOriginMode 1 - as base_keys has it in the game)
    vkey.depth_minus_one = true;         // (depth mode left at 0)
    // CTOAD_PREP_VARIANTS_ONLY=1 (device.c, an install prepared before whose variant list changed): only the listed
    // settings' versions of programs, a few seconds - not the full pass again
    static int vonly = -1;
    if (vonly < 0) vonly = getenv("CTOAD_PREP_VARIANTS_ONLY") && atoi(getenv("CTOAD_PREP_VARIANTS_ONLY"));
    for (int i; (i = atomic_fetch_add(&pc_next, 1)) < pc_n; atomic_fetch_add(&pc_done, 1)) {
        const PcProg *pp = &pc_progs[i];
        const PcStage *stages = pp->stages;
        if (vonly) {
            if (!pp->local[0] && pc_nvars) pc_variants(pp);
            if (!pp->local[0] && pc_nfills) pc_fills(pp);
            continue;
        }
        if (pp->local[0]) {
            ShaderKey key = {.glsl = 1, .split_compute_x = compute_split_x(pp->local)};
            ShaderInfo *cs = pc_translate(&stages[0], STAGE_COMPUTE, &key);
            if (cs) compute_smem_fit(cs->msl, stages[0].smem);
            if (cs && cs->msl) {
                size_t size;
                uint32_t *spv = vk_glsl_to_spirv(cs->msl, STAGE_COMPUTE, "cs", &size);
                if (spv) {
                    FullPrepItem *item = &pc_items[atomic_fetch_add(&pc_items_n, 1)];
                    item->program.spv[0] = vk_spirv_last_key;
                    memcpy(item->local, pp->local, sizeof item->local);
                    if (key.split_compute_x) item->local[0] /= 3;
                    atomic_fetch_add(&pc_compute_translated, 1);
                    free(spv);
                }
            } else if (cs) {
                LOG("[precompile] compute translation failed: %s\n", cs->error);
            }
            if (cs) maxwell_free(cs);
            continue;
        }
        // Only the programs compiled for the GPU are translated here too; the rest are translated if the game sets them
        // up (in the background, then saved: translations.bin). A first start, RTX 4090: 59 -> 44 s; handheld PC: ~370 ->
        // 193 s, cache 455 -> 254 MB; the handheld's Cap Kingdom bench and the PC's kingdom route the same (FPS, hitches).
        // CTOAD_PRECOMPILE_TRANSLATE=all: every program, as before.
        // Every program since 0.5.1 (stutter work, 2026-11-19): the game's archives hold 32,773, the lists ~4,200, and a
        // 100% save's first 3 minutes set up ~12,600 programs the lists lacked (translated while playing, 4.6 ms each,
        // and ~2,700 compiled by the driver: 10-40 ms each on a cold driver cache). The ones off the lists are compiled
        // for the driver's own disk cache only (pc_items flag 2, t_driver_cache_only): the game's pipeline cache, read
        // whole into memory at every start, grew 312 -> 720 MB (+0.8 GB of RAM) with all of them in it; the driver's
        // cache is read one shader at a time. Their translations are saved for the game (tcache_put_setup).
        // CTOAD_PREP_DRIVER_ALL=0: the lists only, as before.
        static int tr_known = -1;
        if (tr_known < 0) {
            const char *e = getenv("CTOAD_PRECOMPILE_TRANSLATE"), *d = getenv("CTOAD_PREP_DRIVER_ALL");
            tr_known = !(e && !strcmp(e, "all")) && pc_all <= 0 && d && !atoi(d);
        }
        if (tr_known && !pp->known) continue;
        ShaderKey fk = fkey;
        ShaderInfo *vi = pc_translate(&stages[0], STAGE_VERTEX, &vkey), *fi = NULL;
        if (vi && vi->msl) {
            fk.vs_out_mask = vi->out_mask;
            fi = pc_translate(&stages[1], STAGE_FRAGMENT, &fk);
        }
        if (vi && vi->msl && fi && fi->msl) {
            bool huge = pc_huge_limit > 0 &&
                        (strlen(vi->msl) > (size_t)pc_huge_limit || strlen(fi->msl) > (size_t)pc_huge_limit);
            size_t nv = 0, nf = 0;
            uint32_t *sv = vk_glsl_to_spirv(vi->msl, STAGE_VERTEX, "vs", &nv);
            uint64_t kv = vk_spirv_last_key;
            uint32_t *sf = sv ? vk_glsl_to_spirv(fi->msl, STAGE_FRAGMENT, "fs", &nf) : NULL;
            uint64_t kf = vk_spirv_last_key;
            if (sv && sf) pc_items[atomic_fetch_add(&pc_items_n, 1)] = (FullPrepItem){.program = {{kv, kf}}, .huge = huge | (pp->known ? 0u : 2u)};
            if (sv && sf) tcache_put_setup(&vkey, &fkey, stages[0].code, stages[0].size, stages[1].code, stages[1].size, vi, fi,
                                           kv, kf, sv, nv, sf, nf, huge);
            if (sv && sf) pc_list_variants(pp, &vkey, &fkey, fi);
            free(sv);
            free(sf);
        } else {
            const ShaderInfo *failed = !vi || !vi->msl ? vi : fi;
            if (failed) LOG("[precompile] graphics translation failed: %s\n", failed->error);
        }
        if (vi) maxwell_free(vi);
        if (fi) maxwell_free(fi);
        if (pc_nvars) pc_variants(pp);
        if (pc_nfills) pc_fills(pp);
    }
    return NULL;
}

static int pc_compare_items(const void *a, const void *b) {
    const FullPrepItem *first = a, *second = b;
    bool first_compute = first->local[0] != 0, second_compute = second->local[0] != 0;
    if (first_compute != second_compute) return first_compute ? -1 : 1;
    return memcmp(first, second, sizeof *first);
}

// Translate the static programs from the installed game before preparing their Vulkan binaries.
static bool precompile_collect(const char *out, int nt) {
    uint64_t t0 = plat_now_ns();
    unsigned depth = 0;
    // (CTOAD_PREP_SKIP_VARIANTS / _FILLS, device.c: the short pass of a list that changed leaves out the other)
    const char *skip_v = getenv("CTOAD_PREP_SKIP_VARIANTS"), *skip_f = getenv("CTOAD_PREP_SKIP_FILLS");
    if (!(skip_v && atoi(skip_v))) pc_vars = variants_load(&pc_nvars);  // (the settings' versions of programs: made here too)
    if (!(skip_f && atoi(skip_f))) pc_fills_list = fills_load(&pc_nfills);  // (programs' shadow-map / line-mode libraries: made here too)
    // The short pass reads only the game's files that hold the listed programs (prep_index); a full pass reads all of
    // them and saves the index. (Reading every archive was most of a short pass: 8 of 10.8 s on the PC, ~50 s on the
    // handheld PC.)
    const char *vo = getenv("CTOAD_PREP_VARIANTS_ONLY");
    bool filtered = vo && atoi(vo) && prep_want_files();
    if (filtered) romfs_visit_want = prep_file_wanted;
    LOG("[precompile] scanning extracted/romfs.bin for shader archives%s\n", filtered ? " (only the files holding the listed programs)" : "");
    bool ok = romfs_visit_files("extracted/romfs.bin", pc_scan_asset, &depth);
    romfs_visit_want = NULL;
    if (ok && filtered && !pc_n) {  // (none of the files found: another version of the game files - read them all)
        LOG("[precompile] the listed programs' files aren't in these game files: reading all of them\n");
        filtered = false;
        ok = romfs_visit_files("extracted/romfs.bin", pc_scan_asset, &depth);
    }
    if (ok && !filtered) prep_index_save();
    static const char *const modules[] = {"rtld", "main", "sdk", "subsdk0"};
    for (size_t i = 0; ok && i < sizeof modules / sizeof *modules; i++) {
        char path[64];
        snprintf(path, sizeof path, "extracted/exefs/%s", modules[i]);
        struct stat st;
        if (stat(path, &st) == 0) ok = nso_visit_segments(path, pc_scan_asset, &depth);
    }
    LOG("[precompile] %d graphics and %d compute programs from %d BNSH and %d BAHS archives in %.1f s\n",
        pc_n - pc_compute, pc_compute, pc_bnsh, pc_bahs, (plat_now_ns() - t0) / 1e9);
    LOG("[precompile] %d of them compiled for the GPU (drawn before, compute, effects)%s\n", pc_known_n,
        pc_all > 0 ? " - all of them (CTOAD_PRECOMPILE_ALL=0: the lists only)" : "");
    if (!ok || !pc_n) {
        LOG("[precompile] %s\n", ok ? "no programs found" : "could not finish scanning game files");
        goto done;
    }
    if (pc_nvars) LOG("[precompile] %d settings' shader variants to make too\n", pc_nvars);
    if (pc_nfills) LOG("[precompile] %d programs' shadow-map or line-mode libraries to make too\n", pc_nfills);
    pc_items_cap = pc_n + pc_nvars + 2 * pc_nfills;  // (a program can be in several of the game's files)
    pc_items = calloc((size_t)pc_items_cap, sizeof *pc_items);
    if (!pc_items) { ok = false; goto done; }
    const char *huge = getenv("CTOAD_HUGE_SHADER");
    pc_huge_limit = huge ? atol(huge) : 1536 * 1024;
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    pthread_t th[NT_MAX];
    int workers = 0;
    while (workers < nt && !pthread_create(&th[workers], NULL, pc_worker, NULL)) workers++;
    if (!workers) pc_worker(NULL);
    for (int last = -1; atomic_load(&pc_done) < pc_n; SDL_Delay(100)) {
        int dn = atomic_load(&pc_done);
        FILE *pf;
        if (dn != last && (pf = fopen("cache/prepare.progress", "w"))) { fprintf(pf, "%d %d 0\n", dn, pc_n); fclose(pf); last = dn; }
    }
    for (int i = 0; i < workers; i++) pthread_join(th[i], NULL);
    int ni = atomic_load(&pc_items_n);
    int nc = atomic_load(&pc_compute_translated);
    qsort(pc_items, (size_t)ni, sizeof *pc_items, pc_compare_items);
    int unique = 0;
    for (int i = 0; i < ni; i++)
        if (!unique || pc_compare_items(&pc_items[i], &pc_items[unique - 1]))
            pc_items[unique++] = pc_items[i];
    FILE *f = unique ? fopen(PRECOMPILE_LIST ".tmp", "wb") : NULL;
    ok = f && fwrite(pc_items, sizeof *pc_items, (size_t)unique, f) == (size_t)unique;
    if (f) ok = fclose(f) == 0 && ok;
    if (ok) { remove(out); ok = rename(PRECOMPILE_LIST ".tmp", out) == 0; }
    LOG("[precompile] translated %d of %d graphics and %d of %d compute programs to %d unique entries in %.1f s\n",
        ni - nc, pc_n - pc_compute, nc, pc_compute, unique, (plat_now_ns() - t0) / 1e9);
    if (pc_nvars) LOG("[precompile] settings' shader variants: %d of %d made (the rest: not in these game files)\n",
                      atomic_load(&pc_vars_made), pc_nvars);
done:
    if (pc_nfills) LOG("[precompile] shadow-map / line-mode libraries: %d of %d programs made (the rest: not in these game files)\n",
                       atomic_load(&pc_fills_made), pc_nfills);
    free(pc_vars), pc_vars = NULL, pc_nvars = 0;
    free(pc_fills_list), pc_fills_list = NULL, pc_nfills = 0;
    free(pi_recs), pi_recs = NULL, pi_n = pi_cap = 0;
    free(pi_want), pi_want = NULL, pi_nwant = 0;
    free(pc_items);
    for (int i = 0; i < pc_n; i++) free((void *)pc_progs[i].stages[0].code);
    free(pc_progs);
    return ok && pc_n;
}

static bool save_prepared_compute(void) {
    // The preparation list starts with compute programs. Keep their exact workgroup sizes for the next boot.
    int count = 0;
    while (count < pm_n && pm_items[count].local[0]) count++;
    FILE *f = fopen(PREPARED_COMPUTE ".tmp", "wb");
    if (!f) return false;
    bool ok = fwrite(pm_items, sizeof *pm_items, (size_t)count, f) == (size_t)count;
    ok = fclose(f) == 0 && ok;
    if (ok && SDL_RenamePath(PREPARED_COMPUTE ".tmp", PREPARED_COMPUTE)) return true;
    remove(PREPARED_COMPUTE ".tmp");
    return false;
}

// The preparation's process: list "all" = the precompile (device.c starts it at the first start and after an update):
// the archives are translated once, then compiled in rounds - a round's process exits with 2
// once it holds pm_mem_limit (the next round goes on from the saved offset), with 0 when the list is done, with 3
// when there was nothing to precompile. Any other list: the programs the game left in it, in one go.
static int prepare_recorded_pipelines(void);

int vk_prepare_main(const char *list) {
    extern void vk_translation_mode(const char *driver_info);
    vk_translation_mode(NULL);  // (before precompile_collect translates)
    if (!strcmp(list, "recorded")) return prepare_recorded_pipelines();
    extern void vk_headless_init(void);
    int nt = SDL_GetNumLogicalCPUCores() - 1;  // (the player waits for it: before the game starts)
    if (getenv("CTOAD_PREP_THREADS")) nt = atoi(getenv("CTOAD_PREP_THREADS"));
    if (nt < 1) nt = 1;
    if (nt > NT_MAX) nt = NT_MAX;
    bool all = !strcmp(list, "all");
    if (all) {
        struct stat st;
        if (stat(PRECOMPILE_LIST, &st) != 0 && !precompile_collect(PRECOMPILE_LIST, nt)) return 3;
        list = PRECOMPILE_LIST;
        const char *e = getenv("CTOAD_PRECOMPILE_MEM_MB");  // (a round's memory; default 3 GB)
        pm_mem_limit = (e ? atoll(e) : 3072) << 20;
        // The workers by the memory the system has left as well as by its cores: ~768 MB each above the floor the
        // round ends at (pm_out_of_memory: 1/12 of the RAM, 768 MB at least; CTOAD_PREP_MEM_FLOOR_MB, 0: off).
        uint64_t total = plat_total_ram(), avail = plat_available_ram();
        const char *fl = getenv("CTOAD_PREP_MEM_FLOOR_MB");
        pm_mem_floor = fl ? (uint64_t)atoll(fl) << 20 : total / 12 > (768ull << 20) ? total / 12 : 768ull << 20;
        if (avail && pm_mem_floor && !getenv("CTOAD_PREP_THREADS")) {
            int by_mem = avail > pm_mem_floor ? (int)((avail - pm_mem_floor) / (768ull << 20)) : 1;
            if (by_mem < 1) by_mem = 1;
            if (by_mem < nt) nt = by_mem;
        }
        LOG("[prep] %d workers (%d logical cores, %llu of %llu MB of RAM free; a round ends below %llu MB free)\n", nt,
            SDL_GetNumLogicalCPUCores(), (unsigned long long)(avail >> 20), (unsigned long long)(total >> 20),
            (unsigned long long)(pm_mem_floor >> 20));
    }
    FILE *f = fopen(list, "rb");
    if (!f) { LOG("[prep] no %s\n", list); return 1; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    size_t record = all ? sizeof *pm_items : sizeof(PrepItem);
    pm_n = sz > 0 ? (int)((size_t)sz / record) : 0;
    pm_items = calloc((size_t)pm_n, sizeof *pm_items);
    if (!pm_items || !pm_n) { fclose(f); free(pm_items); return 1; }
    int read = 0;
    while (read < pm_n && fread(&pm_items[read], record, 1, f) == 1) read++;
    fclose(f);
    if (read != pm_n) { free(pm_items); return 1; }
    if (all && (f = fopen(PRECOMPILE_NEXT, "r"))) {
        if (fscanf(f, "%d", &pm_base) != 1 || pm_base < 0 || pm_base > pm_n) pm_base = 0;
        if (fscanf(f, "%d", &pm_solo) != 1 || pm_base >= pm_n) pm_solo = 0;
        fclose(f);
    }
    if (pm_solo) nt = 1, LOG("[prep] program %d alone (one worker): the last round ended on it\n", pm_base);
    if (all) {  // (the Vulkan layers the round inherits: Steam's gaming mode adds gamescope's - the log of a test, 2026-12-14)
        static const char *const vars[] = {"VK_INSTANCE_LAYERS", "VK_LOADER_LAYERS_ENABLE", "VK_LOADER_LAYERS_DISABLE",
            "ENABLE_GAMESCOPE_WSI", "DISABLE_GAMESCOPE_WSI", "LD_PRELOAD", "MESA_SHADER_CACHE_DISABLE", "RADV_PERFTEST", "RADV_DEBUG"};
        for (size_t v = 0; v < sizeof vars / sizeof *vars; v++)
            if (getenv(vars[v])) LOG("[prep] %s=%s\n", vars[v], getenv(vars[v]));
    }
    atomic_store(&pm_next, pm_base);
    uint64_t t0 = plat_now_ns();
    vk_headless_init();
    if (!g_vk.gpl && !all) { LOG("[prep] no pipeline libraries on this GPU: nothing to do\n"); return 0; }
    // (no pipeline binaries: the libraries go into the game's pipeline cache instead - device.c vk_pcache_load_headless)
    bool bins = g_vk.pbin && pbin_init();
    extern void vk_pcache_load_headless(void);
    extern void vk_pipeline_cache_save(void);
    if (all || !bins) vk_pcache_load_headless();
    if (!bins) {  // (one round: the cache holds what is compiled, so the process's memory is the cache - no NVIDIA here)
        LOG("[prep] no pipeline binaries on this GPU: compiled into the pipeline cache\n");
        pm_mem_limit = 0;
    }
    pthread_t th[NT_MAX];
    for (int s = 0; s < NT_MAX; s++) atomic_store(&pm_cur[s], -1);
    int workers = 0;
    while (workers < nt && !pthread_create(&th[workers], NULL, pm_worker, (void *)(intptr_t)workers)) workers++;
    if (!workers) pm_worker((void *)(intptr_t)0);
    uint64_t mem_logged = plat_now_ns();
    for (int last = -1; atomic_load(&pm_exited) < workers; SDL_Delay(100)) {  // (the game's window shows it)
        uint64_t avail = 0;
        if (all && pm_mem_floor) {
            avail = plat_available_ram();
            if (avail && avail < pm_mem_floor) pm_out_of_memory(workers);
        }
        if (plat_now_ns() - mem_logged >= 5000000000ull) {  // (memory in the log every 5 s: how a round grows, 2026-12-14)
            mem_logged = plat_now_ns();
            if (!avail) avail = plat_available_ram();
            LOG("[prep] memory: %llu MB free, this process %llu MB; %d of %d programs\n", (unsigned long long)(avail >> 20),
                (unsigned long long)(plat_resident_bytes() >> 20), pm_base + atomic_load(&pm_done), pm_n);
        }
        int d = pm_base + atomic_load(&pm_done);
        if (d != last && (f = fopen("cache/prepare.progress", "w"))) { fprintf(f, "%d %d 1\n", d, pm_n); fclose(f); last = d; }
    }
    for (int i = 0; i < workers; i++) pthread_join(th[i], NULL);
    int next = pm_base + atomic_load(&pm_done);  // (taken and finished: a worker stops before taking past the limit)
    if (all || !bins) vk_pipeline_cache_save();
    if (pm_solo) LOG("[prep] program %d alone: %s\n", pm_base, atomic_load(&pm_failed) ? "failed" : "built");
    LOG("[prep] %d programs (%d..%d of %d; %d for the driver's cache only) in %.1f s, %d compute pipelines, %u libraries restored, %u rebuilt and saved, %d unavailable, %llu MB\n",
        next - pm_base, pm_base, next, pm_n, atomic_load(&pm_driver_only), (double)(plat_now_ns() - t0) / 1e9, atomic_load(&pm_compute_built),
        atomic_load(&stat_bin_loads), atomic_load(&stat_bin_saves), atomic_load(&pm_failed), (unsigned long long)(plat_private_bytes() >> 20));
    bool compute_saved = !all || next < pm_n || save_prepared_compute();
    free(pm_items);
    if (!compute_saved) {
        LOG("[prep] could not save prepared compute programs\n");
        return 1;
    }
    if (!all) return 0;
    if (next < pm_n) {
        f = fopen(PRECOMPILE_NEXT, "w");
        if (!f) return 1;
        bool wrote = fprintf(f, "%d\n", next) > 0;
        if (fclose(f) != 0 || !wrote) return 1;
        return 2;
    }
    remove(PRECOMPILE_NEXT);
    remove(PRECOMPILE_LIST);
    return 0;
}

// the interface parts, by the state they bake in (render thread; collisions of the 64-bit keys are ignored as for
// whole pipelines)
#define LIB_TAB 8192
static struct { uint64_t key; VkPipeline lib; } vi_tab[LIB_TAB], fo_tab[LIB_TAB];
// (the warm-up's threads build pipelines too - at start and, since 2026-11-24, in the background while the game draws:
// a slot found free by two threads at once could pair one's key with the other's library - a wrong vertex layout or
// blend for that pipeline. Only a new pipeline's link comes here, not each draw.)
static pthread_mutex_t lib_lock = PTHREAD_MUTEX_INITIALIZER;
static VkPipeline vertex_input_lib_(const PipeKey *k);
static VkPipeline fragment_output_lib_(const PipeKey *k);
static VkPipeline vertex_input_lib(const PipeKey *k) {
    pthread_mutex_lock(&lib_lock);
    VkPipeline v = vertex_input_lib_(k);
    pthread_mutex_unlock(&lib_lock);
    return v;
}
static VkPipeline fragment_output_lib(const PipeKey *k) {
    pthread_mutex_lock(&lib_lock);
    VkPipeline v = fragment_output_lib_(k);
    pthread_mutex_unlock(&lib_lock);
    return v;
}

static VkPipeline lib_lookup(void *tab_, uint64_t h, bool *found) {
    struct { uint64_t key; VkPipeline lib; } *tab = tab_;
    uint32_t slot = (uint32_t)(h ^ (h >> 29)) & (LIB_TAB - 1), probes = 0;
    while (tab[slot].key && tab[slot].key != h && ++probes < LIB_TAB) slot = (slot + 1) & (LIB_TAB - 1);
    *found = tab[slot].key == h;
    return *found ? tab[slot].lib : (VkPipeline)(uintptr_t)(slot + 1u);  // (not found: the free slot, + 1)
}

static VkPipeline vertex_input_lib_(const PipeKey *k) {
    uint64_t h = hash_words(0x5bd1e995ull, k->attr_fmt, offsetof(PipeKey, blend) - offsetof(PipeKey, attr_fmt));
    h = hmix(h, &k->topo_class, 1);
    if (!h) h = 1;
    bool found;
    VkPipeline v = lib_lookup(vi_tab, h, &found);
    if (found) return v;
    uint32_t slot = (uint32_t)(uintptr_t)v - 1u;
    if (vi_tab[slot].key) return VK_NULL_HANDLE;  // (table full)
    VkVertexInputAttributeDescription va[32];
    VkVertexInputBindingDescription vb[17];
    VkVertexInputBindingDivisorDescriptionEXT vd[17];
    uint32_t na = 0, nb = 0, nd = 0;
    for (int i = 0; i < 32; i++)
        if (k->attr_mask & (1u << i)) va[na++] = (VkVertexInputAttributeDescription){(uint32_t)i, k->attr_bind[i], k->attr_fmt[i], k->attr_off[i]};
    for (uint32_t s = 0; s < 17; s++) {
        if (!(k->used_streams & (1u << s))) continue;
        bool inst = k->divisor[s] != 0;
        vb[nb++] = (VkVertexInputBindingDescription){s, k->stride[s], inst ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
        if (inst && k->divisor[s] > 1 && g_vk.divisor) vd[nd++] = (VkVertexInputBindingDivisorDescriptionEXT){s, k->divisor[s]};
    }
    VkPipelineVertexInputDivisorStateCreateInfoEXT dvi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
                                                          .vertexBindingDivisorCount = nd, .pVertexBindingDivisors = vd};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .pNext = nd ? &dvi : NULL,
                                               .vertexBindingDescriptionCount = nb, .pVertexBindingDescriptions = vb,
                                               .vertexAttributeDescriptionCount = na, .pVertexAttributeDescriptions = va};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = topo_class_base(k->topo_class)};
    VkPipelineDynamicStateCreateInfo dy = DYN_INFO(DYN_VI);
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pVertexInputState = &vi,
                                       .pInputAssemblyState = &ia, .pDynamicState = &dy};
    VkPipeline lib = create_lib(&pi, VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
    if (lib) { vi_tab[slot].key = h; vi_tab[slot].lib = lib; }
    return lib;
}

static VkPipeline fragment_output_lib_(const PipeKey *k) {
    uint64_t h = hash_words(0x27d4eb2dull, k->color, offsetof(PipeKey, attr_fmt) - offsetof(PipeKey, color));
    h = hash_words(h, k->blend, sizeof k->blend);
    h = hmix(h, &k->blend_on, 2);  // (blend_on, a2c)
    h = hash_words(h, k->write_mask, sizeof k->write_mask);
    if (!h) h = 1;
    bool found;
    VkPipeline v = lib_lookup(fo_tab, h, &found);
    if (found) return v;
    uint32_t slot = (uint32_t)(uintptr_t)v - 1u;
    if (fo_tab[slot].key) return VK_NULL_HANDLE;
    VkPipelineColorBlendAttachmentState cba[8] = {0};
    for (uint32_t i = 0; i < k->ncolor; i++) {
        cba[i].colorWriteMask = k->write_mask[i];
        if ((k->blend_on >> i) & 1) {
            const uint8_t *b = k->blend[i];
            cba[i].blendEnable = VK_TRUE;
            cba[i].srcColorBlendFactor = blend_factor(b[1]);
            cba[i].dstColorBlendFactor = blend_factor(b[2]);
            cba[i].srcAlphaBlendFactor = blend_factor(b[3]);
            cba[i].dstAlphaBlendFactor = blend_factor(b[4]);
            cba[i].colorBlendOp = blend_op(b[5]);
            cba[i].alphaBlendOp = blend_op(b[6]);
        }
    }
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                              .attachmentCount = k->ncolor, .pAttachments = cba};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = (VkSampleCountFlagBits)k->samples, .alphaToCoverageEnable = k->a2c};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = k->ncolor,
                                        .pColorAttachmentFormats = k->color, .depthAttachmentFormat = k->depth,
                                        .stencilAttachmentFormat = k->stencil};
    VkPipelineDynamicStateCreateInfo dy = DYN_INFO(DYN_FO);
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .pColorBlendState = &cb,
                                       .pMultisampleState = &ms, .pDynamicState = &dy};
    VkPipeline lib = create_lib(&pi, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT);
    if (lib) { fo_tab[slot].key = h; fo_tab[slot].lib = lib; }
    return lib;
}

// The draw's pipeline from the four parts (render thread). false: no libraries for it - build it whole (build_pipeline).
static bool link_pipeline(Pipe *pp);
// (a worker's job: a pipeline from its program's libraries, else built whole - the huge shader's, off the render thread)
static void link_or_build_pipeline(void *arg) {
    Pipe *pp = arg;
    bool linked = g_vk.gpl && link_pipeline(pp);
    if (!linked) build_pipeline(pp);
    static _Atomic int n;
    if (pp->async_link && !pp->k.prog->huge && atomic_fetch_add(&n, 1) < 8)
        LOG("[shader] program fs=%llx: its fill-mode %d pipeline %s on a worker (state %d)\n",
            (unsigned long long)pp->k.prog->code[1], pp->k.poly_fill, linked ? "linked" : "built whole", atomic_load(&pp->state));
}
static bool link_pipeline(Pipe *pp) {
    PipeKey *k = &pp->k;
    Prog *p = k->prog;
    if (p->no_gpl || !p->lib_fs) return false;
    if (!p->lib_pr[k->poly_fill]) {  // (line mode, depth clamp - shadow maps: compiled when first needed)
        bool was = t_driver_cache_only;
        if (p->huge) t_driver_cache_only = true;  // (huge_cache)
        p->lib_pr[k->poly_fill] = shader_lib(p, false, k->poly_fill, false);
        t_driver_cache_only = was;
        if (!p->lib_pr[k->poly_fill]) return false;
        if (!p->huge) fill_record(p, k->poly_fill);  // (for the next preparation: see FillRec)
    }
    VkPipeline libs[4] = {vertex_input_lib(k), p->lib_pr[k->poly_fill], p->lib_fs, fragment_output_lib(k)};
    if (!libs[0] || !libs[3]) return false;
    VkPipelineLibraryCreateInfoKHR lci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, .libraryCount = 4, .pLibraries = libs};
    PCACHE_FEEDBACK(fb);
    fb_ci.pNext = &lci;
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &fb_ci, .layout = p->layout};
    if (gpl_lto() == 2 && k->ncolor == 0 && !p->fs_discard_known && p->spv_key[1]) {
        size_t nf = 0;
        uint32_t *sf = vk_spirv_by_key(p->spv_key[1], &nf);
        p->fs_discard = spirv_discards(sf, nf);
        free(sf);
        p->fs_discard_known = true;
    }
    if (gpl_lto() == 1 || (gpl_lto() == 2 && k->ncolor == 0 && p->fs_discard))
        pi.flags |= VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT;
    uint64_t t0 = plat_now_ns();
    VkResult r = vkCreateGraphicsPipelines(g_vk.dev, huge_cache(p), 1, &pi, NULL, &pp->pipe);
    shader_time_log("link", p->code[1], t0);
    if (r != VK_SUCCESS) {
        static int n;
        if (n++ < 10) LOG("[vk] pipeline link failed: %d\n", r);
        return false;
    }
    atomic_fetch_add(&stat_links, 1);
    (void)fb;  // (a fast link adds nothing worth the cache's 267 MB rewrite: redone in microseconds, and the recipes keep it)
    atomic_store(&pp->state, 1);
    return true;
}

// Persist the baked draw state and SPIR-V identities. Guest addresses are only valid during the run that recorded them.
enum { PIPE_STATE_OFFSET = offsetof(PipeKey, color), PIPE_RECIPE_LIMIT = PIPE_TAB / 4 };
typedef struct {
    uint64_t spv[2];
    uint32_t huge, reserved;
    uint8_t state[sizeof(PipeKey) - PIPE_STATE_OFFSET];
} PipeRecipe;
typedef struct {
    uint32_t version, size, count, reserved;
    uint8_t uuid[VK_UUID_SIZE];
    uint64_t checksum;
} PipeRecipeHeader;

static PipeRecipe pipe_recipes[PIPE_RECIPE_LIMIT];
static uint64_t pipe_recipe_seen[PIPE_TAB];
static uint32_t pipe_recipe_count, pipe_recipe_saved;
static pthread_mutex_t pipe_recipe_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t pipe_recipe_io = PTHREAD_MUTEX_INITIALIZER;
static bool pipe_prewarm_enabled;
static struct { uint64_t hash; Prog *prog; } warm_programs[PIPE_TAB];
#define COMPUTE_WARM_SLOTS 4096
static struct { uint64_t hash; VkPipeline pipe; Prog *prog; } compute_warm[COMPUTE_WARM_SLOTS];

static PipeRecipe pipe_recipe(const PipeKey *k) {
    PipeRecipe r;
    memset(&r, 0, sizeof r);
    memcpy(r.spv, k->prog->spv_key, sizeof r.spv);
    r.huge = k->prog->huge;
    memcpy(r.state, (const uint8_t *)k + PIPE_STATE_OFFSET, sizeof r.state);
    return r;
}

static uint64_t pipe_recipe_hash(const PipeRecipe *r) {
    uint64_t hash = hash_words(0xcbf29ce484222325ull, r, sizeof *r);
    return hash ? hash : 1;
}

static PipeRecipe compute_recipe(uint64_t spv, const uint32_t local[3]) {
    PipeRecipe r = {0};
    r.spv[0] = spv;
    memcpy(r.state, local, 3 * sizeof *local);
    return r;
}

static uint32_t pipe_slot(uint64_t hash) {
    uint32_t slot = (uint32_t)(hash ^ (hash >> 29)) & (PIPE_TAB - 1);
    for (uint32_t i = 0; i < PIPE_TAB; i++, slot = (slot + 1) & (PIPE_TAB - 1))
        if (!pipe_tab[slot].key || pipe_tab[slot].key == hash) return slot;
    return PIPE_TAB;
}

// Caller holds pipe_recipe_lock, or is starting the renderer before the guest can issue draws.
static void pipe_recipe_add(const PipeRecipe *r) {
    if (pipe_recipe_count >= PIPE_RECIPE_LIMIT) return;
    uint64_t hash = pipe_recipe_hash(r);
    uint32_t slot = (uint32_t)(hash ^ (hash >> 29)) & (PIPE_TAB - 1);
    while (pipe_recipe_seen[slot] && pipe_recipe_seen[slot] != hash) slot = (slot + 1) & (PIPE_TAB - 1);
    if (pipe_recipe_seen[slot]) return;
    pipe_recipe_seen[slot] = hash;
    pipe_recipes[pipe_recipe_count++] = *r;
}

static void pipe_recipe_remember(const PipeRecipe *r) {
    pthread_mutex_lock(&pipe_recipe_lock);
    uint32_t before = pipe_recipe_count;
    pipe_recipe_add(r);
    bool changed = pipe_recipe_count != before;
    pthread_mutex_unlock(&pipe_recipe_lock);
    if (changed) atomic_fetch_add(&g_lists_dirty, 1);
}

static uint32_t compute_warm_slot(uint64_t hash) {
    uint32_t slot = (uint32_t)(hash ^ (hash >> 29)) & (COMPUTE_WARM_SLOTS - 1);
    for (uint32_t i = 0; i < COMPUTE_WARM_SLOTS; i++, slot = (slot + 1) & (COMPUTE_WARM_SLOTS - 1))
        if (!compute_warm[slot].hash || compute_warm[slot].hash == hash) return slot;
    return COMPUTE_WARM_SLOTS;
}

static VkPipeline create_compute_pipeline(VkShaderModule module, VkPipelineLayout layout, const uint32_t local[3]) {
    VkSpecializationMapEntry entries[3] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
    VkSpecializationInfo spec = {3, entries, 3 * sizeof *local, local};
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main",
                                                .pSpecializationInfo = &spec},
                                      .layout = layout};
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkResult result = vkCreateComputePipelines(g_vk.dev, g_vk.pcache, 1, &ci, NULL, &pipeline);
    if (result != VK_SUCCESS) LOG("[compute] pipeline failed: %d\n", result);
    return result == VK_SUCCESS ? pipeline : VK_NULL_HANDLE;
}

static bool prewarm_compute(const PipeRecipe *r, uint64_t hash) {
    uint32_t slot = compute_warm_slot(hash);
    if (slot == COMPUTE_WARM_SLOTS || compute_warm[slot].pipe) return false;
    uint32_t local[3];
    memcpy(local, r->state, sizeof local);
    if (!compute_local_supported(local)) return false;
    size_t n = 0;
    uint32_t *spv = vk_spirv_by_key(r->spv[0], &n);
    if (!spv) return false;
    Prog *p = calloc(1, sizeof *p);
    if (!p) { free(spv); return false; }
    p->nbinds = vk_reflect(spv, n, p->binds, MAX_BIND);
    if (!compute_bindings_supported(p)) { free(spv); free(p); return false; }
    VkShaderModule module = vk_module(spv, n);
    free(spv);
    if (!module) { free(p); return false; }
    p->layout = make_layout(p, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0);
    VkPipeline pipeline = create_compute_pipeline(module, p->layout, local);
    vkDestroyShaderModule(g_vk.dev, module, NULL);
    if (!pipeline) {
        vkDestroyPipelineLayout(g_vk.dev, p->layout, NULL);
        vkDestroyDescriptorSetLayout(g_vk.dev, p->set_layout[0], NULL);
        free(p);
        return false;
    }
    compute_warm[slot].hash = hash;
    compute_warm[slot].pipe = pipeline;
    compute_warm[slot].prog = p;
    return true;
}

static void prewarm_prepared_compute(void) {
    FILE *f = fopen(PREPARED_COMPUTE, "rb");
    if (!f) return;
    uint32_t warmed = 0, read = 0;
    FullPrepItem item;
    while (read < COMPUTE_WARM_SLOTS && fread(&item, sizeof item, 1, f) == 1) {
        read++;
        if (!item.program.spv[0] || item.program.spv[1] || !compute_local_supported(item.local)) continue;
        PipeRecipe recipe = compute_recipe(item.program.spv[0], item.local);
        warmed += prewarm_compute(&recipe, pipe_recipe_hash(&recipe));
    }
    fclose(f);
    LOG("[vk] prewarmed %u of %u prepared compute pipelines\n", warmed, read);
}

void vk_pipeline_recipes_save(void) {
    pthread_mutex_lock(&pipe_recipe_io);
    pthread_mutex_lock(&pipe_recipe_lock);
    uint32_t count = pipe_recipe_count;
    pthread_mutex_unlock(&pipe_recipe_lock);
    // Published recipes are immutable, so the file write can run while the renderer appends new ones.
    if (count == pipe_recipe_saved) { pthread_mutex_unlock(&pipe_recipe_io); return; }
    PipeRecipeHeader h = {.version = 1, .size = sizeof(PipeRecipe), .count = count,
                          .checksum = hash_words(0, pipe_recipes, count * sizeof(PipeRecipe))};
    memcpy(h.uuid, g_vk.props.pipelineCacheUUID, sizeof h.uuid);
    FILE *f = fopen("cache/graphics-pipelines.tmp", "wb");
    if (f) {
        bool ok = fwrite(&h, sizeof h, 1, f) == 1 && fwrite(pipe_recipes, sizeof(PipeRecipe), count, f) == count;
        ok = fclose(f) == 0 && ok;
        if (ok && SDL_RenamePath("cache/graphics-pipelines.tmp", "cache/graphics-pipelines.bin")) pipe_recipe_saved = count;
        else remove("cache/graphics-pipelines.tmp");
    }
    pthread_mutex_unlock(&pipe_recipe_io);
}

static bool pipe_recipe_program(const PipeRecipe *r, Prog *p) {
    size_t nv = 0, nf = 0;
    uint32_t *sv = vk_spirv_by_key(r->spv[0], &nv);
    uint32_t *sf = sv ? vk_spirv_by_key(r->spv[1], &nf) : NULL;
    if (sf) {
        p->spv_key[0] = r->spv[0];
        p->spv_key[1] = r->spv[1];
        p->huge = r->huge != 0;
        p->nbinds = vk_reflect(sv, nv, p->binds, MAX_BIND);
        p->nbinds += vk_reflect(sf, nf, p->binds + p->nbinds, MAX_BIND - p->nbinds);
        p->vs = vk_module(sv, nv);
        p->fs = vk_module(sf, nf);
    }
    free(sv);
    free(sf);
    if (!p->vs || !p->fs) return false;
    p->layout = make_layout(p, 2, VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT);
    return true;
}

static Prog *prewarm_program(const PipeRecipe *r, bool use_libraries) {
    uint64_t hash = hash_words(r->huge, r->spv, sizeof r->spv) | 1;
    uint32_t slot = (uint32_t)(hash ^ (hash >> 29)) & (PIPE_TAB - 1);
    while (warm_programs[slot].hash && warm_programs[slot].hash != hash) slot = (slot + 1) & (PIPE_TAB - 1);
    if (warm_programs[slot].prog) return warm_programs[slot].prog;
    Prog *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    if (!pipe_recipe_program(r, p)) {
        if (p->vs) vkDestroyShaderModule(g_vk.dev, p->vs, NULL);
        if (p->fs) vkDestroyShaderModule(g_vk.dev, p->fs, NULL);
        free(p);
        return NULL;
    }
    (void)use_libraries;  // (its libraries: the caller makes them, outside warm_lock - below)
    // Keep the program's Vulkan objects alive alongside the prewarmed pipelines, as for programs built in play.
    warm_programs[slot].hash = hash;
    warm_programs[slot].prog = p;
    return p;
}

// A recipe from another GPU (the release's seed, see below) is only used where this GPU can build it: its attachment
// and vertex formats supported here.
static bool recipe_formats_ok(const PipeRecipe *r) {
    PipeKey k;
    memset(&k, 0, sizeof k);
    memcpy((uint8_t *)&k + PIPE_STATE_OFFSET, r->state, sizeof r->state);
    if (k.ncolor > 8) return false;
    VkFormatProperties p;
    for (uint32_t i = 0; i < k.ncolor; i++) {
        if (!k.color[i]) continue;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, k.color[i], &p);
        if (!(p.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) return false;
    }
    VkFormat ds[2] = {k.depth, k.stencil};
    for (int i = 0; i < 2; i++) {
        if (!ds[i]) continue;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, ds[i], &p);
        if (!(p.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) return false;
    }
    for (int i = 0; i < 32; i++)
        if ((k.attr_mask & (1u << i)) && vertex_format_supported((VkFormat)k.attr_fmt[i]) != (VkFormat)k.attr_fmt[i]) return false;
    return true;
}

// cache/graphics-pipelines.bin: the pipelines this PC's runs recorded, for this GPU (its pipeline cache UUID). A file
// whose UUID is all zero is a release's seed (unpacked by device.c prep_seed: the pipeline states
// recorded while playing on another PC): its recipes are kept where this GPU supports their formats.
static PipeRecipe *load_pipeline_recipes(PipeRecipeHeader *h) {
    FILE *f = fopen("cache/graphics-pipelines.bin", "rb");
    if (!f) return NULL;
    PipeRecipe *recipes = NULL;
    static const uint8_t seed_uuid[VK_UUID_SIZE];
    bool seed = false;
    if (fread(h, sizeof *h, 1, f) == 1 && h->version == 1 && h->size == sizeof(PipeRecipe) &&
        h->count && h->count <= PIPE_RECIPE_LIMIT &&
        (!memcmp(h->uuid, g_vk.props.pipelineCacheUUID, sizeof h->uuid) || (seed = !memcmp(h->uuid, seed_uuid, sizeof h->uuid)))) {
        recipes = malloc(h->count * sizeof *recipes);
        if (recipes && (fread(recipes, sizeof *recipes, h->count, f) != h->count || fgetc(f) != EOF ||
                        hash_words(0, recipes, h->count * sizeof *recipes) != h->checksum)) {
            free(recipes);
            recipes = NULL;
        }
    }
    fclose(f);
    if (recipes && seed) {
        uint32_t kept = 0;
        for (uint32_t i = 0; i < h->count; i++)
            if (recipe_formats_ok(&recipes[i])) recipes[kept++] = recipes[i];
        LOG("[vk] pipeline seed: %u of %u recipes fit this GPU\n", kept, h->count);
        h->count = kept;
        h->checksum = hash_words(0, recipes, kept * sizeof *recipes);
        if (!kept) { free(recipes); recipes = NULL; }
    }
    return recipes;
}

// (setup's pipeline pass) why recorded pipelines were left out: a duplicate / full table, a state out of range, no
// program (its shaders not among the ones compiled), the build failing - logged with the pass's summary
static uint32_t g_warm_miss[4];
static bool warm_graphics_pipeline(const PipeRecipe *r, uint64_t hash, bool use_libraries) {
    uint32_t slot = pipe_slot(hash);
    if (slot == PIPE_TAB || pipe_tab[slot].pipe) { g_warm_miss[0]++; return false; }
    Pipe *pp = calloc(1, sizeof *pp);
    if (!pp) return false;
    memcpy((uint8_t *)&pp->k + PIPE_STATE_OFFSET, r->state, sizeof r->state);
    bool in_range = r->spv[0] && pp->k.ncolor <= 8 && pp->k.poly_fill <= 3 && pp->k.topo_class <= 2;
    if (in_range) pp->k.prog = prewarm_program(r, use_libraries);
    if (pp->k.prog && use_libraries && !pp->k.prog->lib_fs) make_shader_libs(pp->k.prog, false);
    if (pp->k.prog && (!use_libraries || !link_pipeline(pp))) build_pipeline(pp);
    if (atomic_load(&pp->state) != 1) {
        g_warm_miss[!in_range ? 1 : !pp->k.prog ? 2 : 3]++;
        free(pp);
        return false;
    }
    pp->recorded = true;
    pipe_tab[slot].key = hash;
    pipe_tab[slot].pipe = pp;
    return true;
}

// The warm-up on several threads: start-up spent ~6 s building ~2,600 pipelines one at a time (~2 ms each, the
// driver linking from its cache; ~15 s, the budget's end, after a driver or game update). The builds themselves run on
// worker threads in play as well (build_pipeline / link_pipeline); what the warm-up shares - the pipeline table, its
// program table, the shader pack read for a program's SPIR-V, the miss counters - is behind warm_lock. A slot is
// claimed by writing its key (pipe_slot then skips it for other keys; one left without a pipe is built in play, as a
// key never warmed). CTOAD_PREWARM_THREADS=<n>: that many (1: one at a time, as before).
static pthread_mutex_t warm_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint32_t g_warm_dups;  // (warm-up pipelines the game had built first)
static bool warm_graphics_pipeline_mt(const PipeRecipe *r, uint64_t hash, bool use_libraries) {
    pthread_mutex_lock(&warm_lock);
    uint32_t slot = pipe_slot(hash);
    if (slot == PIPE_TAB || pipe_tab[slot].pipe || pipe_tab[slot].key == hash) {
        g_warm_miss[0]++;
        pthread_mutex_unlock(&warm_lock);
        return false;
    }
    pipe_tab[slot].key = hash;  // (claimed)
    Pipe *pp = calloc(1, sizeof *pp);
    bool in_range = false;
    if (pp) {
        memcpy((uint8_t *)&pp->k + PIPE_STATE_OFFSET, r->state, sizeof r->state);
        in_range = r->spv[0] && pp->k.ncolor <= 8 && pp->k.poly_fill <= 3 && pp->k.topo_class <= 2;
        if (in_range) pp->k.prog = prewarm_program(r, use_libraries);
    }
    pthread_mutex_unlock(&warm_lock);
    if (!pp) return false;
    // (the program's libraries outside warm_lock: a driver compile, 100 ms and more when the pipeline cache doesn't have
    // it - under the lock it held up the game's own draws, which take that lock to add a pipeline while the warm-up runs
    // in the background: 50 s before the first frame on a 4-thread run. Two threads asking for one library: shader_lib
    // makes it once, slib_claim.)
    if (pp->k.prog && use_libraries && !pp->k.prog->lib_fs) make_shader_libs(pp->k.prog, false);
    if (pp->k.prog && (!use_libraries || !link_pipeline(pp))) build_pipeline(pp);
    bool ok = atomic_load(&pp->state) == 1;
    pthread_mutex_lock(&warm_lock);
    if (ok && pipe_tab[slot].pipe) ok = false;  // (the game drew it meanwhile and built its own: draw_ below)
    else if (ok) {
        pp->recorded = true;
        pipe_tab[slot].pipe = pp;
    } else g_warm_miss[!in_range ? 1 : !pp->k.prog ? 2 : 3]++;
    pthread_mutex_unlock(&warm_lock);
    if (!ok) {  // (built, but the game built its own meanwhile - often, with the warm-up in the background: destroyed)
        if (pp->pipe) vkDestroyPipeline(g_vk.dev, pp->pipe, NULL), atomic_fetch_add(&g_warm_dups, 1);
        free(pp);
    }
    return ok;
}
// Start-up waits only for the first scene's pipelines (prioritize_first_scene puts them first); the warm-up then goes
// on in the background, on the same threads at low priority, while the game starts (2026-11-24: the owner's install,
// 12,166 recorded pipelines, waited 13.7 s for all of them before the first frame, every start). Meanwhile the draw
// path takes warm_lock when it adds a pipeline (g_warm_bg: two threads must not claim one table slot), and a pipeline the
// game drew first is kept over the warm-up's. Compute recipes are left to the game in the background. Each recipe's
// budget (time, memory) is as before. CTOAD_PREWARM_BG=0: wait for all of it, as before.
static _Atomic bool g_warm_bg;
typedef struct {
    const PipeRecipe *recipes;
    const uint32_t *order;
    uint32_t count, recent, first;
    bool libs;
    uint64_t t0, memory, memory_budget, time_budget;
    _Atomic uint32_t next, warmed, compute, attempted;
    _Atomic bool stop, bg, cleaned;
    _Atomic int running;
    _Atomic uint32_t max_warmed;  // (background: the memory budget as a number of pipelines - the game's own loading grows the
                          // process meanwhile, so its private bytes no longer tell what the warm-up added)
    PipeRecipe *own_recipes;  // (background: freed by whoever ends it last)
    uint32_t *own_order;
} WarmJob;
static void warm_bg_done(WarmJob *j) {
    LOG("[vk] background warm-up done: %u graphics pipelines prewarmed (%u attempted of %u, %u the game had built first) in %.2f s\n",
        atomic_load(&j->warmed), atomic_load(&j->attempted), j->count, atomic_load(&g_warm_dups), (plat_now_ns() - j->t0) / 1e9);
    atomic_store(&g_warm_bg, false), atomic_store(&g_stall_bg, false);
    free(j->own_recipes);
    free(j->own_order);
    free(j);
}

static int warm_worker(void *arg) {
    WarmJob *j = arg;
    bool low = false;
    uint64_t paused = 0;
    for (;;) {
        if (atomic_load(&j->stop)) break;
        uint32_t a = atomic_fetch_add(&j->next, 1);
        if (a >= j->count) break;
        // (in the background the game's own shader work goes first: on a 4-core PC the warm-up's threads beside the
        // programs the game sets up at start, all at low priority, held the first frame until the warm-up ended -
        // 42 s instead of 20 with the old warm-up. A scene warming up waits for its builds: the same.)
        uint64_t w0 = 0;
        while (atomic_load(&j->bg) && !atomic_load(&j->stop) && (atomic_load(&g_shader_jobs) > 0 || sync_shaders())) {
            if (!w0) w0 = plat_now_ns();
            SDL_Delay(2);
        }
        if (w0) paused += plat_now_ns() - w0;  // (not counted in its time budget - this thread's own waits)
        if (a >= j->first && !low && atomic_load(&j->bg)) {  // (the first scene's are done: the game goes first)
            SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_LOW);
            low = true;
        }
        // (the same bounds as before: driver allocations for libraries can be much larger than the recipe file)
        bool over = atomic_load(&j->bg) ? atomic_load(&j->warmed) >= atomic_load(&j->max_warmed)
                                        : plat_private_bytes() > j->memory + j->memory_budget;
        // (in the background: before each pipeline - with the cache missing, 16 can take many seconds each thread)
        if (a && (atomic_load(&j->bg) || a % 16 == 0) && (over || plat_now_ns() - j->t0 > j->time_budget + paused)) {
            atomic_store(&j->stop, true);
            break;
        }
        atomic_fetch_add(&j->attempted, 1);
        uint32_t index = j->order ? j->order[a] : a < j->recent ? j->count - j->recent + a : a - j->recent;
        const PipeRecipe *r = &j->recipes[index];
        uint64_t hash = pipe_recipe_hash(r);
        if (!r->spv[1]) {
            if (atomic_load(&j->bg)) continue;  // (the compute table isn't shared with the game's dispatches)
            pthread_mutex_lock(&warm_lock);
            uint32_t c = prewarm_compute(r, hash);
            pthread_mutex_unlock(&warm_lock);
            atomic_fetch_add(&j->compute, c);
            continue;
        }
        if (warm_graphics_pipeline_mt(r, hash, j->libs)) atomic_fetch_add(&j->warmed, 1);
    }
    if (atomic_fetch_sub(&j->running, 1) == 1 && atomic_load(&j->bg) && !atomic_exchange(&j->cleaned, true))
        warm_bg_done(j);
    return 0;
}
static int warm_threads(void) {
    const char *e = getenv("CTOAD_PREWARM_THREADS");
    if (e) return atoi(e) < 1 ? 1 : atoi(e) > 32 ? 32 : atoi(e);
    int n = SDL_GetNumLogicalCPUCores() - 2;  // (the game's own start-up and the window keep two)
    return n < 1 ? 1 : n > 8 ? 8 : n;
}

static bool warm_uses_libraries(void) {
    const char *shared = getenv("CTOAD_SHARED_LIBS");
    return g_vk.gpl && (!shared || atoi(shared) != 0);
}

static void prewarm_post_pipelines(void);

#define RECORDED_NEXT "cache/prepare-pipelines.next"
static int prepare_recorded_pipelines(void) {
    extern void vk_headless_init(void);
    extern void vk_pcache_load_headless(void);
    extern void vk_pipeline_cache_save(void);
    vk_headless_init();
    vk_pcache_load_headless();
    prewarm_post_pipelines();
    PipeRecipeHeader h;
    PipeRecipe *recipes = load_pipeline_recipes(&h);
    if (!recipes) {
        LOG("[prep] no compatible recorded pipeline states for this device\n");
        remove(RECORDED_NEXT);
        vk_pipeline_cache_save();
        return 0;
    }
    bool libraries = warm_uses_libraries();
    uint32_t start = 0;
    unsigned long long checksum;
    FILE *f = fopen(RECORDED_NEXT, "r");
    if (f) {
        if (fscanf(f, "%llx %u", &checksum, &start) != 2 || checksum != h.checksum || start >= h.count)
            start = 0;
        fclose(f);
    }
    const char *limit = getenv("CTOAD_PRECOMPILE_MEM_MB");
    uint64_t budget = (limit ? strtoull(limit, NULL, 10) : 3072ull) * 1048576ull;
    uint64_t baseline = plat_private_bytes();
    uint32_t next = start, graphics = 0, compute = 0;
    // CTOAD_PREP_KEPT_OUT=<file> (tools/make_pipeline_seed.py): the recipes this pass could build, as a seed file -
    // what of an older seed still names shaders of the current translator
    const char *kept_out = getenv("CTOAD_PREP_KEPT_OUT");
    PipeRecipe *kept = kept_out ? malloc(h.count * sizeof *kept) : NULL;
    uint32_t nkept = 0;
    while (next < h.count) {
        const PipeRecipe *r = &recipes[next++];
        uint64_t hash = pipe_recipe_hash(r);
        bool built = r->spv[1] ? warm_graphics_pipeline(r, hash, libraries) : prewarm_compute(r, hash);
        if (r->spv[1]) graphics += built;
        else compute += built;
        if (built && kept) kept[nkept++] = *r;
        if ((next - start) % 16 == 0 || next == h.count) {
            f = fopen("cache/prepare.progress", "w");
            if (f) { fprintf(f, "%u %u 2\n", next, h.count); fclose(f); }
            if (budget && plat_private_bytes() > baseline + budget) break;
        }
    }
    free(recipes);
    vk_pipeline_cache_save();
    LOG("[prep] recorded %u graphics and %u compute pipelines, %u unavailable (%u..%u of %u)\n",
        graphics, compute, next - start - graphics - compute, start, next, h.count);
    LOG("[prep]   left out: %u already there or no room, %u state out of range, %u without their shaders, %u failed to build\n",
        g_warm_miss[0], g_warm_miss[1], g_warm_miss[2], g_warm_miss[3]);
    if (kept) {
        PipeRecipeHeader kh = {.version = 1, .size = sizeof(PipeRecipe), .count = nkept,
                               .checksum = hash_words(0, kept, nkept * sizeof *kept)};  // (all-zero UUID: a seed)
        FILE *kf = fopen(kept_out, "wb");
        if (kf) {
            fwrite(&kh, sizeof kh, 1, kf);
            fwrite(kept, sizeof *kept, nkept, kf);
            fclose(kf);
            LOG("[prep] %u buildable recipes written to %s\n", nkept, kept_out);
        }
        free(kept);
    }
    if (next == h.count) {
        remove(RECORDED_NEXT);
        return 0;
    }
    f = fopen(RECORDED_NEXT ".tmp", "w");
    if (!f) return 1;
    bool wrote = fprintf(f, "%llx %u\n", (unsigned long long)h.checksum, next) > 0;
    wrote = fclose(f) == 0 && wrote;
    if (wrote && SDL_RenamePath(RECORDED_NEXT ".tmp", RECORDED_NEXT)) return 2;
    remove(RECORDED_NEXT ".tmp");
    return 1;
}

void vk_pipeline_prewarm(bool build) {
    const char *e = getenv("CTOAD_PIPELINE_PREWARM");
    pipe_prewarm_enabled = e ? atoi(e) != 0 : !settings_low_memory();
    if (build) prewarm_post_pipelines();
    if (!pipe_prewarm_enabled) return;
    if (build) prewarm_prepared_compute();
    PipeRecipeHeader h;
    PipeRecipe *recipes = load_pipeline_recipes(&h);
    if (!recipes) return;

    uint64_t t0 = plat_now_ns(), memory = plat_private_bytes();
    // Allow a longer replay on machines with enough RAM to keep the known pipelines alive.
    const char *mem_mb = getenv("CTOAD_PIPELINE_PREWARM_MEM_MB");
    const char *time_ms = getenv("CTOAD_PIPELINE_PREWARM_MS");
    unsigned set_ms, set_mb;  // (the menu's Warm-up at start; the environment variables win, for tests)
    settings_warmup_budget(&set_ms, &set_mb);
    uint64_t memory_budget = (mem_mb ? strtoull(mem_mb, NULL, 10) : set_mb) * 1048576ull;
    uint64_t time_budget = (time_ms ? strtoull(time_ms, NULL, 10) : set_ms) * 1000000ull;
    bool use_libraries = warm_uses_libraries();
    uint32_t warmed = 0, compute = 0;
    // Give recently discovered pipelines a share of the fixed startup budget. Otherwise
    // long caches can stop at the same early entries on every boot and miss gameplay effects.
    uint32_t recent = 0;
    for (uint32_t i = 0; i < h.count; i++) pipe_recipe_add(&recipes[i]);  // (the list kept: before any warm-up thread)
    pipe_recipe_saved = pipe_recipe_count;
    uint32_t nfirst = 0, *order = NULL;
    uint32_t attempted = 0;
    int nthreads = build ? warm_threads() : 1;
    bool background = false;
    if (build && nthreads > 1) {
        static int bg_env = -2;
        if (bg_env == -2) bg_env = getenv("CTOAD_PREWARM_BG") ? atoi(getenv("CTOAD_PREWARM_BG")) : 1;
        WarmJob *job = calloc(1, sizeof *job);
        job->recipes = recipes, job->order = order, job->count = h.count, job->recent = recent, job->first = nfirst;
        job->libs = use_libraries, job->t0 = t0, job->memory = memory, job->memory_budget = memory_budget;
        job->time_budget = time_budget;
        SDL_Thread *th[32];
        int started = 0;
        atomic_store(&job->running, nthreads);
        for (int i = 0; i < nthreads; i++)
            if ((th[started] = SDL_CreateThread(warm_worker, "warmup", job))) started++;
        atomic_fetch_sub(&job->running, nthreads - started);
        if (!started) atomic_store(&job->running, 1), warm_worker(job);
        // (wait for the first scene's pipelines - or all, with no first-scene list or CTOAD_PREWARM_BG=0)
        bool wait_all = !bg_env || !nfirst || !started;
        uint64_t half_mem = 0;
        uint32_t half_warmed = 0;
        while (!wait_all && atomic_load(&job->running) > 0 && atomic_load(&job->attempted) < nfirst && !atomic_load(&job->stop) &&
               plat_now_ns() - t0 < time_budget) {
            if (!half_mem && atomic_load(&job->attempted) >= nfirst / 2)  // (the budget's measure: below)
                half_mem = plat_private_bytes(), half_warmed = atomic_load(&job->warmed);
            SDL_DelayNS(2000000);
        }
        // (the attempted count is claimed before the build: let those already started finish)
        while (!wait_all && atomic_load(&job->running) > 0 && atomic_load(&job->warmed) + g_warm_miss[0] + g_warm_miss[1] +
               g_warm_miss[2] + g_warm_miss[3] < nfirst && plat_now_ns() - t0 < time_budget)
            SDL_DelayNS(2000000);
        if (wait_all || atomic_load(&job->running) == 0) {
            for (int i = 0; i < started; i++) SDL_WaitThread(th[i], NULL);
            warmed = atomic_load(&job->warmed), compute = atomic_load(&job->compute), attempted = atomic_load(&job->attempted);
            LOG("[vk] warm-up on %d threads\n", started ? started : 1);
            free(job);
        } else {
            background = true;
            warmed = atomic_load(&job->warmed), compute = atomic_load(&job->compute), attempted = atomic_load(&job->attempted);
            LOG("[vk] warm-up on %d threads: the first scene's %u done, %u more in the background\n", started, nfirst,
                h.count - attempted);
            job->own_recipes = recipes, job->own_order = order;
            {   // what a pipeline costs in memory: measured over the first scene's second half (the first half also made
                // the programs most of the later ones share - 200 KB a pipeline over all of it on the test PC, where
                // 11,000 fit in 1 GB), then the rest of the budget in pipelines. (On a handheld PC this stops at ~12,500
                // of 15,800 - the waiting warm-up built all of them. Re-measured as it went, the background warm-up built
                // all of them too, but the game then held ~100 MB more in RAM (2026-11-24): pipelines built while the
                // game runs cost more there. The rest is built at first use, from Mesa's disk cache.)
                uint64_t now = plat_private_bytes();
                uint64_t used = now > memory ? now - memory : 0;
                uint64_t each = 0;
                if (half_mem && warmed > half_warmed + 64 && now > half_mem) each = (now - half_mem) / (warmed - half_warmed);
                if (!each) each = used / (warmed ? warmed : 1);
                if (!each) each = 1;
                uint64_t more = used < memory_budget ? (memory_budget - used) / each : 0;
                atomic_store(&job->max_warmed, (uint32_t)(warmed + (more > h.count ? h.count : more)));
                LOG("[vk] warm-up: %.0f KB a pipeline so far, up to %u in all within the %llu MB budget\n", each / 1024.0,
                    atomic_load(&job->max_warmed), (unsigned long long)(memory_budget >> 20));
            }
            atomic_store(&g_warm_bg, true), atomic_store(&g_stall_bg, true);  // (before the game's first draw: draw_ takes warm_lock to add pipelines)
            atomic_store(&job->bg, true);
            for (int i = 0; i < started; i++) SDL_DetachThread(th[i]);
            if (atomic_load(&job->running) == 0 && !atomic_exchange(&job->cleaned, true))  // (all ended just now)
                warm_bg_done(job);  // (frees the list itself: background stays true, nothing freed below)
        }
    }
    for (; build && nthreads <= 1 && attempted < h.count; attempted++) {
        uint32_t index = order ? order[attempted] : attempted < recent ? h.count - recent + attempted : attempted - recent;
        const PipeRecipe *r = &recipes[index];
        // Driver allocations for libraries can be much larger than the recipe file. Keep startup bounded.
        if (attempted && attempted % 16 == 0 &&
            (plat_private_bytes() > memory + memory_budget || plat_now_ns() - t0 > time_budget)) break;
        uint64_t hash = pipe_recipe_hash(r);
        if (!r->spv[1]) { compute += prewarm_compute(r, hash); continue; }
        warmed += warm_graphics_pipeline(r, hash, use_libraries);
    }
    if (!background) free(order), free(recipes);  // (else the background warm-up's, freed when it ends)
    atomic_store(&stat_compiles, 0);
    atomic_store(&stat_links, 0);
    if (build)
        LOG("[vk] prewarmed %u graphics and %u compute pipelines (%u attempted of %u recorded) in %.2f s\n",
            warmed, compute, attempted, h.count, (plat_now_ns() - t0) / 1e9);
    else
        LOG("[vk] kept %u pipeline recipes for the next normal start\n", h.count);
}

// (CTOAD_HUGE_AHEAD=1, tests) what a draw of a huge program costs: a link with one RGBA8 target, as a draw would
static void huge_link_test(Prog *p) {
    if (!g_vk.gpl || !p->lib_fs || !p->lib_pr[1]) return;
    Pipe tp = {.k = {.prog = p, .ncolor = 1, .samples = 1, .poly_fill = 1, .topo_class = 2}};
    tp.k.color[0] = VK_FORMAT_R8G8B8A8_UNORM;
    tp.k.write_mask[0] = 0xF;
    vk_render_lock();  // (the interface parts' tables are the render thread's)
    uint64_t t0 = plat_now_ns();
    bool ok = link_pipeline(&tp);
    LOG("[shader] huge program fs=%llx: test link %s in %.1f ms (ram %llu MB)\n", (unsigned long long)p->code[1],
        ok ? "done" : "failed", (plat_now_ns() - t0) / 1e6, (unsigned long long)(plat_private_bytes() >> 20));
    vk_render_unlock();
}

// ================================================================== feedback snapshots (renderer.m resolve_feedback)
static NvnTexture *feedback_tex[4];
static VkImageView feedback_view[4];
static int feedback_type[4];  // (TEXTYPE_* of the view: 2D, or a 3D / cube level range - arrival_mip_views)
static int nfeedback;
static uint64_t g_cur_fs_hash;
#ifdef _WIN32
#endif
static NvnTexture *snap_tex[8];
static bool snap_ok[8];
static const char *snap_why[8];
static const char *snap_reason = "?";
// (resolve_feedback: the reads that would have had a copy nobody binds - their run, as snap_ok is the copies')
static NvnTexture *unread_tex[8], *unread_now[4];  // (unread_now: this draw's)
static bool unread_ok[8], unread_stale[8];
static int nunread_now;
static void snapshots_invalidate(NvnTexture *t) {
    for (int i = 0; i < 8; i++) if ((!t || snap_tex[i] == t) && snap_ok[i]) { snap_ok[i] = false; snap_why[i] = snap_reason; }
    for (int i = 0; i < 8; i++) if (!t || unread_tex[i] == t) unread_ok[i] = false;
}
// A draw that samples a colour target and writes it too (read-modify-write in one pass) leaves its snapshot in use
// until the game's next barrier or render target change: on the Switch a draw sees earlier draws' writes to a texture
// only after nvnCommandBufferBarrier, so a run of such draws with no barrier between them reads the target as it was
// before the run - one snapshot. The Secret Flower Field after Torkdrift (#136): ~230 effect draws a frame (one
// program, fs 0x727530c500 in 1.4.1) sample colour target 2 of the 4-target scene pass and write it, with no barrier
// between them; each made a new full-size snapshot, with a pass split and a full barrier - 236 copies and 314 passes
// a frame (now 4 and 82), a 2060 SUPER at 98% and ~40 FPS. Any other write still ends the snapshot at once.
// CTOAD_SNAP_PER_DRAW=1: a new snapshot for every such draw, as before.
static bool snap_stale[8];
static void snapshots_mark_stale(NvnTexture *t) {
    for (int i = 0; i < 8; i++) if (snap_tex[i] == t && snap_ok[i]) snap_stale[i] = true;
    for (int i = 0; i < 8; i++) if (unread_tex[i] == t && unread_ok[i]) unread_stale[i] = true;
}
static void snapshots_settle(const char *why) {
    for (int i = 0; i < 8; i++)
        if (snap_stale[i]) { snap_stale[i] = false; if (snap_ok[i]) { snap_ok[i] = false; snap_why[i] = why; } }
    for (int i = 0; i < 8; i++)
        if (unread_stale[i]) unread_stale[i] = unread_ok[i] = false;
}

typedef struct { NvnTexture *key; TexBackend copy; } Snap;
static Snap snaps[16];
static int nsnaps;

// A bound texture handle the draw can use. NVN's handle 0 is a real one - texture 0 with sampler 0 of the bound pools -
// but here 0 was "nothing bound": the game's own textures start after the 256 reserved descriptors (objects.c's device
// integers), so its pools never hold a texture at 0 and its draws keep exactly that. Other code's pools can (an ImGui font as
// texture 0 with sampler 0: without this every glyph sampled nothing).
static inline bool tex_handle_live(uint64_t h) {
    return h || (st.tpool && st.tpool->count > 0 && ((const NvnTexEntry *)st.tpool->entries)[0].tex);
}
static NvnTexture *shader_texture_object(int stage, ShaderTexture *st_) {
    int slot = ((int)st_->handle_offset - 0x20) / 8;
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
    uint32_t tic = h & 0xFFFFF;
    if (!tex_handle_live(h) || !st.tpool || tic >= (uint32_t)st.tpool->count) return NULL;
    return ((NvnTexEntry *)st.tpool->entries)[tic].tex;
}

// Survey the pre-HUD scene inputs without readback, jitter, or altering the frame.
static void dlss_probe_scene(ShaderInfo *fs) {
    static int enabled = -1;
    static uint64_t next_frame;
    if (enabled < 0) {
        const char *probe = getenv("CTOAD_DLSS_PROBE");
        enabled = probe && !strcmp(probe, "1");
    }
    bool upscale = false, occlusion = false;
#ifndef __APPLE__  // (the temporal upscalers: every Vulkan build)
    upscale = vk_temporal_enabled();
    occlusion = vk_gtao_enabled();
#endif
    if (!enabled && !upscale && !occlusion) return;
    uint64_t frame = renderer_present_count();
    if (!upscale && !occlusion && frame < next_frame) return;
    NvnTexture *target = st.rt.color[0];
    const TexBackend *color = NULL, *depth = NULL;
    NvnTexture *color_t = NULL, *depth_t = NULL;
    for (int i = 0; i < fs->ntex; i++) {
        NvnTexture *t = shader_texture_object(1, &fs->tex[i]);
        const TexBackend *b = t ? t->backend : NULL;
        if (!b || !b->image) continue;
        if (t->width < target->width * 3u || t->height < target->height * 3u) continue;
        if (b->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32) color = b, color_t = t;
        if (b->format == VK_FORMAT_D32_SFLOAT) depth = b, depth_t = t;
    }
    if (!color || !depth || color->width != depth->width || color->height != depth->height) return;
#ifndef __APPLE__  // (the temporal upscalers: every Vulkan build)
    // (ambient occlusion first: the upscalers' depth copy below is unaffected, their colour input comes later)
    if (occlusion) vk_gtao_apply(color_t, depth_t, frame * 2 + g_interp_replaying);  // (an in-between frame too)
    if (upscale) vk_dlss_capture_depth(depth, frame);
#endif
    if (!enabled || frame < next_frame) return;
    next_frame = frame + 120;
    LOG("[dlss] frame %llu bloom candidate fs %016llx: %ux%u HDR color + D32 depth -> %ux%u guest bloom\n",
        (unsigned long long)frame, (unsigned long long)g_cur_fs_hash, color->width, color->height,
        target->width, target->height);
}

static bool is_attachment(NvnTexture *t) {
    if (!t) return false;
    if (t == st.rt.depth) return true;
    for (int i = 0; i < st.rt.ncolor; i++) if (t == st.rt.color[i]) return true;
    return false;
}

static TexBackend *snapshot_image(NvnTexture *t, TexBackend *src, uint32_t levels) {
    Snap *s = NULL;
    for (int i = 0; i < nsnaps; i++) if (snaps[i].key == t) s = &snaps[i];
    if (!s) {
        if (nsnaps == 16) { static int rr; s = &snaps[rr++ & 15]; } else s = &snaps[nsnaps++];
        s->key = t;
    }
    TexBackend *d = &s->copy;
    if (d->image && (d->width != src->width || d->height != src->height || d->format != src->format || d->levels != levels)) {
        vk_views_forget(d);  // (resolution change)
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = src->format,
                                .extent = {src->width, src->height, 1}, .mipLevels = levels, .arrayLayers = 1,
                                .samples = (VkSampleCountFlagBits)src->samples, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = src->format; d->width = src->width; d->height = src->height; d->depth = 1; d->layers = 1; d->levels = levels;
        d->samples = src->samples; d->aspect = src->aspect; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

// (debug frames) a depth image's depth values as a greyscale PGM, stretched over its own min..max
static void debug_save_depth(TexBackend *b, const char *path) {
    if (!b || !b->image || !(b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) || b->format != VK_FORMAT_D32_SFLOAT_S8_UINT) return;
    uint64_t n = (uint64_t)b->width * b->height;
    VkSpan out = vk_readback(n * 4);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
                           .imageExtent = {b->width, b->height, 1}};
    vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    const float *d = out.ptr;
    float lo = 1e30f, hi = -1e30f;
    for (uint64_t i = 0; i < n; i++) { if (d[i] < lo) lo = d[i]; if (d[i] > hi) hi = d[i]; }
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P5 %u %u 255\n", b->width, b->height);
    for (uint64_t i = 0; i < n; i++) fputc(hi > lo ? (int)((d[i] - lo) / (hi - lo) * 255.0f) : 0, f);
    fclose(f);
    LOG("[vk] saved %s (%ux%u depth %.6f..%.6f)\n", path, b->width, b->height, lo, hi);
}

// (debug) CTOAD_COPY_TRACE=<frame>: draws' attachments / sampled textures, copies and snapshots of that frame ("[ct]")
static bool ct_on(void) {
    static const char *e = (const char *)1;
    if (e == (const char *)1) e = getenv("CTOAD_COPY_TRACE");
    if (!e) return false;
    static uint64_t memo_f = ~0ull;
    static bool memo;
    uint64_t f = renderer_present_count();
    if (f == memo_f) return memo;
    memo_f = f;
    memo = false;
    for (const char *p = e; *p;) {
        if ((uint64_t)strtoll(p, (char **)&p, 10) == f) { memo = true; break; }
        if (*p == ',') p++; else break;
    }
    if (memo) LOG("[ct] ===== frame %llu\n", (unsigned long long)f);
    return memo;
}
static void ct_draw(Prog *pr, const char *what) {
    LOG("[ct] %s fs %016llx rt", what, (unsigned long long)g_cur_fs_hash);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) LOG(" c%d=%p/%#x", i, (void *)st.rt.color[i], st.rt.color[i]->format);
    if (st.rt.depth) LOG(" d=%p/%#x%s", (void *)st.rt.depth, st.rt.depth->format, st.ds[0] && st.ds[1] ? "W" : "");
    LOG(" cm %08x vp %.0f %.0f %.0f %.0f sc %d %d %d %d | tex", st.channel_mask, st.viewport[0][0], st.viewport[0][1], st.viewport[0][2],
        st.viewport[0][3], st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < (infos[sg] ? infos[sg]->ntex : 0); i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (t) LOG(" %s%p/%#x", sg ? "" : "v:", (void *)t, t->format);
        }
    LOG("\n");
}

// ================================================================== copy elision (depth copies)
// The game copies its main depth buffer whole, every frame, into textures that are then only sampled while the
// source keeps its depth (the water / transparency depth input), or that get their depth cleared right away
// (stencil kept). At 3x internal resolution each such copy is ~0.15 ms of pure bandwidth. Instead of copying, the
// destination becomes an alias: sampling it (and copying from it) reads the source's image. The alias ends before
// anything changes either side:
//   - the source is about to be overwritten whole (both aspects cleared): the two images swap - the destination
//     keeps the contents without a copy, the source is cleared in the destination's old image;
//   - the destination is about to be overwritten in some aspects (its depth cleared): only the other aspects are
//     copied (stencil, a quarter of the bytes);
//   - anything else (a draw writing depth / stencil, a partial clear, a copy or upload into either, the
//     destination bound as an attachment, a texture freed or reallocated): the real copy is made first.
// Only same-size, same-format, single-level, single-sample depth/stencil images, whole-image copies.
// CTOAD_VK_COPY_OPT=0: always copy (the old behaviour).
typedef struct { NvnTexture *src, *dst; VkImage simg, dimg; } CopyAlias;
extern uint32_t vk_view_gen;
static CopyAlias aliases[8];
static int naliases;
static uint64_t stat_alias_made, stat_alias_renamed, stat_alias_partial, stat_alias_copied;

static int copy_opt(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CTOAD_VK_COPY_OPT"); on = e && *e ? atoi(e) : 1; }
    return on;
}

// still valid: both textures keep the images the alias was made with (a resolution change reallocates them)
static bool alias_valid(const CopyAlias *a) {
    const TexBackend *s = a->src->backend, *d = a->dst->backend;
    return s && d && s->image == a->simg && d->image == a->dimg;
}

static void alias_drop(int i) {
    aliases[i] = aliases[--naliases];
    vk_view_gen++;  // (exec.c's per-frame view memo: the destination's views change)
}

// the real copy of the aspects asked for, into the destination's own image
static void alias_copy(CopyAlias *a, VkImageAspectFlags aspects, const char *why) {
    TexBackend *s = a->src->backend, *d = a->dst->backend;
    aspects &= d->aspect;
    if (!aspects) return;
    vk_end_pass();
    st.rt_dirty = true;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    gp_mark(cb, "copy texture (deferred, %s%s) %ux%u", why, aspects == d->aspect ? "" : ", stencil only", a->dst->width, a->dst->height);
    VkImageCopy c = {.srcSubresource = {aspects, 0, 0, 1}, .dstSubresource = {aspects, 0, 0, 1}, .extent = {d->width, d->height, 1}};
    vkCmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    if (aspects == d->aspect) stat_alias_copied++; else stat_alias_partial++;
    if (ct_on()) LOG("[ct] alias copy %p -> %p aspects %#x (%s)\n", (void *)a->src, (void *)a->dst, aspects, why);
}

// t is about to be written; full: the aspects of it the write overwrites whole (0: unknown / partial)
static void alias_before_write(NvnTexture *t, VkImageAspectFlags full, const char *why) {
    if (!naliases || !t) return;
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (!alias_valid(a)) { alias_drop(i); continue; }
        if (a->dst != t) continue;
        // (CTOAD_VK_COPY_OPT=2: all aspects even then - for comparing the stencil-only copy's cost)
        alias_copy(a, ((TexBackend *)t->backend)->aspect & (copy_opt() == 2 ? ~0u : ~full), why);
        alias_drop(i);
    }
    NvnTexture *heir = NULL;  // t overwritten whole: one destination can take its image instead of a copy
    if (t->backend && (((TexBackend *)t->backend)->aspect & ~full) == 0)
        for (int i = 0; i < naliases && !heir; i++) if (aliases[i].src == t) heir = aliases[i].dst;
    for (int i = naliases - 1; i >= 0; i--) {
        CopyAlias *a = &aliases[i];
        if (a->src != t || a->dst == heir) continue;
        alias_copy(a, ((TexBackend *)a->dst->backend)->aspect, why);
        alias_drop(i);
    }
    int rename = -1;
    for (int i = 0; i < naliases; i++) if (heir && aliases[i].src == t && aliases[i].dst == heir) rename = i;
    if (rename >= 0) {
        CopyAlias *a = &aliases[rename];
        TexBackend *s = a->src->backend, *d = a->dst->backend;
        vk_end_pass();
        st.rt_dirty = true;
        VkImage im = s->image; s->image = d->image; d->image = im;
        VmaAllocation m = s->mem; s->mem = d->mem; d->mem = m;
        vk_views_forget(s);
        vk_views_forget(d);
        stat_alias_renamed++;
        if (ct_on()) LOG("[ct] alias rename %p -> %p (%s)\n", (void *)a->src, (void *)a->dst, why);
        alias_drop(rename);
    }
}

// the texture whose image holds t's contents (t itself unless it is an alias)
static NvnTexture *alias_read(NvnTexture *t) {
    for (int i = 0; i < naliases; i++)
        if (aliases[i].dst == t) {
            if (alias_valid(&aliases[i])) return aliases[i].src;
            alias_drop(i);
            return t;
        }
    return t;
}

// copy_texture: a whole-image copy that can be an alias instead (true: done)
static bool alias_make(NvnTexture *src, NvnTexture *dst, TexBackend *s, TexBackend *d) {
    if (!copy_opt() || src == dst) return false;
    if (!(s->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) return false;
    if (s->format != d->format || s->width != d->width || s->height != d->height || s->aspect != d->aspect || s->levels != 1 ||
        d->levels != 1 || s->layers != 1 || d->layers != 1 || s->depth != 1 || d->depth != 1 || s->samples != 1 || d->samples != 1 ||
        s->base_type != d->base_type || s->presented || d->presented || !s->image || !d->image || !s->gpu_owned || !d->gpu_owned)
        return false;
    // the destination's previous contents (or alias) are replaced whole; a destination that is itself the source of
    // aliases gets those resolved first
    alias_before_write(dst, d->aspect, "copy dst");
    src = alias_read(src);  // (a copy of an alias: of its source)
    s = src->backend;
    if (src == dst) return true;  // (copied back onto itself)
    if (naliases == (int)(sizeof aliases / sizeof aliases[0])) return false;
    aliases[naliases++] = (CopyAlias){src, dst, s->image, d->image};
    vk_view_gen++;
    stat_alias_made++;
    return true;
}

// textures.c: t is being freed - an alias source hands its contents over first
void vk_alias_texture_destroyed(NvnTexture *t) {
    if (naliases) alias_before_write(t, 0, "freed");
}
void vk_alias_reset(void) { naliases = 0; }  // (reboot: every texture goes)

// (renderer_stats, once per stats interval) copies made aliases / renamed / partly or fully copied later
void vk_alias_stats(void) {
    static int n;
    if (!stat_alias_made || (n++ > 5 && n % 30)) return;
    LOG("[vk] copy alias: %llu made, %llu renamed, %llu stencil-only, %llu copied later (live %d)\n",
        (unsigned long long)stat_alias_made, (unsigned long long)stat_alias_renamed, (unsigned long long)stat_alias_partial,
        (unsigned long long)stat_alias_copied, naliases);
    stat_alias_made = stat_alias_renamed = stat_alias_partial = stat_alias_copied = 0;
}

// draws: attachments written (or a destination bound at all) end the aliases involved
static void alias_draw_check(void) {
    if (!naliases) return;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i]) alias_before_write(st.rt.color[i], 0, "color target");
    NvnTexture *d = st.rt.depth;
    if (!d) return;
    bool writes = (st.ds[0] && st.ds[1]) || (st.ds[3] && ((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF));
    bool is_dst = false;
    for (int i = 0; i < naliases; i++) is_dst |= aliases[i].dst == d;
    if (writes || is_dst) alias_before_write(d, 0, writes ? "depth write" : "dst bound");
}

// A texture sampled while it is a render target, at levels / layers the target's view doesn't cover: no feedback loop
// (an attachment view is one level and one layer: vk_view), so the sampled view reads it as it is. The game's
// environment / lighting setup at a stage's first frame renders each level of a target from the one above it (and
// each cube face): every such draw used to make a copy of level 0 / layer 0 - hundreds of copies (Windows: ~8 ms of
// that ~50 ms frame) - and read the wrong level from it. CTOAD_FEEDBACK_SAME_LEVEL=1: copy as before.
static bool views_overlap(TexBackend *b, const NvnTextureView *rv, bool has_rv, const NvnTexEntry *en) {
    uint32_t rl = has_rv && (rv->setmask & 1) ? rv->base_level : 0, ry = has_rv && (rv->setmask & 2) ? rv->min_layer : 0;
    const NvnTextureView *v = en && en->has_view ? &en->view : NULL;
    uint32_t lv0 = v && (v->setmask & 1) ? v->base_level : 0;
    uint32_t nlv = v && (v->setmask & 1) && v->num_levels ? v->num_levels : b->levels - (lv0 < b->levels ? lv0 : 0);
    uint32_t ly0 = v && (v->setmask & 2) ? v->min_layer : 0;
    uint32_t nly = v && (v->setmask & 2) && v->num_layers ? v->num_layers : b->layers - (ly0 < b->layers ? ly0 : 0);
    if (b->base_type == VK_IMAGE_VIEW_TYPE_3D) ry = ly0 = 0, nly = 1;  // (3D: depth slices aren't layers - same level overlaps)
    if (rl >= b->levels) rl = b->levels - 1;
    if (ry >= b->layers) ry = b->layers - 1;
    return rl >= lv0 && rl < lv0 + nlv && ry >= ly0 && ry < ly0 + nly;
}
// "Faster arrival" / arrival_mip_views (settings.ini), CTOAD_ARRIVAL_MIP_VIEWS=0: off (see resolve_feedback)
static bool arrival_mip_views(void) {
    static int env = -2;
    if (env == -2) { const char *e = getenv("CTOAD_ARRIVAL_MIP_VIEWS"); env = e ? atoi(e) != 0 : -1; }
    return env >= 0 ? env : g_settings.fast_arrival && g_settings.arrival_mip_views;
}
static bool feedback_disjoint(NvnTexture *t, const NvnTexEntry *en) {
    static int same = -1;
    if (same < 0) { const char *e = getenv("CTOAD_FEEDBACK_SAME_LEVEL"); same = e && atoi(e) != 0; }
    if (same || g_dbg_exp == 6 || !en || !en->has_view) return false;  // (no view: all levels and layers - level 0 included)
    TexBackend *b = vk_tex(t, true);
    if (!b || !b->image) return false;
    if (t == st.rt.depth && views_overlap(b, &st.rt.dview, st.rt.has_dview, en)) return false;
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] == t && views_overlap(b, &st.rt.cview[i], st.rt.has_cview[i], en)) return false;
    return true;
}
static const NvnTexEntry *shader_texture_entry(int stage, ShaderTexture *st_) {
    int slot = ((int)st_->handle_offset - 0x20) / 8;
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
    uint32_t tic = h & 0xFFFFF;
    if (!tex_handle_live(h) || !st.tpool || tic >= (uint32_t)st.tpool->count) return NULL;
    return &((NvnTexEntry *)st.tpool->entries)[tic];
}

static void resolve_feedback(Prog *pr) {
    nfeedback = 0;
    nunread_now = 0;
    static int off = -1;
    if (off < 0) off = getenv("CTOAD_NO_FEEDBACK") != NULL;
    if (off || g_dbg_exp == 1) return;
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < infos[sg]->ntex; i++) {
            NvnTexture *t = shader_texture_object(sg, &infos[sg]->tex[i]);
            if (!is_attachment(t)) continue;
            if (feedback_disjoint(t, shader_texture_entry(sg, &infos[sg]->tex[i]))) {
                // (the level read was written by an earlier pass: its writes before this draw's reads, once a pass -
                // as the copy did, without the copy)
                if (!fb_disjoint_barrier) {
                    if (in_pass) { vk_end_pass(); st.rt_dirty = true; }
                    vk_full_barrier(vk_cmd());
                    fb_disjoint_barrier = true;
                }
                stat_feedback_disjoint++;
                continue;
            }
            bool have = false;
            for (int k = 0; k < nfeedback; k++) have |= feedback_tex[k] == t;
            if (have || nfeedback == 4) continue;
            // Mip chains: the game's blur / bloom / reduction chains render level N of a 2D target while sampling the
            // whole texture for level N - 1 (textureLod or a clamped sampler) - several draws every frame, and hundreds
            // at a stage's first frame. Such a draw reads a view of levels 0 .. N - 1 now: the level being written is
            // outside it (no feedback loop, no copy), and level numbers keep their meaning (base level 0). It used to
            // get a copy of level 0 alone - extra GPU work for each draw, and the level read was level 0's.
            // CTOAD_FEEDBACK_SAME_LEVEL=1: copy as before.
            {
                static int same = -1;
                if (same < 0) { const char *e = getenv("CTOAD_FEEDBACK_SAME_LEVEL"); same = e && atoi(e) != 0; }
                int ci = -1;
                for (int k = 0; k < st.rt.ncolor; k++) if (st.rt.color[k] == t) ci = k;
                uint32_t rl = ci >= 0 && st.rt.has_cview[ci] && (st.rt.cview[ci].setmask & 1) ? st.rt.cview[ci].base_level : 0;
                TexBackend *b = ci >= 0 && rl ? vk_tex(t, true) : NULL;
                const NvnTexEntry *en = b ? shader_texture_entry(sg, &infos[sg]->tex[i]) : NULL;
                // The same for a 3D texture (one depth slice of level N written: the game's lighting volume, 32x32x32
                // with 6 levels, ~870 draws as a kingdom appears) and a cube map (one face of level N: ~80) - each got
                // a copy of level 0, slice / face 0 before, ~4 ms of that frame's GPU time and the wrong level read
                // (settings "Faster arrival", arrival_mip_views; CTOAD_ARRIVAL_MIP_VIEWS=0: off)
                int ttype = infos[sg]->tex[i].type;
                bool shape_ok = (b && b->base_type == VK_IMAGE_VIEW_TYPE_2D && ttype == TEXTYPE_2D) ||
                                (b && arrival_mip_views() &&
                                 ((b->base_type == VK_IMAGE_VIEW_TYPE_3D && ttype == TEXTYPE_3D) ||
                                  (b->base_type == VK_IMAGE_VIEW_TYPE_CUBE && ttype == TEXTYPE_CUBE)));
                if (!same && g_dbg_exp != 6 && b && b->image && t != st.rt.depth && rl < b->levels && shape_ok && en) {
                    NvnTextureView v;
                    if (en->has_view) v = en->view; else memset(&v, 0, sizeof v);
                    uint32_t lv0 = (v.setmask & 1) ? v.base_level : 0;
                    // (the way up a chain: level N written, the sampler clamped to levels past it - agl's glare adds
                    // level N + 1 into level N. Levels 0 .. N - 1 would clamp that read to level N - 1, a larger and
                    // sharper level: the glow's widest levels never reached it, and its edges showed as steps around
                    // the sun, clouds and bright objects. Such a draw gets the copy below, every level in its place.)
                    bool reads_past = false;
                    {
                        int slot = ((int)infos[sg]->tex[i].handle_offset - 0x20) / 8;
                        uint64_t h = slot >= 0 && slot < 32 ? st.tex[sg][slot] : 0;
                        uint32_t tsc = (uint32_t)(h >> 20) & 0xFFF;
                        if (tex_handle_live(h) && st.spool && tsc < (uint32_t)st.spool->count) {
                            const NvnSamplerDesc *sd = &((const NvnSamplerDesc *)st.spool->entries)[tsc];
                            static int past = -1;
                            if (past < 0) { const char *e = getenv("CTOAD_FEEDBACK_ALL_LEVELS"); past = !e || atoi(e) != 0; }
                            reads_past = past && !(v.setmask & 1) && sd->lod_min > (float)rl - 0.5f;
                        }
                    }
                    if (lv0 < rl && !reads_past) {
                        // (arrival_barriers) the levels read were made visible by the chain's barrier and only passes
                        // into this level came after: none now, and none at the pass's start
                        bool plain = !pr->vi->uses_gmem_store && !pr->fi->uses_gmem_store && !pr->fi->nimages && !pr->vi->nimages;
                        if (arrival_barriers() && plain && chain_valid && chain_t == t && chain_level == rl) {
                            chain_skip_barrier = true;
                        } else if (!fb_disjoint_barrier) {  // (level N - 1 was written by an earlier pass: visible to this draw)
                            if (in_pass) { vk_end_pass(); st.rt_dirty = true; }
                            chain_guard++;
                            vk_full_barrier(vk_cmd());
                            chain_guard--;
                            fb_disjoint_barrier = true;
                            // (everything before is visible now: a chain on this image's level starts, and the pass
                            // that follows needs no second barrier)
                            if (plain) chain_valid = true, chain_t = t, chain_level = rl, chain_skip_barrier = true;
                        }
                        v.setmask |= 1, v.base_level = (uint16_t)lv0, v.num_levels = (uint16_t)(rl - lv0);
                        feedback_tex[nfeedback] = t;
                        feedback_type[nfeedback] = ttype;
                        feedback_view[nfeedback++] = vk_view(naliases ? alias_read(t) : t, &v, true, false, ttype);
                        stat_feedback_disjoint++;
                        continue;
                    }
                }
            }
            // Direct depth reads: the bound depth buffer sampled by a draw that writes neither depth nor stencil (soft
            // particles, fog, decals) is read in place - Vulkan allows sampling an attachment that nothing in its
            // rendering instance writes - instead of a copy (on a handheld PC at 7 W ~15 copies a frame, 1.3 ms of GPU
            // time, each also splitting the pass). The pass ends first if it wrote depth already (with a barrier), and
            // a later draw writing depth ends it again (draw). CTOAD_DEPTH_FEEDBACK_COPY=1: always copy, as before.
            static int copy_depth = -1;
            if (copy_depth < 0) { const char *e = getenv("CTOAD_DEPTH_FEEDBACK_COPY"); copy_depth = e && atoi(e) != 0; }
            bool writes_ds = (st.ds[0] && st.ds[1]) || (st.ds[3] && ((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF));
            if (!copy_depth && g_dbg_exp != 5 && t == st.rt.depth && !writes_ds) {
                TexBackend *src = vk_tex(t, true);
                if (in_pass && pass_depth_written) {
                    vk_end_pass();
                    vk_full_barrier(vk_cmd());  // (its depth writes before the fragment shader reads)
                    st.rt_dirty = true;
                }
                pass_depth_sampled = true;
                stat_depth_direct++;
                static const VkComponentMapping idm = {0};
                feedback_type[nfeedback] = TEXTYPE_2D;
                feedback_tex[nfeedback] = t;
                feedback_view[nfeedback++] = vk_image_view(src, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, 1, 0, 1, idm, VK_IMAGE_ASPECT_DEPTH_BIT);
                continue;
            }
            static int nosnap = -1;
            if (nosnap < 0) nosnap = getenv("CTOAD_NO_SNAPSHOT_REUSE") != NULL;
            int si = -1;
            for (int k = 0; k < 8; k++) if (snap_tex[k] == t) si = k;
            bool self_write = t == st.rt.depth && st.ds[0] && st.ds[1];
            TexBackend *src = vk_tex(t, true);
            Snap *existing = NULL;
            for (int k = 0; k < nsnaps; k++) if (snaps[k].key == t && snaps[k].copy.image) existing = &snaps[k];
            VkImageAspectFlags sa = src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : src->aspect;
            static const VkComponentMapping id = {0};
            // Every level of a 2D colour mip chain, each at its own level number: the game's glare chain (agl's 100x56
            // target with 5 levels) adds level N + 1 into level N on the way up - written level N, sampled with the
            // sampler clamped to level N + 1. A copy of level 0 alone made each step add the unblurred 100x56 image
            // instead (the sampler's level clamped to the copy's one level): the glow around the sun, clouds and bright
            // objects came out as stacked blocks instead of a smooth falloff. CTOAD_FEEDBACK_ALL_LEVELS=0: level 0 only.
            static int all_levels = -1;
            if (all_levels < 0) { const char *e = getenv("CTOAD_FEEDBACK_ALL_LEVELS"); all_levels = !e || atoi(e) != 0; }
            uint32_t snap_levels = all_levels && src->levels > 1 && src->layers == 1 && src->samples <= 1 &&
                                   src->base_type == VK_IMAGE_VIEW_TYPE_2D && !(src->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT) &&
                                   infos[sg]->tex[i].type == TEXTYPE_2D ? src->levels : 1;
            if (!nosnap && g_dbg_exp != 3 && si >= 0 && (snap_ok[si] || self_write) && existing && existing->copy.levels == snap_levels) {
                feedback_type[nfeedback] = TEXTYPE_2D;
                feedback_tex[nfeedback] = t;
                feedback_view[nfeedback++] = vk_image_view(&existing->copy, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, snap_levels, 0, 1, id, sa);
                continue;
            }
            // (a snapshot is a 2D image: a draw that samples the texture as 3D or cube never binds it - see the texture
            // binding - so it was GPU work for nothing, with its pass split and a full barrier; arrival_mip_views)
            {
                int tt = infos[sg]->tex[i].type;
                if (arrival_mip_views() && tt != TEXTYPE_2D && tt != TEXTYPE_2D_ARRAY) continue;
            }
            // Copies nothing reads (1.1.0, owner 2026-12-11): a snapshot is bound only for a texture read as 2D (or a
            // 2D array: the texture binding). A colour target of the draw's own pass read otherwise - the level's
            // surface effects reading a G-buffer target they write, ~35 a frame, "read as" 1D - kept the target
            // itself, so its full-size copy was GPU work for nothing: on an integrated GPU (Intel Arc, Arrow Lake) half
            // of its frame time at 1080p. What the draw gets is unchanged: the pass ends and a barrier makes the
            // earlier draws' writes visible, as before the copy. CTOAD_FEEDBACK_COPY=1: the copy, as before.
            {
                static int copy = -1;
                if (copy < 0) { const char *e = getenv("CTOAD_FEEDBACK_COPY"); copy = e && atoi(e) != 0; }
                int tt = infos[sg]->tex[i].type;
                if (!copy && tt != TEXTYPE_2D && tt != TEXTYPE_2D_ARRAY) {
                    // (and as the copy did: a run of such reads with no write between them in one pass - the copy
                    // reused, no pass end; snapshots_invalidate ends the run)
                    int ui = -1;
                    for (int k = 0; k < 8; k++) if (unread_tex[k] == t) ui = k;
                    if (nunread_now < 4) unread_now[nunread_now++] = t;  // (its writes: a run, as a copy's - draw_)
                    if (ui >= 0 && (unread_ok[ui] || self_write)) continue;
                    if (in_pass) { vk_end_pass(); st.rt_dirty = true; }
                    vk_full_barrier(vk_cmd());
                    stat_color_direct++;
                    if (ui < 0) { static int rr2; ui = rr2++ & 7; unread_tex[ui] = t; }
                    unread_ok[ui] = true;
                    unread_stale[ui] = false;
                    continue;
                }
            }
            stat_feedback_copies++;
            {   // CTOAD_LOG_FEEDBACK=<n>: the first n copies - the target and the sampled view (levels / layers)
                static long nlog = -1;
                if (nlog < 0) nlog = getenv("CTOAD_LOG_FEEDBACK") ? atol(getenv("CTOAD_LOG_FEEDBACK")) : 0;
                if (nlog > 0) {
                    nlog--;
                    const NvnTexEntry *en = shader_texture_entry(sg, &infos[sg]->tex[i]);
                    int ci = -1;
                    for (int k = 0; k < st.rt.ncolor; k++) if (st.rt.color[k] == t) ci = k;
                    const NvnTextureView *rv = ci >= 0 ? &st.rt.cview[ci] : &st.rt.dview;
                    bool hrv = ci >= 0 ? st.rt.has_cview[ci] : st.rt.has_dview;
                    LOG("[feedback] %ux%u levels %u layers %u type %d (read as %d) fmt %d | target %s level %u layer %u (mask %u) | sampled view %s mask %u level %u+%u layer %u+%u\n",
                        src->width, src->height, src->levels, src->layers, (int)src->base_type, infos[sg]->tex[i].type, (int)src->format,
                        ci >= 0 ? "color" : "depth", hrv && (rv->setmask & 1) ? rv->base_level : 0, hrv && (rv->setmask & 2) ? rv->min_layer : 0,
                        hrv ? rv->setmask : 0, en && en->has_view ? "yes" : "no", en && en->has_view ? en->view.setmask : 0,
                        en && en->has_view ? en->view.base_level : 0, en && en->has_view ? en->view.num_levels : 0,
                        en && en->has_view ? en->view.min_layer : 0, en && en->has_view ? en->view.num_layers : 0);
                }
            }
            if (ct_on()) LOG("[ct] snapshot %p %ux%u (was %s, si %d)\n", (void *)t, src->width, src->height, si >= 0 ? snap_why[si] : "new", si);
            vk_end_pass();
            TexBackend *dst = snapshot_image(t, src, snap_levels);
            VkCommandBuffer cb = vk_cmd();
            vk_full_barrier(cb);
            gp_mark(cb, "feedback snapshot %ux%u fmt %d", src->width, src->height, src->format);
            VkImageCopy rg[16];
            uint32_t nrg = snap_levels < 16 ? snap_levels : 16;
            for (uint32_t l = 0; l < nrg; l++) {
                uint32_t w = src->width >> l, h = src->height >> l;
                rg[l] = (VkImageCopy){.srcSubresource = {src->aspect, l, 0, 1}, .dstSubresource = {src->aspect, l, 0, 1},
                                      .extent = {w ? w : 1, h ? h : 1, 1}};
            }
            vkCmdCopyImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, nrg, rg);
            if (g_debug_frame && (src->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)) {
                static int nd;
                char path[128];
                snprintf(path, sizeof path, "build/fbdepth_%03d_src.pgm", nd);
                debug_save_depth(src, path);
                snprintf(path, sizeof path, "build/fbdepth_%03d_snap.pgm", nd++);
                debug_save_depth(dst, path);
                cb = vk_cmd();
            }
            feedback_type[nfeedback] = TEXTYPE_2D;
            feedback_tex[nfeedback] = t;
            feedback_view[nfeedback++] = vk_image_view(dst, VK_IMAGE_VIEW_TYPE_2D, src->format, 0, nrg, 0, 1, id, sa);
            if (si < 0) { static int rr; si = rr++ & 7; snap_tex[si] = t; }
            snap_ok[si] = true;
            snap_stale[si] = false;
            st.rt_dirty = true;
        }
}

// ================================================================== resource binding
static VkDescriptorBufferInfo ubo_span(VkSpan s, uint64_t size) {
    uint64_t max = g_vk.props.limits.maxUniformBufferRange;
    return (VkDescriptorBufferInfo){s.buf, s.off, size > max ? max : size};
}

// (debug, CTOAD_LOG_GMEM_RANGES=1) which heap MBs the gmem shaders' storage buffers and the in-place vertex reads use
static int gt_on = -1;
static uint8_t gt_sb[4096], gt_vx[4096];
static uint64_t gt_draws, gt_nosb, gt_maxspan, gt_outside;
static void gt_mark(uint8_t *m, uint64_t a, uint64_t sz) {
    if (a < HEAP_BASE || !sz) return;
    for (uint64_t p = (a - HEAP_BASE) >> 20; p <= (a - HEAP_BASE + sz - 1) >> 20 && p < 4096; p++) m[p] = 1;
}
static void gt_sbufs(int stage) {
    if (gt_on < 0) { const char *e = getenv("CTOAD_LOG_GMEM_RANGES"); gt_on = e && atoi(e); }
    if (!gt_on) return;
    uint64_t lo = ~0ull, hi = 0; int n = 0;
    for (int i = 0; i < 16; i++) {
        uint64_t a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size;
        if (!a || !sz) continue;
        if (a < HEAP_BASE || a - HEAP_BASE >= HEAP_MAX) { gt_outside++; continue; }
        gt_mark(gt_sb, a, sz); n++;
        if (a < lo) lo = a;
        if (a + sz > hi) hi = a + sz;
    }
    gt_draws++;
    if (!n) gt_nosb++;
    else if (hi - lo > gt_maxspan) gt_maxspan = hi - lo;
}
void vk_gmem_trace_report(void) {
    if (gt_on <= 0) return;
    char runs[1536]; int k = 0; unsigned nsb = 0, nvx = 0;
    runs[0] = 0;
    for (int p = 0; p < 4096; p++) {
        nsb += gt_sb[p]; nvx += gt_vx[p];
        if (gt_sb[p] && (p == 0 || !gt_sb[p - 1]) && k < (int)sizeof runs - 32) {
            int q = p; while (q + 1 < 4096 && gt_sb[q + 1]) q++;
            k += snprintf(runs + k, sizeof runs - k, " %d-%d", p, q + 1);
        }
    }
    LOG("[gmem-ranges] gmem binds %llu (no sbuf %llu, outside heap %llu), widest draw %llu KB, sbuf MBs %u:%s | in-place vertex MBs %u\n",
        (unsigned long long)gt_draws, (unsigned long long)gt_nosb, (unsigned long long)gt_outside,
        (unsigned long long)(gt_maxspan >> 10), nsb, runs, nvx);
    gt_draws = gt_nosb = gt_outside = gt_maxspan = 0;
    memset(gt_sb, 0, sizeof gt_sb); memset(gt_vx, 0, sizeof gt_vx);
}

uint64_t vk_cq_completed(void);
uint64_t vk_cq_last(void);
static int gwin_state;  // (the windowed heap import: below, gmem_info)
static VkBuffer gwin_buf[6];
static uint64_t gwin_base[6], gwin_size[6];

// Constant buffer k of a stage (renderer.m bind_cbufs), copied into transient memory.
static VkDescriptorBufferInfo cbuf_info(int stage, ShaderInfo *si, int k, uint32_t gx, uint32_t gy, uint32_t gz) {
    static const uint8_t zeros[0x10000];
    if (k == 0) {
        uint32_t drv[0x800 / 4] = {0};
        if (si->uses_gmem) gt_sbufs(stage);
        if (stage == 5) {
            drv[0x200 / 4] = gx; drv[0x204 / 4] = gy; drv[0x208 / 4] = gz;
            for (int i = 0; i < 16; i++) {
                uint32_t *u = &drv[(0x210 + 16 * i) / 4];
                u[0] = (uint32_t)st.ubuf[5][i].addr; u[1] = (uint32_t)(st.ubuf[5][i].addr >> 32); u[2] = (uint32_t)st.ubuf[5][i].size;
                uint32_t *e = &drv[(0x310 + 16 * i) / 4];
                e[0] = (uint32_t)st.sbuf[5][i].addr; e[1] = (uint32_t)(st.sbuf[5][i].addr >> 32); e[2] = (uint32_t)st.sbuf[5][i].size;
            }
        } else {
            uint32_t base = 0x110 + 0x100 * (stage == 1 ? 4 : 0);
            for (int i = 0; i < 16; i++) {
                uint32_t *e = &drv[(base + 16 * i) / 4];
                e[0] = (uint32_t)st.sbuf[stage][i].addr;
                e[1] = (uint32_t)(st.sbuf[stage][i].addr >> 32);
                e[2] = (uint32_t)st.sbuf[stage][i].size;
            }
            // c[0x0][0x610]: the largest point size - a vertex shader writing gl_PointSize clamps to it
            // (min(size, c[0x0][0x610])). Left 0, every point sprite was size 0 and drew nothing: the fluid surfaces'
            // disturbance points (al::FluidSimulateWave::drawPoint) among them, so Cap Kingdom's fog never parted
            // around Mario or rolled (a flat sheet).
            float maxpt = g_vk.props.limits.pointSizeRange[1] > 0 ? g_vk.props.limits.pointSizeRange[1] : 2048.0f;
            memcpy(&drv[0x610 / 4], &maxpt, 4);
        }
        if (gwin_state == 1 && si->uses_gmem && gwin_buf[stage]) {  // (windowed import: addresses within the stage's window)
            uint32_t base = stage == 5 ? 0x310 : 0x110 + 0x100 * (stage == 1 ? 4 : 0);
            for (int i = 0; i < 16; i++) {
                uint64_t a = st.sbuf[stage][i].addr;
                if (a < HEAP_BASE + gwin_base[stage] || a >= HEAP_BASE + gwin_base[stage] + gwin_size[stage]) continue;
                a -= gwin_base[stage];
                uint32_t *e = &drv[(base + 16 * i) / 4];
                e[0] = (uint32_t)a; e[1] = (uint32_t)(a >> 32);
            }
        }
        uint64_t size = si->cbuf_size[0] > sizeof drv ? sizeof drv : (si->cbuf_size[0] ? si->cbuf_size[0] : 256);
        if (size < 0x500 && stage == 5) size = 0x500;
        return ubo_span(copy_dedupe(stage == 5 ? DEDUPE_DRV_C : stage == 1 ? DEDUPE_DRV_F : DEDUPE_DRV_V, drv, size, 256), size);
    }
    if (k == 1) {  // compiler constants stored after the shader code
        NvnShaderStage *ss = &st.program->stages[stage];
        uint64_t size = ss->const_size ? ss->const_size : 16;
        if (size < si->cbuf_size[1]) size = si->cbuf_size[1];
        return ubo_span(guest_copy(ss->code_addr + ss->const_offset, size), size);  // (constant: shared per submission)
    }
    int idx = k - 3;  // cbuf_base
    Range r = (idx >= 0 && idx < 18) ? st.ubuf[stage][idx] : (Range){0, 0};
    uint64_t size = si->cbuf_size[k] ? si->cbuf_size[k] : 256;
    if (!r.addr) return ubo_span(vk_transient_copy(zeros, size, 256), size);
    if ((si->cbuf_dynamic & (1u << k)) && r.size) size = r.size > 0x10000 ? 0x10000 : r.size;
    if (size > r.size && r.size) size = r.size;
    if (size < 16) size = 16;
    // (frame interpolation, runtime/nvn/interp.c: the frame's copy is logged; a replay binds the logged / blended one -
    // compared over the bytes the shader reads)
    uint64_t src = r.addr;
    if (g_interp_log && stage < 2) src = (uint64_t)(uintptr_t)interp_cbuf(stage, k, idx, (const void *)(uintptr_t)r.addr, size, si->cbuf_size[k]);
    // snapshot: later CPU writes must not leak in. Shared by the draws of one submission binding the same range:
    // within a command list nothing writes guest memory (no inline UpdateUniformBuffer: that writes through below
    // and drops the shared copies).
    return ubo_span(guest_copy(src, size), size);
}

// Global memory (shader LDG/STG, maxwell_gmem_base = HEAP_BASE): the guest heap imported as a GPU buffer
// (VK_EXT_external_memory_host), zero-copy like metal.m's g_guest_buffer, so compute results land in guest
// memory. The import pins its pages, so it covers only the heap the game set up (SetHeapSize), made on first use.
// CTOAD_VK_NO_GMEM=1: no import, reads return zero.
static VkBuffer gmem_buf;
static VkDeviceMemory gmem_mem;
static uint64_t gmem_size;
uint64_t vk_gmem_size(void) { return gmem_size; }  // (the stats line)
static bool gmem_placed;  // (also declared above, gw_guard_on)

// Optional real-device check before the heap is handed to the game.
static void placed_heap_check(VkBuffer buf, void *mapped) {
    const char *e=getenv("CTOAD_VK_HEAP_CHECK");
    if (!e || !atoi(e)) return;
    VkCommandPool pool;
    VkCommandPoolCreateInfo pi={.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,.queueFamilyIndex=g_vk.qfam,
        .flags=VK_COMMAND_POOL_CREATE_TRANSIENT_BIT};
    VK_CHECK(vkCreateCommandPool(g_vk.dev,&pi,NULL,&pool));
    VkCommandBuffer cb;
    VkCommandBufferAllocateInfo ca={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,.commandPool=pool,
        .level=VK_COMMAND_BUFFER_LEVEL_PRIMARY,.commandBufferCount=1};
    VK_CHECK(vkAllocateCommandBuffers(g_vk.dev,&ca,&cb));
    VkCommandBufferBeginInfo begin={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_CHECK(vkBeginCommandBuffer(cb,&begin));
    uint32_t *words=mapped;
    for (unsigned i=0;i<4;i++) words[i]=0x13579bdfu+i;
    VkMemoryBarrier2 barrier={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask=VK_PIPELINE_STAGE_2_HOST_BIT,.srcAccessMask=VK_ACCESS_2_HOST_WRITE_BIT,
        .dstStageMask=VK_PIPELINE_STAGE_2_TRANSFER_BIT,.dstAccessMask=VK_ACCESS_2_TRANSFER_READ_BIT};
    VkDependencyInfo dep={.sType=VK_STRUCTURE_TYPE_DEPENDENCY_INFO,.memoryBarrierCount=1,.pMemoryBarriers=&barrier};
    vkCmdPipelineBarrier2(cb,&dep);
    VkBufferCopy copy={.srcOffset=0,.dstOffset=16,.size=16};
    vkCmdCopyBuffer(cb,buf,buf,1,&copy);
    vkCmdFillBuffer(cb,buf,32,16,0x2468ace0u);
    barrier.srcStageMask=VK_PIPELINE_STAGE_2_TRANSFER_BIT; barrier.srcAccessMask=VK_ACCESS_2_TRANSFER_WRITE_BIT;
    barrier.dstStageMask=VK_PIPELINE_STAGE_2_HOST_BIT; barrier.dstAccessMask=VK_ACCESS_2_HOST_READ_BIT;
    vkCmdPipelineBarrier2(cb,&dep);
    VK_CHECK(vkEndCommandBuffer(cb));
    VkFence fence; VkFenceCreateInfo fi={.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK_CHECK(vkCreateFence(g_vk.dev,&fi,NULL,&fence));
    VkCommandBufferSubmitInfo ci={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,.commandBuffer=cb};
    VkSubmitInfo2 si={.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO_2,.commandBufferInfoCount=1,.pCommandBufferInfos=&ci};
    vk_queue_lock(); VkResult result=vkQueueSubmit2(g_vk.queue,1,&si,fence); vk_queue_unlock();
    VK_CHECK(result);
    VK_CHECK(vkWaitForFences(g_vk.dev,1,&fence,VK_TRUE,5000000000ull));
    for (unsigned i=0;i<4;i++)
        if (words[i+4]!=0x13579bdfu+i || words[i+8]!=0x2468ace0u) FATAL("placed heap CPU/GPU coherence check failed\n");
    memset(mapped,0,48);
    vkDestroyFence(g_vk.dev,fence,NULL); vkDestroyCommandPool(g_vk.dev,pool,NULL);
    LOG("[vk] placed heap check: CPU -> GPU copy and GPU -> CPU fill passed\n");
}

// GPU-owned, host-coherent cached memory at the normal guest heap address.
// This avoids a multi-GB userptr validation on every RADV submission while
// preserving CPU/GPU shared memory, including shader stores and fog readback.
bool vk_prepare_placed_heap(void) {
    if (gmem_buf) return gmem_placed;
    if (!g_vk.placed_heap) return false;
    PFN_vkMapMemory2KHR map = (PFN_vkMapMemory2KHR)vkGetDeviceProcAddr(g_vk.dev,"vkMapMemory2KHR");
    PFN_vkUnmapMemory2KHR unmap = (PFN_vkUnmapMemory2KHR)vkGetDeviceProcAddr(g_vk.dev,"vkUnmapMemory2KHR");
    if (!map || !unmap) return false;
    VkBufferCreateInfo bi = {.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,.size=HEAP_MAX,
        .usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT|
               VK_BUFFER_USAGE_VERTEX_BUFFER_BIT|VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    vk_buffer_share(&bi);  // (the compute queue's dispatches use the heap too)
    if (vkCreateBuffer(g_vk.dev,&bi,NULL,&buf) != VK_SUCCESS) return false;
    VkMemoryRequirements req; vkGetBufferMemoryRequirements(g_vk.dev,buf,&req);
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(g_vk.phys,&mp);
    uint32_t type = UINT32_MAX;
    const VkMemoryPropertyFlags needed = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT|
                                        VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    for (uint32_t i=0;i<mp.memoryTypeCount;i++)
        if ((req.memoryTypeBits&(1u<<i)) && (mp.memoryTypes[i].propertyFlags&needed)==needed) {type=i;break;}
    if (type==UINT32_MAX || req.size!=HEAP_MAX) goto fail;
    VkMemoryAllocateInfo ai = {.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.allocationSize=req.size,.memoryTypeIndex=type};
    if (vkAllocateMemory(g_vk.dev,&ai,NULL,&mem)!=VK_SUCCESS || vkBindBufferMemory(g_vk.dev,buf,mem,0)!=VK_SUCCESS) goto fail;
    VkMemoryMapPlacedInfoEXT place = {.sType=VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT,.pPlacedAddress=(void *)(uintptr_t)HEAP_BASE};
    VkMemoryMapInfoKHR mi = {.sType=VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR,.pNext=&place,
        .flags=VK_MEMORY_MAP_PLACED_BIT_EXT,.memory=mem,.size=VK_WHOLE_SIZE};
    void *ptr = NULL;
    if (map(g_vk.dev,&mi,&ptr)!=VK_SUCCESS) goto fail;
    // The extension guarantees the requested address. The heap has not yet
    // been handed to the game, so it can be initialized without a live copy.
    if (ptr!=(void *)(uintptr_t)HEAP_BASE) FATAL("placed heap returned the wrong address\n");
    memset(ptr,0,HEAP_MAX);
    placed_heap_check(buf,ptr);
    gmem_buf=buf; gmem_mem=mem; gmem_size=HEAP_MAX; gmem_placed=true;
#ifdef __linux__
    extern void plat_guest_heap_gpu_owned(bool);
    plat_guest_heap_gpu_owned(true);
#endif
    LOG("[vk] coherent placed guest heap: %llu MB, cached memory type %u\n",(unsigned long long)(HEAP_MAX>>20),type);
    return true;
fail:
    if (buf) vkDestroyBuffer(g_vk.dev,buf,NULL);
    if (mem) vkFreeMemory(g_vk.dev,mem,NULL);
    return false;
}

// The memory type a host import of the heap gets (-1: none)
static int gmem_host_type(void) {
    PFN_vkGetMemoryHostPointerPropertiesEXT props =
        (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetMemoryHostPointerPropertiesEXT");
    VkMemoryHostPointerPropertiesEXT mp = {.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (!props || props(g_vk.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, (void *)(uintptr_t)HEAP_BASE, &mp) != VK_SUCCESS ||
        !mp.memoryTypeBits)
        return -1;
    return __builtin_ctz(mp.memoryTypeBits);
}

// Heap bytes [off, off + size) imported as a GPU buffer (its offset 0 = that heap offset)
static bool gmem_import_range(uint64_t off, uint64_t size, VkBuffer *pbuf, VkDeviceMemory *pmem, uint32_t *ptype) {
    int type = gmem_host_type();
    if (type < 0) return false;
    VkImportMemoryHostPointerInfoEXT imp = {.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                            .pHostPointer = (void *)(uintptr_t)(HEAP_BASE + off)};
    VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = size,
                               .memoryTypeIndex = (uint32_t)type};
    VkDeviceMemory mem;
    if (vkAllocateMemory(g_vk.dev, &ai, NULL, &mem) != VK_SUCCESS) return false;
    VkExternalMemoryBufferCreateInfo eb = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &eb, .size = size,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
    VkBuffer buf;
    vk_buffer_share(&bi);
    if (vkCreateBuffer(g_vk.dev, &bi, NULL, &buf) != VK_SUCCESS) { vkFreeMemory(g_vk.dev, mem, NULL); return false; }
    vkBindBufferMemory(g_vk.dev, buf, mem, 0);
    *pbuf = buf; *pmem = mem; *ptype = (uint32_t)type;
    return true;
}

static bool gmem_import(uint64_t size) {
    VkBuffer buf;
    VkDeviceMemory mem;
    VkMemoryAllocateInfo ai = {0};
    if (!gmem_import_range(0, size, &buf, &mem, &ai.memoryTypeIndex)) return false;
    VkMemoryHostPointerPropertiesEXT mp = {.memoryTypeBits = 1u << ai.memoryTypeIndex};
    if (gmem_buf) {  // the heap grew: the old import may still be in use by submitted work
        vk_wait_seq(submit_seq);
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
    }
    gmem_buf = buf;
    gmem_mem = mem;
    gmem_size = size;
    // (#99: an Intel HD 610 with 8 GB ran out of graphics memory right after this import, with VMA at 352 of its 3223 MB
    // heap - likely the import counted against that same heap. Which heap it went to, so a log can confirm it.)
    VkPhysicalDeviceMemoryProperties pm;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &pm);
    uint32_t heap = pm.memoryTypes[ai.memoryTypeIndex].heapIndex;
    LOG("[vk] guest heap imported for shader global memory: %llu MB (memory type %u of types %#x, heap %u %s of %llu MB)\n",
        (unsigned long long)(size >> 20), ai.memoryTypeIndex, mp.memoryTypeBits, heap,
        pm.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? "gpu" : "sys",
        (unsigned long long)(pm.memoryHeaps[heap].size >> 20));
    return true;
}

static uint64_t gmem_tried;  // heap size the import was last attempted for (gmem_info imports / re-imports)

// Windowed import (#120, #99: 8 GB PCs with integrated graphics). The whole-heap import lands in a memory heap of about
// half the RAM there (Windows' shared GPU memory, ~3.6 GB on an 8 GB laptop): the 3.1-3.2 GB import left nearly nothing,
// and the next allocation failed with "out of graphics memory" ~12 s in. Yet shader global memory is only ever reached
// through the storage buffers the game binds (NVN puts their addresses in the driver constants, cbuf 0, which this
// renderer writes: cbuf_info), and those sit in a few MB of the heap (~3 MB in Cap Kingdom on 1.4.1). With Low GPU memory mode
// on (g_settings.low_gpu_memory, opt-in; off: the whole heap as before), only 16 MB-aligned windows around the bound storage buffers are imported
// (each its own buffer; a new window overlapping or touching others absorbs them), each draw / dispatch binds the window
// holding its buffers, and the addresses in its driver constants are rebased by the window's start: the shader's
// address - HEAP_BASE is then the offset in the window, with no change to the shaders. The windows are the heap's own
// pages: GPU stores land in guest memory as before (guarded writes unchanged). Vertex / index data: the vertex cache
// uploads from the CPU instead of copying from the import; ranges it doesn't cache (GPU-written) are read in place from
// a window. CTOAD_VK_GMEM_WINDOW=1 / 0 forces windows / the whole heap; CTOAD_VK_GMEM_BUDGET_MB=<MB> stands in for
// the import heap's budget (the windows' cap, the log's hint).
#define GWIN_ALIGN (16ull << 20)
#define GWIN_MAX 32
typedef struct { uint64_t lo, hi; VkBuffer buf; VkDeviceMemory mem; } GwinSpan;
static GwinSpan gwin[GWIN_MAX];
static int gwin_n;
typedef struct { VkBuffer buf; VkDeviceMemory mem; uint64_t seq, cseq; } GwinDead;
static GwinDead gwin_dead[GWIN_MAX * 2];
static int gwin_ndead;
static int gwin_state = -1;            // -1 not decided, 0 the whole heap, 1 windows
static uint64_t gwin_heap, gwin_bytes, gwin_cap;
static VkBuffer gwin_buf[6];           // the window each stage's current draw / dispatch binds (NULL: none, reads 0)
static uint64_t gwin_base[6], gwin_size[6];
static uint64_t prof_gwin_fail;

static void gwin_decide(uint64_t want) {
    const char *e = getenv("CTOAD_VK_GMEM_WINDOW"), *eb = getenv("CTOAD_VK_GMEM_BUDGET_MB");
    int type = gmem_host_type();
    VkPhysicalDeviceMemoryProperties pm;
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &pm);
    uint32_t heap = type >= 0 ? pm.memoryTypes[type].heapIndex : 0;
    VmaBudget bud[VK_MAX_MEMORY_HEAPS];
    vmaGetHeapBudgets(g_vk.vma, bud);
    uint64_t budget = eb ? strtoull(eb, NULL, 10) << 20 : bud[heap].budget;
    gwin_state = e ? atoi(e) != 0 : g_settings.low_gpu_memory;  // (opt-in: the menu's Low GPU memory mode)
    // A GPU whose buffers can't be that big (maxBufferSize: 2 GB on AMD, under the ~3.2 GB heap; the validation layer's
    // error) gets the windows too: one buffer over that limit is outside the rules, whatever the driver did with it
    VkPhysicalDeviceVulkan13Properties p13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
    VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p13};
    vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
    bool too_big = p13.maxBufferSize && want > p13.maxBufferSize;
    if (!e && too_big) gwin_state = 1;
    if (too_big) LOG("[vk] the guest heap (%llu MB) is over this GPU's largest buffer (%llu MB)%s\n", (unsigned long long)(want >> 20),
                     (unsigned long long)(p13.maxBufferSize >> 20), e ? "" : ": imported in windows");
    gwin_cap = budget / 8;
    if (gwin_cap < (256ull << 20)) gwin_cap = 256ull << 20;
    if (gwin_cap > (1024ull << 20)) gwin_cap = 1024ull << 20;
    LOG("[vk] guest heap %llu MB; import heap %u: size %llu MB, budget %llu MB%s, used %llu MB -> %s%s\n",
        (unsigned long long)(want >> 20), heap, (unsigned long long)(pm.memoryHeaps[heap].size >> 20),
        (unsigned long long)(budget >> 20), eb ? " (CTOAD_VK_GMEM_BUDGET_MB)" : "", (unsigned long long)(bud[heap].usage >> 20),
        gwin_state ? "imports of the windows shaders use (Low GPU memory mode)" : "one import of the whole heap",
        !gwin_state && want > budget / 2 ? " - over half of that heap: Settings > Performance > Low GPU memory mode may help" : "");
}

static void gwin_free_dead(bool all) {
    uint64_t done = vk_completed_seq(), cdone = vk_cq_completed();
    int k = 0;
    for (int i = 0; i < gwin_ndead; i++) {
        if (!all && (gwin_dead[i].seq > done || gwin_dead[i].cseq > cdone)) { gwin_dead[k++] = gwin_dead[i]; continue; }
        vkDestroyBuffer(g_vk.dev, gwin_dead[i].buf, NULL);
        vkFreeMemory(g_vk.dev, gwin_dead[i].mem, NULL);
    }
    gwin_ndead = k;
}

// The window holding heap offsets [lo, hi), imported if needed (-1: over the cap, or the import failed)
static int gwin_span(uint64_t lo, uint64_t hi) {
    for (int i = 0; i < gwin_n; i++)
        if (gwin[i].lo <= lo && hi <= gwin[i].hi) return i;
    uint64_t nlo = lo & ~(GWIN_ALIGN - 1), nhi = (hi + GWIN_ALIGN - 1) & ~(GWIN_ALIGN - 1);
    if (nhi > gwin_heap) nhi = gwin_heap;
    if (nhi <= nlo || hi > nhi) return -1;
    bool absorb[GWIN_MAX] = {0}, more = true;
    while (more) {  // (windows overlapping or touching it: merged into it)
        more = false;
        for (int i = 0; i < gwin_n; i++)
            if (!absorb[i] && gwin[i].lo <= nhi && nlo <= gwin[i].hi) {
                absorb[i] = more = true;
                if (gwin[i].lo < nlo) nlo = gwin[i].lo;
                if (gwin[i].hi > nhi) nhi = gwin[i].hi;
            }
    }
    uint64_t freed = 0;
    int nabs = 0;
    for (int i = 0; i < gwin_n; i++) if (absorb[i]) freed += gwin[i].hi - gwin[i].lo, nabs++;
    gwin_free_dead(false);
    if (gwin_bytes - freed + (nhi - nlo) > gwin_cap || gwin_ndead + nabs > GWIN_MAX * 2 || gwin_n - nabs >= GWIN_MAX) {
        if (prof_gwin_fail++ < 8)
            LOG("[vk] guest heap window %llx-%llx not imported: %llu of %llu MB in windows\n", (unsigned long long)(HEAP_BASE + lo),
                (unsigned long long)(HEAP_BASE + hi), (unsigned long long)(gwin_bytes >> 20), (unsigned long long)(gwin_cap >> 20));
        return -1;
    }
    GwinSpan s = {nlo, nhi, VK_NULL_HANDLE, VK_NULL_HANDLE};
    uint32_t type;
    if (!gmem_import_range(nlo, nhi - nlo, &s.buf, &s.mem, &type)) {
        if (prof_gwin_fail++ < 8)
            LOG("[vk] guest heap window %llx+%llu MB: import failed\n", (unsigned long long)(HEAP_BASE + nlo),
                (unsigned long long)((nhi - nlo) >> 20));
        return -1;
    }
    int k = 0;
    for (int i = 0; i < gwin_n; i++) {  // (absorbed ones: freed once the work recorded so far is done)
        if (!absorb[i]) { gwin[k++] = gwin[i]; continue; }
        gwin_dead[gwin_ndead++] = (GwinDead){gwin[i].buf, gwin[i].mem, vk_pending_seq(), vk_cq_last()};
    }
    gwin_n = k;
    gwin[gwin_n] = s;
    gwin_bytes += (nhi - nlo) - freed;
    LOG("[vk] guest heap window %llx-%llx imported (%llu MB; %d window%s, %llu MB)\n", (unsigned long long)(HEAP_BASE + nlo),
        (unsigned long long)(HEAP_BASE + nhi), (unsigned long long)((nhi - nlo) >> 20), gwin_n + 1, gwin_n ? "s" : "",
        (unsigned long long)(gwin_bytes >> 20));
    return gwin_n++;
}

// This stage's draw / dispatch: the window holding all its storage buffers (gwin_buf / gwin_base / gwin_size)
static void gwin_select(int stage) {
    uint64_t lo = ~0ull, hi = 0;
    for (int i = 0; i < 16; i++) {
        uint64_t a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size;
        if (!a || !sz || a < HEAP_BASE || a - HEAP_BASE >= gwin_heap) continue;
        uint64_t l = a - HEAP_BASE, h = l + sz > gwin_heap ? gwin_heap : l + sz;
        if (l < lo) lo = l;
        if (h > hi) hi = h;
    }
    int k = hi ? gwin_span(lo, hi) : (gwin_n ? 0 : -1);  // (no storage buffer: any window, nothing reads it)
    gwin_buf[stage] = k >= 0 ? gwin[k].buf : VK_NULL_HANDLE;
    gwin_base[stage] = k >= 0 ? gwin[k].lo : 0;
    gwin_size[stage] = k >= 0 ? gwin[k].hi - gwin[k].lo : 0;
}

uint64_t prof_gmem_binds;  // (stats) draws and dispatches that bound the imported heap (shader global memory)
// The import (or the windows' decision), made on first use and again when the heap grows
static void gmem_ready(void) {
    static int off = -1;
    if (off < 0) {
        const char *e = getenv("CTOAD_VK_NO_GMEM");
        off = (e && atoi(e) != 0) || (!g_vk.host_import && !gmem_placed);
        if (e && atoi(e) != 0) LOG("[vk] shader guest-memory access disabled (CTOAD_VK_NO_GMEM)\n");
    }
    uint64_t want = (kernel_heap_size() + 0xFFFF) & ~0xFFFFull;
    if (want > HEAP_MAX) want = HEAP_MAX;
    if (!off && !gmem_placed && gwin_state < 0) gwin_decide(want);
    if (!off && gwin_state == 1) gwin_heap = want;
    else if (!off && want > gmem_size && !gmem_import(want)) {
        LOG("[vk] guest heap import failed (%llu MB): shader global memory reads return zero\n", (unsigned long long)(want >> 20));
        off = 1;
    }
}

static VkDescriptorBufferInfo gmem_info(void) {
    prof_gmem_binds++;
    gmem_ready();
    if (gmem_buf) return (VkDescriptorBufferInfo){gmem_buf, 0, gmem_size};
    static uint32_t zero[1024];
    VkSpan s = vk_transient_copy(zero, sizeof zero, 256);
    return (VkDescriptorBufferInfo){s.buf, s.off, sizeof zero};
}

// A stage's global memory binding: its window (gwin_select, made by stage_set) or the whole heap
static VkDescriptorBufferInfo gmem_info_stage(int stage) {
    VkDescriptorBufferInfo r = gmem_info();
    if (gwin_state == 1 && gwin_buf[stage]) return (VkDescriptorBufferInfo){gwin_buf[stage], 0, gwin_size[stage]};
    return r;  // (the whole heap; with windows and none for this stage, the zeros)
}

// Linear render targets written back to guest memory: a texture with a pitch (agl's createAglTextureDataLinear) that
// the GPU draws into is one the game reads on the CPU - al::getF32FromLinearTextureF16 / getColorFromLinearTexture:
// the fog's surface height (al::OceanWave::calcPos -> OrthoDepthTexture::tryCalcDepth, the top-down depth under it;
// the fluid surfaces' displacement), the poison's paint map (PaintObj). The GPU's result stayed in its image, so the CPU
// read zeros: Cap Kingdom's fog surface came out 3000 units up (1600 instead of ~-1400), every ripple Mario or Cappy
// made there was rejected as too far below it (OceanWave::tryAddRippleWithRange), and the fog never parted. Now each
// pass's linear colour targets are copied, on the GPU, into their place in the imported guest heap after the pass:
// the CPU sees them a frame later at most, as on the Switch (where the GPU writes that memory itself).
// CTOAD_LINEAR_WRITEBACK=1: on. OFF by default: with it the game faults (access to 0xffffffffffffffff) a few
// seconds into Cap Kingdom even with only R16F / RGBA16F targets written back; the fog height (calcPos) changed but
// stayed wrong (~1500-1900 instead of near -1400). Work in progress (docs: fog-reference-review/claude-handoff.md).
static void linear_writeback(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CTOAD_LINEAR_WRITEBACK"); on = e && atoi(e) != 0; }  // (opt-in until the crash below is understood)
    int n = pass_nlin;
    pass_nlin = 0;
    if (!on || !gmem_buf) return;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    for (int i = 0; i < n; i++) {
        NvnTexture *t = pass_lin[i];
        // SetStride alone does not select pitch-linear storage (see builder_storage_size).
        // In particular agl can leave a pitch on a block-linear render target. Copying
        // stride * height there writes beyond the allocation the builder requested.
        if (!t || !(t->flags & 0x10) || !t->pool || t->pool_offset > t->pool_size) continue;
        TexBackend *b = t ? (TexBackend *)t->backend : NULL;
        const FormatInfo *fi = t ? t->layout.fmt : NULL;
        // (only the formats the game's CPU readers take: F16 - R16F, RG16F, RGBA16F - and RGBA8. The R32F linear targets
        // in Cap Kingdom are something else: written back, the game faulted on a -1 pointer)
        if (t->format != 0x05 && t->format != 0x11 && t->format != 0x29 && t->format != 0x25) continue;
        if (!b || !b->image || !fi || !fi->bpb || fi->bw != 1 || fi->bh != 1 || b->guest_format || b->width != t->width ||
            b->height != t->height || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT) || t->stride % fi->bpb)
            continue;
        uint64_t row = (uint64_t)t->width * fi->bpb;
        if (!t->height || t->stride < row || t->stride / fi->bpb > UINT32_MAX || t->addr < HEAP_BASE) continue;
        uint64_t available = t->pool_size - t->pool_offset;
        // The final row has no trailing padding in VkBufferImageCopy's destination range.
        if (row > available || (t->height > 1 && t->stride > (available - row) / (t->height - 1))) continue;
        uint64_t off = t->addr - HEAP_BASE, size = t->stride * (uint64_t)(t->height - 1) + row;
        if (off > gmem_size || size > gmem_size - off || off % fi->bpb) continue;
        if (!cb) { cb = vk_cmd(); vk_full_barrier(cb); }
        VkBufferImageCopy c = {.bufferOffset = off, .bufferRowLength = (uint32_t)(t->stride / fi->bpb),
                               .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {t->width, t->height, 1}};
        vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, gmem_buf, 1, &c);
        {   // (CTOAD_LOG_LINEAR) each texture written back, once
            static uint64_t seen[64];
            static int nseen;
            bool known = false;
            for (int k = 0; k < nseen; k++) known |= seen[k] == t->addr;
            if (!known && nseen < 64 && getenv("CTOAD_LOG_LINEAR")) {
                seen[nseen++] = t->addr;
                LOG("[linear] written back: %llx %ux%u f%#x (frame %llu)\n", (unsigned long long)t->addr, t->width, t->height,
                    t->format, (unsigned long long)renderer_present_count());
            }
        }
        vk_note_guest_write_k(0);
        static int nlog;
        if (nlog++ < 12)
            LOG("[vk] linear render target %ux%u f%#x at %llx (pitch %llu) written back to guest memory\n", t->width, t->height,
                t->format, (unsigned long long)t->addr, (unsigned long long)t->stride);
    }
    if (cb) vk_full_barrier(cb);
}

// Compute dispatches that use global memory: the imported heap is host memory across PCIe on a discrete GPU, and a
// shader storing to it in a loop crawls (the little chain chomps in Madam MeowMeow's house: ~8 ms a frame on a GTX 1660
// Super and on an RTX 3080 Ti alike, which the game then waits for on its fence - 49-53 fps there on the 1660). Before
// such a dispatch its bound storage buffers (sorted, merged) are copied into a device-local buffer, the address table
// (binding GMAP_BUFFER_INDEX) tells the shader (translate.c, GLSL compute) where each range sits, loads and stores
// inside them use that copy, and a shader that stores gets the ranges copied back to the heap right after it (the
// game alternates its buffer sets per frame: the CPU isn't writing them meanwhile). Accesses outside the table use
// the heap as before. CTOAD_VK_GMEM_FAST=0: no copy (empty table: everything goes to the heap, the old behaviour).
#define GFAST_SIZE (32ull << 20)
static VkBuffer gfast_buf;
static VmaAllocation gfast_mem;
static uint32_t gmap_tab[(GMAP_MAX + 1) * 4];  // this dispatch's table (stage_set copies it into binding 20)
static VkBufferCopy gfast_cp[GMAP_MAX];       // its copies heap -> gfast_buf (the merged ranges)
static int gfast_n;
// The copy back after a storing dispatch: the bound buffers' exact bytes (overlaps merged), gfast_buf -> heap - not the
// merged ranges, whose gaps (up to 4 KB between buffers) the game may be writing meanwhile (its next frame's inputs,
// next to this frame's results): copied back from the copy made before, they'd lose those writes.
static VkBufferCopy gfast_back[16];
static int gfast_nback;

// ---- compute queue (Linux, with the guarded writes; CTOAD_VK_COMPUTE_QUEUE=0: none)
// The game's small compute dispatches that store to game memory (~20 a frame in Cap Kingdom's first visit: its fog and
// effects) ran in the graphics queue, behind the frame's draws - at 7 W on a handheld PC the GPU is about a frame behind,
// so a game thread touching their results waited up to ~17 ms (renderer_guard_fault). One that only uses storage
// buffers through the fast-copy table (no textures, no images) now runs on a compute-only queue, submitted at once:
// it waits only for the last graphics submission that wrote game memory, its results are ready within about a
// millisecond, and the next graphics submission waits for it (its draws read them). It has its own fast-copy buffer.
#define CQB 32
static VkCommandBuffer cq_cb[CQB];
static uint64_t cq_cbv[CQB];       // the compute timeline value each command buffer's submission signals
static int cq_slot, cq_cur;
static uint64_t cq_value, cq_waited;  // (render thread) the last compute submission; the last one a graphics one waits for
static VkBuffer cq_fast;
static VmaAllocation cq_fast_mem;
static bool g_on_cq;               // (render thread) recording a dispatch for the compute queue
bool vk_recording_cq(void) { return g_on_cq; }
uint64_t prof_cq_dispatches;       // (stats)
uint64_t prof_cq_not[3];           // (stats) storing dispatches kept in the graphics queue: no table, textures, a graphics write pending
uint64_t cq_wait_value(void) {     // (vk_submit_extra) the compute work a graphics submission has to wait for (0: none)
    if (cq_value <= cq_waited) return 0;
    return cq_waited = cq_value;
}
uint64_t vk_cq_completed(void) {
    uint64_t v = 0;
    if (g_vk.ctimeline) vkGetSemaphoreCounterValue(g_vk.dev, g_vk.ctimeline, &v);
    return v;
}
uint64_t vk_cq_last(void) { return cq_value; }  // (the last compute queue submission)
static VkCommandBuffer cq_begin(void) {
    int i = cq_slot;
    cq_slot = (cq_slot + 1) % CQB;
    if (cq_cbv[i] > vk_cq_completed()) {  // (32 submissions behind: rare)
        VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                                  .pSemaphores = &g_vk.ctimeline, .pValues = &cq_cbv[i]};
        vkWaitSemaphores(g_vk.dev, &wi, 5ull * 1000000000ull);
    }
    if (!cq_cb[i]) {
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g_vk.cpool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &ai, &cq_cb[i]));
    } else {
        vkResetCommandBuffer(cq_cb[i], 0);
    }
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_CHECK(vkBeginCommandBuffer(cq_cb[i], &bi));
    cq_cur = i;
    return cq_cb[i];
}
static void cq_submit(VkCommandBuffer cb, uint64_t gfx_wait) {
    VK_CHECK(vkEndCommandBuffer(cb));
    VkCommandBufferSubmitInfo ci = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb};
    VkSemaphoreSubmitInfo sig = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_vk.ctimeline,
                                 .value = cq_value + 1, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    VkSemaphoreSubmitInfo wt = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_vk.timeline,
                                .value = gfx_wait, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = 1, .pCommandBufferInfos = &ci,
                        .waitSemaphoreInfoCount = gfx_wait ? 1 : 0, .pWaitSemaphoreInfos = &wt,
                        .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &sig};
    VkResult r = vkQueueSubmit2(g_vk.cqueue, 1, &si, VK_NULL_HANDLE);
    if (r == VK_ERROR_DEVICE_LOST) vk_devlost_dump();
    VK_CHECK(r);
    cq_cbv[cq_cur] = ++cq_value;
    prof_cq_dispatches++;
}

static VkDescriptorBufferInfo gfast_info(void) {
    if (g_on_cq) {
        if (!cq_fast) {
            VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GFAST_SIZE,
                                     .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                              VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
            VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
            VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &cq_fast, &cq_fast_mem, NULL));
        }
        return (VkDescriptorBufferInfo){cq_fast, 0, GFAST_SIZE};
    }
    if (!gfast_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GFAST_SIZE,
                                 .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                          VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &gfast_buf, &gfast_mem, NULL));
    }
    return (VkDescriptorBufferInfo){gfast_buf, 0, GFAST_SIZE};
}

// Word-exact copy back (with the guarded writes, Linux): the copy back writes only the 4-byte words the dispatch changed
// - compared against a second copy made before it (gfast_prev) by a small shader - as the Switch's GPU stores only what
// a shader stores. The game writing other words of those buffers meanwhile (its next frame's inputs) then keeps them:
// such a write needs no wait for the GPU (renderer_guard_fault: writes are stepped over; reads of results still wait).
static VkBuffer gfast_prev;
static VmaAllocation gfast_prev_mem;
static VkPipeline gm_pipe;
static VkPipelineLayout gm_layout;
static VkDescriptorSetLayout gm_set;
static int gm_state;  // 0 not tried, 1 ready, -1 failed (the plain copy back)
static bool gw_guard_on(void);
bool gfast_merge_ready(void) { return gm_state == 1; }
static bool gm_init(void) {
    if (gm_state) return gm_state == 1;
    gm_state = -1;
    // (an experiment, CTOAD_GFAST_MERGE=1: the game then waits on reading those buffers instead of on writing them -
    // it reads around its writes - no fewer waits, plus the merge's GPU work; handheld PC at 7 W, 2026-11-15)
    const char *e = getenv("CTOAD_GFAST_MERGE");
    if (!gw_guard_on() || !e || !atoi(e)) return false;
    static const char src[] =
        "#version 450\n"
        "layout(local_size_x=64) in;\n"
        "layout(std430, binding=0) readonly buffer Fast { uint f[]; };\n"
        "layout(std430, binding=1) readonly buffer Prev { uint p[]; };\n"
        "layout(std430, binding=2) buffer Heap { uint h[]; };\n"
        "layout(push_constant) uniform P { uint src, dst, n; } pc;\n"
        "void main() {\n"
        "    uint i = gl_GlobalInvocationID.x;\n"
        "    if (i >= pc.n) return;\n"
        "    uint v = f[pc.src + i];\n"
        "    if (v != p[pc.src + i]) h[pc.dst + i] = v;\n"
        "}\n";
    VkShaderModule m = vk_compile_glsl(src, STAGE_COMPUTE, "gfast_merge");
    if (!m) return false;
    VkDescriptorSetLayoutBinding b[3];
    for (int i = 0; i < 3; i++) b[i] = (VkDescriptorSetLayoutBinding){(uint32_t)i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    VkDescriptorSetLayoutCreateInfo si = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = b};
    VkPushConstantRange push = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 12};
    VkResult r = vkCreateDescriptorSetLayout(g_vk.dev, &si, NULL, &gm_set);
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &gm_set, .pushConstantRangeCount = 1, .pPushConstantRanges = &push};
    if (r == VK_SUCCESS) r = vkCreatePipelineLayout(g_vk.dev, &li, NULL, &gm_layout);
    VkComputePipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                  .module = m, .pName = "main"}, .layout = gm_layout};
    if (r == VK_SUCCESS) r = vkCreateComputePipelines(g_vk.dev, VK_NULL_HANDLE, 1, &pi, NULL, &gm_pipe);
    vkDestroyShaderModule(g_vk.dev, m, NULL);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = GFAST_SIZE,
                             .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (r == VK_SUCCESS) r = vmaCreateBuffer(g_vk.vma, &bi, &ai, &gfast_prev, &gfast_prev_mem, NULL);
    if (r != VK_SUCCESS) { LOG("[vk] word-exact copy back unavailable (%d): plain copies\n", r); return false; }
    LOG("[vk] word-exact copy back for guarded compute writes\n");
    gm_state = 1;
    return true;
}

static VkBuffer gfast_src;  // (gfast_prepare) the buffer the dispatch's storage is read from: the heap or its window
static uint64_t gfast_src_size, gfast_base;  // (its size; its heap offset)
static void gfast_prepare(VkCommandBuffer cb) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CTOAD_VK_GMEM_FAST"); on = !e || atoi(e) != 0; }
    memset(gmap_tab, 0, sizeof gmap_tab);
    gfast_n = 0;
    gmem_info();  // (the heap import, made on first use)
    gfast_info();
    // (offsets below are in the buffer the shader reads: the whole heap, or with a windowed import the dispatch's window)
    VkBuffer src = gmem_buf;
    uint64_t base = 0, lim = gmem_size;
    if (gwin_state == 1) { gwin_select(5); src = gwin_buf[5]; base = gwin_base[5]; lim = gwin_size[5]; }
    gfast_src = src; gfast_src_size = lim; gfast_base = base;
    if (!on || !src) return;
    struct { uint64_t lo, hi; } r[16], ex[16];
    int n = 0, nex = 0;
    for (int i = 0; i < 16; i++) {  // heap offsets of the bound storage buffers, 256-aligned
        uint64_t a = st.sbuf[5][i].addr, sz = st.sbuf[5][i].size;
        if (!a || !sz || a < HEAP_BASE + base || a - HEAP_BASE - base + sz > lim) continue;
        a -= base;
        {   // (exact, sorted, overlapping ones merged: the copy back)
            uint64_t elo = a - HEAP_BASE, ehi = elo + sz;
            int k = nex++;
            while (k > 0 && ex[k - 1].lo > elo) { ex[k] = ex[k - 1]; k--; }
            ex[k].lo = elo; ex[k].hi = ehi;
        }
        uint64_t lo = (a - HEAP_BASE) & ~255ull, hi = (a - HEAP_BASE + sz + 255) & ~255ull;
        if (hi > lim) hi = lim;
        int k = n++;
        while (k > 0 && r[k - 1].lo > lo) { r[k] = r[k - 1]; k--; }  // (insertion sort by start)
        r[k].lo = lo; r[k].hi = hi;
    }
    int m = 0;
    for (int i = 0; i < n; i++) {  // merge overlapping / nearby ranges (a small gap costs less than another table entry)
        if (m && r[i].lo <= r[m - 1].hi + 4096) { if (r[i].hi > r[m - 1].hi) r[m - 1].hi = r[i].hi; }
        else r[m++] = r[i];
    }
    VkBufferCopy cp[16];
    uint64_t off = 0;
    for (int i = 0; i < m; i++) {
        uint64_t len = r[i].hi - r[i].lo;
        if (m > GMAP_MAX || off + len > GFAST_SIZE) return;  // (too much: the heap as before)
        cp[i] = (VkBufferCopy){r[i].lo, off, len};
        gmap_tab[i * 4 + 0] = (uint32_t)r[i].lo;
        gmap_tab[i * 4 + 1] = (uint32_t)len;
        gmap_tab[i * 4 + 2] = (uint32_t)(off >> 2);
        off += (len + 255) & ~255ull;
    }
    if (!m) return;
    if (getenv("CTOAD_LOG_GFAST")) {  // (debug) =<shader code address hex>: that shader's first tables
        static int nlog;
        if (st.program->stages[5].code_addr == strtoull(getenv("CTOAD_LOG_GFAST"), NULL, 16) && nlog++ < 40) {
            LOG("[gfast] cs %llx: %d ranges, %llu KB:", (unsigned long long)st.program->stages[5].code_addr, m, (unsigned long long)(off >> 10));
            for (int i = 0; i < m; i++) LOG(" %llx+%llx", (unsigned long long)(r[i].lo + HEAP_BASE), (unsigned long long)(r[i].hi - r[i].lo));
            LOG("\n");
        }
    }
    vkCmdCopyBuffer(cb, src, gfast_info().buffer, (uint32_t)m, cp);
    if (gm_init()) vkCmdCopyBuffer(cb, src, gfast_prev, (uint32_t)m, cp);  // (as before the dispatch: word-exact copy back)
    vk_full_barrier(cb);
    gmap_tab[GMAP_MAX * 4] = (uint32_t)m;
    memcpy(gfast_cp, cp, (size_t)m * sizeof cp[0]);
    gfast_n = m;
    int me = 0;
    for (int i = 0; i < nex; i++) {  // (overlaps merged)
        if (me && ex[i].lo <= ex[me - 1].hi) { if (ex[i].hi > ex[me - 1].hi) ex[me - 1].hi = ex[i].hi; }
        else ex[me++] = ex[i];
    }
    gfast_nback = 0;
    for (int i = 0; i < me; i++)
        for (int j = 0; j < m; j++)
            if (r[j].lo <= ex[i].lo && ex[i].hi <= r[j].hi) {  // (its merged range: where it sits in gfast_buf)
                gfast_back[gfast_nback++] = (VkBufferCopy){cp[j].dstOffset + (ex[i].lo - r[j].lo), ex[i].lo, ex[i].hi - ex[i].lo};
                break;
            }
}

// After a storing dispatch: its ranges back to the heap (before anything else reads them: draws, the CPU after the fence).
// true: its ranges are guarded (gw_record) instead of the next fence waiting for them
static bool gfast_finish(VkCommandBuffer cb, bool wait) {
    if (!gfast_n) return false;
    vk_full_barrier(cb);
    if (gfast_nback && gm_state == 1) {  // (word-exact: only the words the dispatch changed)
        VkDescriptorSet set = vk_alloc_set(gm_set);
        VkDescriptorBufferInfo bf = {gfast_buf, 0, GFAST_SIZE}, bp = {gfast_prev, 0, GFAST_SIZE}, bh = {gfast_src, 0, gfast_src_size};
        VkWriteDescriptorSet w[3];
        VkDescriptorBufferInfo *bi3[3] = {&bf, &bp, &bh};
        for (int i = 0; i < 3; i++)
            w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = (uint32_t)i,
                                          .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = bi3[i]};
        vkUpdateDescriptorSets(g_vk.dev, 3, w, 0, NULL);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, gm_pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, gm_layout, 0, 1, &set, 0, NULL);
        for (int i = 0; i < gfast_nback; i++) {
            // (whole words around the exact bytes: a changed word is written whole)
            uint64_t s0 = gfast_back[i].srcOffset & ~3ull, d0 = gfast_back[i].dstOffset & ~3ull;
            uint64_t end = gfast_back[i].dstOffset + gfast_back[i].size;
            uint32_t pcv[3] = {(uint32_t)(s0 / 4), (uint32_t)(d0 / 4), (uint32_t)((end - d0 + 3) / 4)};
            vkCmdPushConstants(cb, gm_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pcv, pcv);
            vkCmdDispatch(cb, (pcv[2] + 63) / 64, 1, 1);
        }
    } else if (gfast_nback) vkCmdCopyBuffer(cb, gfast_info().buffer, gfast_src, (uint32_t)gfast_nback, gfast_back);
    vk_full_barrier(cb);
    bool guard = wait && gw_guard_on();
    if (guard)
        for (int i = 0; i < gfast_nback; i++)
            gw_record(HEAP_BASE + gfast_base + gfast_back[i].dstOffset, HEAP_BASE + gfast_base + gfast_back[i].dstOffset + gfast_back[i].size,
                      g_on_cq ? cq_value + 1 : 0);  // (on the compute queue: the submission it is about to make)
    else if (wait) vk_note_guest_write_k(1);
    gfast_n = 0;
    return guard;
}

// ---- vertex / index cache
// Reading vertex / index data in place from the imported heap crosses PCIe for every vertex fetched on a discrete GPU
// (outdoors at 3x internal resolution on an RTX 3080 Ti: ~0.7-1.9 ms of GPU a frame; more on PCIe 3.0), and copying it
// per draw instead moves about as much onto the CPU. So each range bound for drawing gets a device-local copy, refreshed
// only where the CPU wrote since (the OS's page write tracking, plat_written_pages, asked at submission: vc_flush): one
// sequential GPU copy of the written pages in the submission's upload buffer (which completes before its draws) instead
// of fetches across the bus. Overlapping ranges are separate entries; the per-page generation keeps them all current.
// Pages the GPU writes itself (a compute dispatch's copy-back, gfast_finish) are never cached: draws over them read the
// heap in place as before, and so does everything when the OS gives no write tracking. CTOAD_VK_VCACHE=0: off.
#define VC_PAGE 4096ull
#define VC_TAB 8192                   // entries (open addressing)
#define VC_MAX_RANGE (64ull << 20)    // larger bound ranges: read in place
#define VC_BUDGET (768ull << 20)      // device-local bytes kept; the least recently used go first
typedef struct { uint64_t lo, hi, used_seq; uint32_t gen, epoch; VkBuffer buf; VmaAllocation mem; bool gpu; } VcEnt;
static VcEnt vc_tab[VC_TAB];
static uint32_t vc_pend[VC_TAB];  // entries the pending submission draws from (vc_flush brings them up to date)
static int vc_npend;
static uint32_t *vc_page_gen;  // per heap page: the generation of its last CPU write seen (vc_gen when observed)
static uint8_t *vc_page_gpu;   // per heap page: written by the GPU
static uint32_t vc_gen = 1, vc_epoch = 1;  // (epoch: bumped when pages turn GPU-written: entries check again)
static uint64_t vc_bytes;
#define VC_DEAD 1024
static struct { VkBuffer b; VmaAllocation m; uint64_t seq; } vc_dead[VC_DEAD];
static int vc_ndead;
static int vc_on = -1;
// (profiler: draws served / read in place, bytes refreshed, write tracking queries, written pages seen, query time)
uint64_t prof_vc_hits, prof_vc_bypass, prof_vc_copied, prof_vc_queries, prof_vc_scan_pages, prof_vc_scan_ns;

static void vc_free_dead(bool all) {
    uint64_t done = vk_completed_seq();
    int k = 0;
    for (int i = 0; i < vc_ndead; i++) {
        if (!all && vc_dead[i].seq > done) { vc_dead[k++] = vc_dead[i]; continue; }
        vmaDestroyBuffer(g_vk.vma, vc_dead[i].b, vc_dead[i].m);
    }
    vc_ndead = k;
}

static bool vc_drop(VcEnt *e) {  // (freed once the submissions that may read it are done)
    if (vc_ndead == VC_DEAD) { vk_wait_seq(vk_pending_seq() - 1); vc_free_dead(false); }
    if (vc_ndead == VC_DEAD) return false;  // (all read by the pending submission: keep it)
    vc_dead[vc_ndead].b = e->buf; vc_dead[vc_ndead].m = e->mem; vc_dead[vc_ndead++].seq = e->used_seq;
    vc_bytes -= e->hi - e->lo;
    memset(e, 0, sizeof *e);
    return true;
}

// The page tables (vc_page_gen / vc_page_gpu) exist whenever the OS gives write tracking: the vertex cache and the
// texture upload checks (vk_pages_changed) share them. Each write tracking query resets the OS bits, so every query
// stamps the pages it saw written with a new generation, and each user compares against the generation it last saw.
static int pt_state = -1;  // 1: tracking, 0: none
static bool pt_init(void) {
    if (pt_state >= 0) return pt_state;
    uint64_t pg = VC_PAGE, one;
    int n = plat_written_pages(HEAP_BASE, VC_PAGE, &one, 1, &pg);  // (is there write tracking?)
    pt_state = n >= 0 && pg == VC_PAGE;
    if (!pt_state) { LOG("[vk] no page write tracking (%d, page %llu)\n", n, (unsigned long long)pg); return false; }
    vc_page_gen = calloc(HEAP_MAX / VC_PAGE, sizeof *vc_page_gen);
    vc_page_gpu = calloc(HEAP_MAX / VC_PAGE, 1);
    vc_page_gen[0] = ++vc_gen;  // (the probe took page 0's tracking)
    return true;
}

// Texture upload checks (textures.c): may guest memory [addr, addr + size) have changed since generation `since`?
// 0: no CPU write since, 1: written, -1: unknown (no tracking, outside the heap, or pages the GPU writes).
// *now: the generation to pass next time.
int vk_pages_changed(uint64_t addr, uint64_t size, uint32_t since, uint32_t *now) {
    if (!size || addr < HEAP_BASE || addr - HEAP_BASE + size > HEAP_MAX || !pt_init()) return -1;
    uint64_t lo = (addr - HEAP_BASE) & ~(VC_PAGE - 1), hi = (addr - HEAP_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    static uint64_t pages[4096];
    uint64_t pg = VC_PAGE;
    int n = plat_written_pages(HEAP_BASE + lo, hi - lo, pages, 4096, &pg);
    if (n < 0) return -1;
    uint32_t g = ++vc_gen;
    if (n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;
    else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - HEAP_BASE) / VC_PAGE] = g;
    *now = g;
    int changed = 0;
    for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) {
        if (vc_page_gpu[p]) return -1;
        if (vc_page_gen[p] > since) changed = 1;
    }
    return changed;
}

// Heap pages [lo, hi) (offsets) written by the GPU: never cached from now on.
static void vc_mark_gpu(uint64_t lo, uint64_t hi) {
    if (!pt_init()) return;
    for (uint64_t p = lo / VC_PAGE; p < (hi + VC_PAGE - 1) / VC_PAGE && p < HEAP_MAX / VC_PAGE; p++) vc_page_gpu[p] = 1;
    vc_epoch++;
}

// A storing shader (stage 0 / 1 / 5) may write any of its bound storage buffers.
static void vc_mark_sbufs(int stage) {
    for (int i = 0; i < 16; i++) {
        uint64_t a = st.sbuf[stage][i].addr, sz = st.sbuf[stage][i].size;
        if (a >= HEAP_BASE && sz && a - HEAP_BASE < HEAP_MAX) vc_mark_gpu(a - HEAP_BASE, a - HEAP_BASE + sz);
    }
}

static bool vcache_lookup(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    if (vc_on < 0) {
        const char *e = getenv("CTOAD_VK_VCACHE");
        vc_on = !e || atoi(e) != 0;
        if (vc_on && !pt_init()) {
            LOG("[vk] vertex cache off: no page write tracking\n");
            vc_on = 0;
        }
    }
    if (!vc_on || (!gmem_buf && gwin_state != 1) || size > VC_MAX_RANGE) return false;
    uint64_t lo = (addr - HEAP_BASE) & ~(VC_PAGE - 1), hi = (addr - HEAP_BASE + size + VC_PAGE - 1) & ~(VC_PAGE - 1);
    if (hi > (gmem_buf ? gmem_size : gwin_heap)) return false;
    uint64_t pend = vk_pending_seq();
    uint64_t h = (lo * 0x9E3779B97F4A7C15ull) ^ (hi * 0xC2B2AE3D27D4EB4Full);
    uint32_t slot = (uint32_t)(h ^ (h >> 32)) & (VC_TAB - 1), free_slot = ~0u, old_slot = ~0u;
    VcEnt *e = NULL;
    for (int probe = 0; probe < 16; probe++, slot = (slot + 1) & (VC_TAB - 1)) {
        VcEnt *c = &vc_tab[slot];
        if (c->buf && c->lo == lo && c->hi == hi) { e = c; break; }
        if (!c->buf && free_slot == ~0u) free_slot = slot;
        if (c->buf && c->used_seq < pend && (old_slot == ~0u || c->used_seq < vc_tab[old_slot].used_seq)) old_slot = slot;
    }
    if (!e) {  // a new range: its own device-local buffer (gen 0: copied whole at the submission)
        if (vc_npend == VC_TAB) return false;
        if (vc_ndead) vc_free_dead(false);
        if (free_slot == ~0u) {
            if (old_slot == ~0u || !vc_drop(&vc_tab[old_slot])) return false;
            free_slot = old_slot;
        }
        while (vc_bytes + (hi - lo) > VC_BUDGET) {  // over budget: the least recently used entry goes
            int lru = -1;
            for (int i = 0; i < VC_TAB; i++)
                if (vc_tab[i].buf && vc_tab[i].used_seq < pend && (lru < 0 || vc_tab[i].used_seq < vc_tab[lru].used_seq)) lru = i;
            if (lru < 0 || !vc_drop(&vc_tab[lru])) return false;
        }
        e = &vc_tab[free_slot];
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = hi - lo,
                                 .usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &e->buf, &e->mem, NULL) != VK_SUCCESS) { memset(e, 0, sizeof *e); return false; }
        e->lo = lo; e->hi = hi;
        vc_bytes += hi - lo;
    }
    if (e->epoch != vc_epoch) {  // (pages turned GPU-written since: is this range one of them?)
        e->gpu = false;
        for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE && !e->gpu; p++) e->gpu = vc_page_gpu[p];
        e->epoch = vc_epoch;
    }
    if (e->gpu) { prof_vc_bypass++; return false; }
    if (e->used_seq != pend) {  // first use in this submission: brought up to date by vc_flush before it runs
        e->used_seq = pend;
        vc_pend[vc_npend++] = (uint32_t)(e - vc_tab);
    }
    prof_vc_hits++;
    *buf = e->buf;
    *off = addr - HEAP_BASE - lo;
    return true;
}

static int vc_pend_cmp(const void *a, const void *b) {
    uint64_t x = vc_tab[*(const uint32_t *)a].lo, y = vc_tab[*(const uint32_t *)b].lo;
    return x < y ? -1 : x > y;
}

// At submission (vk_submit_extra, before the upload buffer closes): the pages the CPU wrote in the ranges this
// submission draws from - one write tracking query per run of nearby ranges (a query costs about as much as scanning
// ~64 pages: ranges closer than that share one) - and their copies into the cache, ahead of the draws.
void vc_flush(void) {
    if (!vc_npend) return;
    qsort(vc_pend, (size_t)vc_npend, sizeof vc_pend[0], vc_pend_cmp);
    uint32_t g = ++vc_gen;
    static uint64_t pages[4096];
    uint64_t t0 = SDL_GetTicksNS();
    for (int i = 0; i < vc_npend;) {
        uint64_t lo = vc_tab[vc_pend[i]].lo, hi = vc_tab[vc_pend[i]].hi;
        int j = i + 1;
        for (; j < vc_npend && vc_tab[vc_pend[j]].lo <= hi + 64 * VC_PAGE; j++)
            if (vc_tab[vc_pend[j]].hi > hi) hi = vc_tab[vc_pend[j]].hi;
        uint64_t pg = VC_PAGE;
        int n = plat_written_pages(HEAP_BASE + lo, hi - lo, pages, 4096, &pg);
        prof_vc_queries++;
        if (n < 0 || n >= 4096) for (uint64_t p = lo / VC_PAGE; p < hi / VC_PAGE; p++) vc_page_gen[p] = g;  // (all)
        else for (int k = 0; k < n; k++) vc_page_gen[(pages[k] - HEAP_BASE) / VC_PAGE] = g;
        if (n > 0) prof_vc_scan_pages += (uint64_t)n;
        i = j;
    }
    prof_vc_scan_ns += SDL_GetTicksNS() - t0;
    VkCommandBuffer cb = vk_upload_cmd();
    for (int i = 0; i < vc_npend; i++) {
        VcEnt *e = &vc_tab[vc_pend[i]];
        VkBufferCopy cp[64];
        int nc = 0;
        for (uint64_t p = e->lo / VC_PAGE; p < e->hi / VC_PAGE; p++) {
            if (e->gen && vc_page_gen[p] <= e->gen) continue;
            uint64_t o = p * VC_PAGE;
            if (nc && cp[nc - 1].srcOffset + cp[nc - 1].size == o) { cp[nc - 1].size += VC_PAGE; continue; }
            if (nc == 64) { nc = 1; cp[0] = (VkBufferCopy){e->lo, 0, e->hi - e->lo}; break; }  // (scattered: the whole range)
            cp[nc++] = (VkBufferCopy){o, o - e->lo, VC_PAGE};
        }
        if (nc && gmem_buf) vkCmdCopyBuffer(cb, gmem_buf, e->buf, (uint32_t)nc, cp);
        else for (int k = 0; k < nc; k++) {  // (windowed import: no heap buffer to copy from - uploaded from the CPU)
            VkSpan sp = vk_transient_copy((const void *)(uintptr_t)(HEAP_BASE + cp[k].srcOffset), cp[k].size, 16);
            VkBufferCopy c = {sp.off, cp[k].dstOffset, cp[k].size};
            vkCmdCopyBuffer(cb, sp.buf, e->buf, 1, &c);
        }
        for (int k = 0; k < nc; k++) prof_vc_copied += cp[k].size;
        e->gen = g;
    }
    vc_npend = 0;
}

// Vertex / index data from the imported guest heap (renderer.m bind_guest reads g_guest_buffer the same way): the
// device-local cache above, else read in place - no per-draw copy, no index scan for the copy size. The game fences its
// CPU writes as on the Switch. Falls back to copies outside the heap or without the import; CTOAD_VK_COPY_VERTICES=1
// forces copies.
// Linux: copies with a host import, in place with the coherent placed heap.
// CTOAD_VK_COPY_VERTICES=1/0 overrides. A submission that binds the imported heap costs
// the amdgpu kernel driver ~4.3 ms (it re-checks the heap's 3.1 GB of user pages; handheld PC) - with vertices read in
// place nearly every submission did, CPU time that the handheld's shared 15 W took from its GPU. Without write tracking
// there (no vertex cache) a copy per draw is the cheaper of the two.
// Intel (1.1.0, owner 2026-12-11): in place with the host import too. Its driver has no host-visible, coherent and
// cached memory type, so no placed heap (Arc, Arrow Lake: cached or coherent, never both), and the per-draw copies were
// ~400 MB/s and 137 of 340 ms of the CPU's every 2 s at 1080p 60 FPS. Read in place: 13 MB/s, 210 ms, the submissions
// still ~1 ms (not amdgpu's cost), the same picture. Not with the windowed import (the vertex cache needs the heap).
static bool guest_direct(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    static int forced = -2;
    if (forced == -2) {
        const char *e = getenv("CTOAD_VK_COPY_VERTICES");
        forced = e ? atoi(e) != 0 : -1;
    }
#ifdef __linux__
    bool copy = forced >= 0 ? forced : !gmem_placed && !(g_vk.props.vendorID == 0x8086 && gwin_state != 1);
#else
    bool copy = forced >= 0 ? forced : false;
#endif
    if (copy || addr < HEAP_BASE) return false;
    if (gwin_state == 1) {  // (windowed import: the vertex cache, else in place from a window - GPU-written data among it)
        if (addr - HEAP_BASE + size > gwin_heap) return false;
        if (vcache_lookup(addr, size, buf, off)) return true;
        if (gt_on > 0) gt_mark(gt_vx, addr, size);
        int k = gwin_span(addr - HEAP_BASE, addr - HEAP_BASE + size);
        if (k < 0) return false;
        *buf = gwin[k].buf;
        *off = addr - HEAP_BASE - gwin[k].lo;
        return true;
    }
    if (addr + size > HEAP_BASE + gmem_size && kernel_heap_size() != gmem_tried) { gmem_tried = kernel_heap_size(); gmem_info(); }
    if (!gmem_buf || addr + size > HEAP_BASE + gmem_size) return false;
    if (vcache_lookup(addr, size, buf, off)) return true;
    if (gt_on > 0) gt_mark(gt_vx, addr, size);
    *buf = gmem_buf;
    *off = addr - HEAP_BASE;
    return true;
}

static int g_cs_n;  // (compute program table below)

// In-place reboot (device.c backend_reset; GPU idle): drop what is keyed by guest addresses - programs by code
// address (the old Prog / Pipe objects are leaked, so pipeline keys holding their pointers can't collide), compute
// programs, shared copies - and the heap import: its pages are replaced (re-imported on first use).
void vk_exec_reset(void) {
    memset(prog_tab, 0, sizeof prog_tab);
    memset(pipe_tab, 0, sizeof pipe_tab);
    g_cs_n = 0;
    gcopy_gen++;
    if (gmem_buf) {
        if (gmem_placed) {
            PFN_vkUnmapMemory2KHR unmap = (PFN_vkUnmapMemory2KHR)vkGetDeviceProcAddr(g_vk.dev,"vkUnmapMemory2KHR");
            VkMemoryUnmapInfoKHR info = {.sType=VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR,
                .flags=VK_MEMORY_UNMAP_RESERVE_BIT_EXT,.memory=gmem_mem};
            VK_CHECK(unmap(g_vk.dev,&info));
        }
        vkDestroyBuffer(g_vk.dev, gmem_buf, NULL);
        vkFreeMemory(g_vk.dev, gmem_mem, NULL);
        gmem_buf = VK_NULL_HANDLE;
        gmem_mem = VK_NULL_HANDLE;
    }
    gmem_size = gmem_tried = 0;
    gmem_placed = false;
    for (int i = 0; i < gwin_n; i++) gwin_dead[gwin_ndead++] = (GwinDead){gwin[i].buf, gwin[i].mem, 0, 0};
    gwin_free_dead(true);  // (the GPU is idle here)
    gwin_n = 0;
    gwin_bytes = 0;
    memset(gwin_buf, 0, sizeof gwin_buf);
    for (int i = 0; i < VC_TAB; i++)  // (the vertex cache: copies of the old pages)
        if (vc_tab[i].buf) vmaDestroyBuffer(g_vk.vma, vc_tab[i].buf, vc_tab[i].mem);
    memset(vc_tab, 0, sizeof vc_tab);
    vc_npend = 0;
    vc_free_dead(true);
    vc_bytes = 0;
    if (vc_page_gpu) memset(vc_page_gpu, 0, HEAP_MAX / VC_PAGE);
    vc_epoch++;
    st_defaults();
}

static void texture_info(int stage, ShaderInfo *si, int i, VkDescriptorImageInfo *out, float sc[2], uint32_t wh[2]) {
    ShaderTexture *st_ = &si->tex[i];
    int slot = ((int)st_->handle_offset - 0x20) / 8;  // 64-bit handles from offset 0x20
    uint64_t h = (slot >= 0 && slot < 32) ? st.tex[stage][slot] : 0;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler smp = VK_NULL_HANDLE;
    NvnTexture *sampled_texture = NULL;
    uint32_t tic = h & 0xFFFFF, tsc = (uint32_t)(h >> 20) & 0xFFF;
    sc[0] = sc[1] = 1;
    wh[0] = wh[1] = 0;
    if (tex_handle_live(h) && st.tpool && tic < (uint32_t)st.tpool->count) {
        NvnTexEntry *e = &((NvnTexEntry *)st.tpool->entries)[tic];
        // (frame interpolation: the frame's entry - the game rewrites the pool while replays run)
        if (g_interp_log && stage < 2) e = (NvnTexEntry *)interp_texentry(stage, i, e, sizeof *e);
        if (e->tex) {
            sampled_texture = e->tex;
            // Per-frame memo: ~2400 lookups per overworld frame recomputed the view (format / range math, cache
            // probe). The first lookup of a frame still runs vk_view (upload check); a view that may have been
            // destroyed (eviction, image re-created) bumps vk_view_gen. CTOAD_VK_NO_TEX_MEMO=1 disables.
            extern uint32_t vk_view_gen;
            extern uint64_t vk_frame_counter(void);
            static int nomemo = -1;
            if (nomemo < 0) nomemo = getenv("CTOAD_VK_NO_TEX_MEMO") != NULL;
            // (a replay drawing into twins, textures.c: its own memo, valid until the next twin starts - reads move to it)
            // (prev: the entry's replaced 1D texture, for a 1D lookup - the same 2D target sits in several entries, each with
            // its own replaced ramp: keyed by the texture alone, the first material drawn in a frame chose the ramp of
            // the others - Wingo's pillars without their wet shine, and the scene flashing brighter when the draw order
            // changed, owner 2026-12-07)
            static struct { NvnTexture *tex, *prev; uint64_t vh, frame; uint32_t gen; uint8_t type, has_view; VkImageView view; } memo_g[1024], memo_r[1024];
            extern __thread bool g_twin_redirect;
            extern uint32_t vk_twin_epoch;
            __typeof__(memo_g[0]) *memo = g_twin_redirect ? memo_r : memo_g;
            uint64_t vh = e->has_view ? hash_words(0, &e->view, sizeof e->view) : 0,
                     frame = g_twin_redirect ? vk_twin_epoch : vk_frame_counter();
            uint32_t ms = (uint32_t)((((uintptr_t)e->tex >> 4) ^ vh ^ (uint64_t)st_->type * 0x9E3779B97F4A7C15ull) & 1023);
            NvnTexture *prev = st_->type == TEXTYPE_1D ? e->prev_1d : NULL;
            if (!nomemo && memo[ms].tex == e->tex && memo[ms].prev == prev && memo[ms].vh == vh && memo[ms].frame == frame &&
                memo[ms].gen == vk_view_gen && memo[ms].type == st_->type && memo[ms].has_view == e->has_view) {
                view = memo[ms].view;
            } else {
                extern __thread bool vk_view_mismatch;
                vk_view_mismatch = false;
                view = vk_view(naliases ? alias_read(e->tex) : e->tex, &e->view, e->has_view, false, st_->type);
                // (a 1D lookup on an entry whose 1D texture the game registered something else over: that 1D texture -
                // objects.c register_texture; not once the game finalized it)
                if (vk_view_mismatch && st_->type == TEXTYPE_1D && e->prev_1d && e->prev_1d->guest_obj) {
                    vk_view_mismatch = false;
                    view = vk_view(naliases ? alias_read(e->prev_1d) : e->prev_1d, &e->prev_view, e->prev_has_view, false, st_->type);
                    if (!vk_view_mismatch) sampled_texture = e->prev_1d, atomic_fetch_sub(&vk_view_mismatches, 1);  // (resolved)
                }
                if (vk_view_mismatch) {  // (each shader / slot / texture once: which shader reads a texture as another type)
                    static struct { uint64_t code; uint32_t w, h, fmt; uint8_t stage, i, type; } seen[256];
                    static int nseen;
                    uint64_t code = st.program ? st.program->stages[stage].code_addr : 0;
                    bool known = false;
                    for (int k = 0; k < nseen && !known; k++)
                        known = seen[k].code == code && seen[k].stage == stage && seen[k].i == i && seen[k].w == e->tex->width &&
                                seen[k].h == e->tex->height && seen[k].fmt == e->tex->format && seen[k].type == st_->type;
                    if (!known && nseen < 256) {
                        seen[nseen++] = (__typeof__(seen[0])){code, e->tex->width, e->tex->height, e->tex->format, (uint8_t)stage, (uint8_t)i, st_->type};
                        // (the pool's 1D textures, to see what the shader may have expected there)
                        char ones[200] = ""; int no = 0, nn = 0;
                        for (uint32_t k = 0; k < (uint32_t)st.tpool->count && nn < 6; k++) {
                            NvnTexture *x = ((NvnTexEntry *)st.tpool->entries)[k].tex;
                            if (x && x->target == 0) no += snprintf(ones + no, sizeof ones - no, " %u(%ux%u f%#x)", k, x->width, x->height, x->format), nn++;
                        }
                        LOG("[tex] t=%llu ms shader %llx stage %d texture %d (handle +%#x = %#llx, tic %u) read as type %d: %ux%u fmt %#x target %u"
                            " levels %u - black instead; slots 0-15: %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx %llx; 1D in pool:%s\n",
                            (unsigned long long)(plat_now_ns() / 1000000), (unsigned long long)code, stage, i, st_->handle_offset,
                            (unsigned long long)h, tic, st_->type, e->tex->width, e->tex->height, e->tex->format, e->tex->target, e->tex->levels,
                            (unsigned long long)st.tex[stage][0], (unsigned long long)st.tex[stage][1], (unsigned long long)st.tex[stage][2],
                            (unsigned long long)st.tex[stage][3], (unsigned long long)st.tex[stage][4], (unsigned long long)st.tex[stage][5],
                            (unsigned long long)st.tex[stage][6], (unsigned long long)st.tex[stage][7], (unsigned long long)st.tex[stage][8],
                            (unsigned long long)st.tex[stage][9], (unsigned long long)st.tex[stage][10], (unsigned long long)st.tex[stage][11],
                            nn ? ones : " none");
                    }
                }
                memo[ms].tex = e->tex; memo[ms].prev = prev; memo[ms].vh = vh; memo[ms].frame = frame; memo[ms].gen = vk_view_gen;
                memo[ms].type = (uint8_t)st_->type; memo[ms].has_view = e->has_view; memo[ms].view = view;
            }
            renderer_texture_scale(e->tex, &sc[0], &sc[1]);
            wh[0] = e->tex->width; wh[1] = e->tex->height;
            for (int k = 0; k < nfeedback; k++)
                if (e->tex == feedback_tex[k] && (st_->type == TEXTYPE_2D || st_->type == TEXTYPE_2D_ARRAY ||
                                                  (feedback_type[k] != TEXTYPE_2D && st_->type == feedback_type[k]))) {
                    view = feedback_view[k];
                    if (st_->type == TEXTYPE_2D_ARRAY) view = vk_dummy_view(TEXTYPE_2D_ARRAY);  // (2D snapshot as array: rare)
                }
        }
    }
    if (tex_handle_live(h) && st.spool && tsc < (uint32_t)st.spool->count) {
        NvnSamplerDesc *desc = &((NvnSamplerDesc *)st.spool->entries)[tsc];
#ifndef __APPLE__  // (the temporal upscalers: every Vulkan build)
        const TexBackend *sampled = sampled_texture ? sampled_texture->backend : NULL;
        float bias = stage == 1 && st.ds[0] && st.rt.depth && sampled && sampled->levels > 1 &&
                     !(sampled->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && desc->min_filter >= 2 && !desc->compare_mode
                         ? vk_dlss_surface_lod_bias(st.rt.depth->backend) : 0;
        if (bias < 0) {
            NvnSamplerDesc adjusted = *desc;
            adjusted.backend = NULL;
            float limit = g_vk.props.limits.maxSamplerLodBias;
            adjusted.lod_bias = fmaxf(-limit, fminf(limit, adjusted.lod_bias + bias));
            smp = vk_sampler(&adjusted); // cached by sampler state; the guest descriptor stays untouched
        } else
#endif
            smp = vk_sampler(desc);
    }
    if (!view) view = vk_dummy_view(st_->type);
    if (!smp) smp = vk_default_sampler(true);
    *out = (VkDescriptorImageInfo){smp, view, VK_IMAGE_LAYOUT_GENERAL};
}

// Writes the descriptor set of one stage. gx..gz: compute group counts (driver constants).
// pre_ii: texture descriptors already resolved by the caller (draw: fragment textures, needed earlier for the
// viewport decision), or NULL.
static float g_mirror_w;  // mirror mode's composite: its render target width (rscale[65].x; 0 otherwise)
// Bloom quality (settings bloom_quality; CTOAD_BLOOM_QUALITY=0/1 overrides, for tests): 1 = the composite's smooth
// enlargement of the glow images. A uniform, not a shader variant: changing it builds nothing.
// CTOAD_BLOOM_FLIP_AT=<frame> (tests): the other quality from that frame on - an A/B of the same scene two frames apart.
// CTOAD_BLOOM_QUALITY=2 (tests): the composite leaves the glow out (the difference to a frame with it is the glow).
static float bloom_high(void) {
    static int env = -2;
    static long flip_at = -1;
    if (env == -2) {
        env = getenv("CTOAD_BLOOM_QUALITY") ? atoi(getenv("CTOAD_BLOOM_QUALITY")) : -1;
        flip_at = getenv("CTOAD_BLOOM_FLIP_AT") ? atol(getenv("CTOAD_BLOOM_FLIP_AT")) : 0;
    }
    // (settings: 0 Switch, 1 High, 2 Off - the glow left out of the picture, #123)
    int q = env >= 0 ? env : g_settings.bloom_quality;
    extern uint64_t renderer_present_count(void);
    if (flip_at > 0 && renderer_present_count() >= (uint64_t)flip_at) q = q ? 0 : 1;
    return q >= 2 ? 2.0f : q == 1 ? 1.0f : 0.0f;
}

// The distant view's smooth enlargement (maxwell/translate.c farSample) follows Bloom quality High;
// CTOAD_FARVIEW_QUALITY=0/1 overrides (tests); 2 = a B-spline (softer), 3 = decoded but bilinear.
// CTOAD_FARVIEW_SEQ=<frame>,<mode>,<mode>,... (tests): those modes in turn, each for two frames from that frame
// on - an A/B of the same view.
static float farview_mode(float bq) {
    static int env = -2, nseq;
    static long seq_at;
    static int seq[8];
    if (env == -2) {
        env = getenv("CTOAD_FARVIEW_QUALITY") ? atoi(getenv("CTOAD_FARVIEW_QUALITY")) : -1;
        const char *e = getenv("CTOAD_FARVIEW_SEQ");
        if (e) {
            seq_at = atol(e);
            for (const char *c = strchr(e, ','); c && nseq < 8; c = strchr(c + 1, ',')) seq[nseq++] = atoi(c + 1);
        }
    }
    if (nseq) {
        extern uint64_t renderer_present_count(void);
        uint64_t f = renderer_present_count();
        if (f >= (uint64_t)seq_at) return (float)seq[((f - (uint64_t)seq_at) / 2) % (uint64_t)nseq];
    }
    return env >= 0 ? (float)env : bq > 0.5f && bq < 1.5f ? 1.0f : 0.0f;  // (High only: Off leaves the far view as the Switch)
}

// HUD quality High (settings hud_quality; CTOAD_HUD_QUALITY=0/1 overrides, for tests): the layouts' draws use the
// fragment shader variant that enlarges their textures along smooth edges (ShaderKey hud_filter, maxwell/translate.c
// hudSample), with this strength in rscale[slot].z (CTOAD_HUD_FILTER=<strength>, tests; 0.75 by default: an edge at
// 3x the Switch's size becomes 2.5 times narrower). Off: the game's own programs and sampling, as on the Switch.
// CTOAD_HUD_FLIP_AT=<frame> (tests): the other quality from that frame on.
static float hud_filter_strength(void) {
    static int env = -2;
    static float k;
    static long flip_at;
    if (env == -2) {
        env = getenv("CTOAD_HUD_QUALITY") ? atoi(getenv("CTOAD_HUD_QUALITY")) : -1;
        k = getenv("CTOAD_HUD_FILTER") ? (float)atof(getenv("CTOAD_HUD_FILTER")) : 0.75f;
        flip_at = getenv("CTOAD_HUD_FLIP_AT") ? atol(getenv("CTOAD_HUD_FLIP_AT")) : 0;
    }
    bool on = env >= 0 ? env > 0 : g_settings.hud_quality != 0;
    if (flip_at > 0 && renderer_present_count() >= (uint64_t)flip_at) on = !on;
    return on ? k : 0.0f;
}
static float g_hud_draw_filter;  // (draw_) this draw's: > 0 for a layout's draw at High

static VkDescriptorSet stage_set(Prog *p, VkDescriptorSetLayout layout, uint32_t set, int stage, ShaderInfo *si, const float *rscale_row0,
                                 const float tint[20], uint32_t gx, uint32_t gy, uint32_t gz, const VkDescriptorImageInfo *pre_ii,
                                 const VkImageView *storage_views) {
    VkDescriptorSet ds = dq_mode ? VK_NULL_HANDLE : vk_alloc_set(layout);  // (queued: the recording thread allocates it)
    VkWriteDescriptorSet w[MAX_BIND];
    VkDescriptorBufferInfo bi[MAX_BIND];
    VkDescriptorImageInfo ii[MAX_BIND];
    int n = 0;
    int sg = stage == 1 ? 1 : 0;
    float rs[66][4] = {{1, 1, 0, 0}};  // ([65]: mirror mode, renderer.m)
    if (si->uses_gmem) { gmem_ready(); if (gwin_state == 1) gwin_select(stage); }  // (before cbuf 0: its addresses)
    if (rscale_row0) memcpy(rs[0], rscale_row0, 16);
    rs[65][0] = g_mirror_w;
    for (int i = 0; i < p->nbinds; i++) {
        VkBindingInfo *b = &p->binds[i];
        if (b->set != set) continue;
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = b->binding,
                                      .descriptorCount = 1, .descriptorType = b->type};
        if (b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && b->binding >= 32) {
            int ti = (int)b->binding - 32;
            float sc[2]; uint32_t wh[2];
            if (ti < si->ntex && pre_ii && ti < 64) { ii[n] = pre_ii[ti]; sc[0] = tex_sc[sg][ti][0]; sc[1] = tex_sc[sg][ti][1]; wh[0] = tex_wh[sg][ti][0]; wh[1] = tex_wh[sg][ti][1]; }
            else if (ti < si->ntex) texture_info(stage, si, ti, &ii[n], sc, wh);
            else { ii[n] = (VkDescriptorImageInfo){vk_default_sampler(true), vk_dummy_view(TEXTYPE_2D), VK_IMAGE_LAYOUT_GENERAL}; sc[0] = sc[1] = 1; wh[0] = wh[1] = 0; }
            if (ti < 64) {
                tex_sc[sg][ti][0] = sc[0]; tex_sc[sg][ti][1] = sc[1];
                tex_wh[sg][ti][0] = wh[0]; tex_wh[sg][ti][1] = wh[1];
            }
            w[n].pImageInfo = &ii[n];
        } else if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE && storage_views &&
                   b->binding >= SHADER_IMAGE_BINDING && b->binding - SHADER_IMAGE_BINDING < (uint32_t)si->nimages) {
            ii[n] = (VkDescriptorImageInfo){.imageView = storage_views[b->binding - SHADER_IMAGE_BINDING],
                                            .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
            w[n].pImageInfo = &ii[n];
        } else if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && b->binding < 17) {
            bi[n] = cbuf_info(stage, si, (int)b->binding, gx, gy, gz);
            w[n].pBufferInfo = &bi[n];
        } else if (b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER) {
            bi[n] = b->binding == GFAST_BUFFER_INDEX ? gfast_info() : gmem_info_stage(stage);
            w[n].pBufferInfo = &bi[n];
        } else {
            continue;  // rscale / tint: written below, once the textures (and their scales) are known
        }
        n++;
    }
    if (sg && p->fkey.glow_comp && getenv("CTOAD_HDR_DEBUG")) {  // (CTOAD_HDR_DEBUG=1: each composite program's bindings)
        static const Prog *seen[64];
        static int nseen;
        bool known = false;
        for (int i = 0; i < nseen; i++) known |= seen[i] == p;
        if (!known && nseen < 64) {
            seen[nseen++] = p;
            char list[400] = "";
            for (int i = 0; i < p->nbinds; i++) {
                size_t l = strlen(list);
                snprintf(list + l, sizeof list - l, " %u/%u", p->binds[i].set, p->binds[i].binding);
            }
            LOG("[hdr] composite program fs=%llx: %d bindings (set/binding):%s\n", (unsigned long long)p->code[1], p->nbinds, list);
        }
    }
    for (int i = 0; i < p->nbinds; i++) {
        VkBindingInfo *b = &p->binds[i];
        if (b->set != set || b->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
            (b->binding != 18 && b->binding != 19 && b->binding != HDRC_BUFFER_INDEX && b->binding != GMAP_BUFFER_INDEX)) continue;
        w[n] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = b->binding,
                                      .descriptorCount = 1, .descriptorType = b->type};
        if (b->binding == GMAP_BUFFER_INDEX) {  // (compute) this dispatch's fast-copy table: gfast_prepare
            bi[n] = ubo_span(vk_transient_copy(gmap_tab, sizeof gmap_tab, 256), sizeof gmap_tab);
        } else if (b->binding == 18) {
            // .z: bloom quality High (only the recognised composite reads it: maxwell/translate.c bloomUp)
            // .w: the distant view's smooth enlargement (only that recognised shader reads it: translate.c farSample)
            // (a layout's draw at HUD quality High: .z the enlargement's strength instead - its variant's hudSample)
            float bq = sg ? bloom_high() : 0.0f, fv = sg ? farview_mode(bq) : 0.0f;
            if (sg && p->fkey.hud_filter) bq = g_hud_draw_filter;
            for (int t = 0; t < si->ntex && t < 64; t++) {
                // (the HDR composite: Bloom quality on its glow inputs only - the others read as the game reads them)
                float z = sg && p->fkey.glow_comp ? ((g_glow_inputs >> t) & 1 ? bq : 0.0f) : bq;
                rs[1 + t][0] = tex_sc[sg][t][0]; rs[1 + t][1] = tex_sc[sg][t][1]; rs[1 + t][2] = z; rs[1 + t][3] = fv;
            }
            bi[n] = ubo_span(copy_dedupe(sg ? DEDUPE_RSCALE_F : DEDUPE_RSCALE_V, rs, sizeof rs, 256), sizeof rs);
        } else if (b->binding == HDRC_BUFFER_INDEX) {  // (the HDR composite: translate.c comp_main)
            float k[20];
            comp_hdr_params(k);
            static float dbg_last[8] = {-1};
            if (getenv("CTOAD_HDR_DEBUG") && memcmp(dbg_last, k + 4, sizeof dbg_last)) {  // (CTOAD_HDR_DEBUG=1: each new input layout)
                memcpy(dbg_last, k + 4, sizeof dbg_last);
                LOG("[hdr] composite (frame %llu, %d textures): mode %g peak %g scale %g exposure %g kinds %g %g %g %g %g\n",
                    (unsigned long long)renderer_present_count(), si->ntex, k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7], k[16]);
            }
            bi[n] = ubo_span(vk_transient_copy(k, sizeof k, 256), sizeof k);
        } else {
            float zero[20] = {0};  // (ltint[2].x: the alpha test's reference; ltint[3..4]: translate.c wipeSample)
            bi[n] = ubo_span(copy_dedupe(DEDUPE_TINT, tint ? tint : zero, 80, 256), 80);
        }
        w[n].pBufferInfo = &bi[n];
        n++;
    }
    if (dq_mode) { D_set_writes(set, layout, w, (uint32_t)n); return (VkDescriptorSet)(uintptr_t)(set + 1); }
    if (n) vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
    return ds;
}

// ================================================================== compute
typedef struct { Prog p; ShaderInfo *si; VkPipeline pipe; uint32_t local[3]; bool split_x; } CsProg;

static void build_compute(void *arg) {
    CsProg *cp = arg;
    size_t n = 0;
    uint32_t *spv = vk_glsl_to_spirv(cp->si->msl, STAGE_COMPUTE, "cs", &n);
    if (!spv) { atomic_store(&cp->p.state, 2); return; }
    PipeRecipe recipe = compute_recipe(vk_spirv_last_key, cp->local);
    cp->p.nbinds = vk_reflect(spv, n, cp->p.binds, MAX_BIND);
    if (!compute_bindings_supported(&cp->p)) { free(spv); atomic_store(&cp->p.state, 2); return; }
    cp->p.layout = make_layout(&cp->p, 1, VK_SHADER_STAGE_COMPUTE_BIT, 0);
    bool recordable = pipe_prewarm_enabled && recipe.spv[0];
    VkShaderModule module = vk_module(spv, n);
    if (module) {
        cp->pipe = create_compute_pipeline(module, cp->p.layout, cp->local);
        vkDestroyShaderModule(g_vk.dev, module, NULL);
        atomic_fetch_add(&stat_compiles, 1);
    }
    free(spv);
    if (recordable && cp->pipe) pipe_recipe_remember(&recipe);
    atomic_store(&cp->p.state, cp->pipe ? 1 : 2);
}

#define CS_TAB 2048
static struct CsEnt { uint64_t addr; CsProg *cp; } g_cs_tab[CS_TAB];  // compute programs by code address

static CsProg *compute_program(NvnProgram *np) {
    NvnShaderStage *ss = &np->stages[5];
    if (!ss->code_addr) return NULL;
    struct CsEnt *tab = g_cs_tab;
    int n = g_cs_n;
    for (int i = 0; i < n; i++) if (tab[i].addr == ss->code_addr) return tab[i].cp;
    CsProg *cp = calloc(1, sizeof *cp);
    if (n < CS_TAB) { tab[n].addr = ss->code_addr; tab[n].cp = cp; g_cs_n = n + 1; }
    maxwell_gmem_base = HEAP_BASE;
    maxwell_gmem_size = HEAP_MAX;
    for (int i = 0; i < 3; i++) {
        cp->local[i] = ss->control ? *(const uint32_t *)(ss->control + 0x748 + 4 * i) : 1;
        if (!cp->local[i]) cp->local[i] = 1;
    }
    cp->split_x = compute_split_x(cp->local);
    if (cp->split_x) cp->local[0] /= 3;
    ShaderKey k = {.glsl = 1, .split_compute_x = cp->split_x};
    uint32_t smem = ss->control ? *(const uint32_t *)(ss->control + 0x754) : 0;  // (its shared memory: compute_smem_fit)
    // A saved translation (tcache) whose pipeline was prepared at start: no translation on this thread at its first
    // dispatch (~1-5 ms each, as a stage appears)
    uint64_t cmax = ss->const_offset ? ss->const_offset : 0x10000, tkey = 0;
    if (pipe_prewarm_enabled && tcache_enabled()) {
        size_t n = maxwell_code_extent((const uint8_t *)(uintptr_t)ss->code_addr, cmax, STAGE_COMPUTE);
        uint64_t extra[6] = {n, cp->local[0], cp->local[1], cp->local[2], HEAP_BASE, HEAP_MAX};
        tkey = hash_words(hash_words(maxwell_translator_stamp() ^ 0xC0C0, &k, sizeof k), extra, sizeof extra);
        tkey = hash_words(tkey, (const void *)(uintptr_t)ss->code_addr, n) | 1;
        if (smem) tkey = hash_words(tkey, &smem, sizeof smem) | 1;  // (saved before the size was fitted: not reused)
        static __thread TransEntry got;
        const TransEntry *e = tcache_get(tkey, &got) ? &got : NULL;
        if (e) {
            PipeRecipe recipe = compute_recipe(e->spv[0], cp->local);
            uint32_t slot = compute_warm_slot(pipe_recipe_hash(&recipe));
            if (slot != COMPUTE_WARM_SLOTS && compute_warm[slot].pipe) {
                cp->si = malloc(sizeof *cp->si);
                *cp->si = e->vi;
                cp->p.vi = cp->si;
                const Prog *warm = compute_warm[slot].prog;
                cp->p.nbinds = warm->nbinds;
                memcpy(cp->p.binds, warm->binds, (size_t)warm->nbinds * sizeof warm->binds[0]);
                cp->p.layout = warm->layout;
                cp->p.set_layout[0] = warm->set_layout[0];
                cp->pipe = compute_warm[slot].pipe;
                pipe_recipe_remember(&recipe);
                atomic_store(&cp->p.state, 1);
                return cp;
            }
        }
    }
    pthread_mutex_lock(&translate_lock);
    cp->si = maxwell_translate((const uint8_t *)(uintptr_t)ss->code_addr, cmax, STAGE_COMPUTE, &k);
    pthread_mutex_unlock(&translate_lock);
    compute_smem_fit(cp->si->msl, smem);
    if (tkey && cp->si->msl) tcache_put_compute(tkey, cp->si, vk_spirv_source_key(cp->si->msl, STAGE_COMPUTE));
    cp->p.vi = cp->si;
    if (getenv("CTOAD_LOG_COMPUTE") && ss->control) {  // (control words around the work group size @0x748)
        const uint32_t *cw = (const uint32_t *)(ss->control + 0x730);
        LOG("[compute] cs %llx control @0x730:", (unsigned long long)ss->code_addr);
        for (int i = 0; i < 16; i++) LOG(" %x", cw[i]);
        LOG("\n");
    }
    if (!cp->si->msl) {
        LOG("[compute] translate failed: %s (code %llx)\n", cp->si->error, (unsigned long long)ss->code_addr);
        atomic_store(&cp->p.state, 2);
        return cp;
    }
    if (!compute_local_supported(cp->local)) {
        LOG("[compute] unsupported workgroup %ux%ux%u for code %llx\n", cp->local[0], cp->local[1], cp->local[2],
            (unsigned long long)ss->code_addr);
        atomic_store(&cp->p.state, 2);
        return cp;
    }
    save_glsl(cp->si->msl, ss->code_addr, "cs");
    if (pipe_prewarm_enabled) {
        PipeRecipe recipe = compute_recipe(vk_spirv_source_key(cp->si->msl, STAGE_COMPUTE), cp->local);
        uint32_t slot = compute_warm_slot(pipe_recipe_hash(&recipe));
        if (slot != COMPUTE_WARM_SLOTS && compute_warm[slot].pipe) {
            const Prog *warm = compute_warm[slot].prog;
            cp->p.nbinds = warm->nbinds;
            memcpy(cp->p.binds, warm->binds, (size_t)warm->nbinds * sizeof warm->binds[0]);
            cp->p.layout = warm->layout;
            cp->p.set_layout[0] = warm->set_layout[0];
            cp->pipe = compute_warm[slot].pipe;
            pipe_recipe_remember(&recipe);
            atomic_store(&cp->p.state, 1);
            return cp;
        }
    }
    run_job(build_compute, cp);
    return cp;
}

static void dispatch_compute(uint32_t gx, uint32_t gy, uint32_t gz) {
    snap_reason = "compute"; snapshots_invalidate(NULL);
    g_draw_relaxed = false;
    if (!st.program || !gx || !gy || !gz) return;
    CsProg *cp = compute_program(st.program);
    if (!cp || !built(&cp->p.state, NULL)) { stat_skipped++; return; }
    if (cp->split_x && gx > g_vk.props.limits.maxComputeWorkGroupCount[0] / 3) { stat_skipped++; return; }
    {   // CTOAD_SKIP_CS=<code address hex> | all (debug): skip that compute shader's dispatches, to see what it does
        static uint64_t skip = ~0ull;
        if (skip == ~0ull) {
            const char *e = getenv("CTOAD_SKIP_CS");
            skip = !e ? 0 : !strcmp(e, "all") ? 1 : strtoull(e, NULL, 16);
        }
        if (skip && (skip == 1 || st.program->stages[5].code_addr == skip)) { stat_skipped++; return; }
    }
    if (cp->si->uses_gmem && getenv("CTOAD_LOG_CS_SBUF")) {  // (debug) the storage buffers bound to gmem dispatches
        static uint64_t seen_cs[16];
        static int seen_n[16];
        int k = 0;
        while (k < 15 && seen_cs[k] && seen_cs[k] != st.program->stages[5].code_addr) k++;
        seen_cs[k] = st.program->stages[5].code_addr;
        if (seen_n[k]++ < 24) {
            LOG("[cs] %llx %ux%ux%u:", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
            for (int i = 0; i < 16; i++)
                if (st.sbuf[5][i].addr) LOG(" sb%d %llx+%llx", i, (unsigned long long)st.sbuf[5][i].addr, (unsigned long long)st.sbuf[5][i].size);
            LOG("\n");
        }
    }
    vk_end_pass();
    VkImageView storage_views[SHADER_IMAGE_LIMIT];
    NvnTexture *written[SHADER_IMAGE_LIMIT] = {0};
    for (int i = 0; i < cp->si->nimages; i++) {
        const ShaderImage *img = &cp->si->images[i];
        uint64_t handle = st.img[5][img->slot];
        uint32_t index = handle & 0xFFFFF;
        NvnTexEntry *entry = handle && st.tpool && index < (uint32_t)st.tpool->count ?
                             &((NvnTexEntry *)st.tpool->entries)[index] : NULL;
        const NvnTextureView *view = entry && entry->has_view ? &entry->view : NULL;
        uint32_t format = !entry || !entry->tex ? 0 : view && (view->setmask & 4) ? view->format : entry->tex->format;
        storage_views[i] = entry && entry->tex && (img->access != SHADER_IMAGE_WRITE || !rt_kind(format)) ?
                           vk_storage_view(entry->tex, view, img) : VK_NULL_HANDLE;
        if (!storage_views[i]) {
            static int reports;
            if (reports++ < 16) LOG("[compute] unsupported storage image slot %u, format %#x\n", img->slot, format);
            stat_skipped++;
            return;
        }
        if (img->access != SHADER_IMAGE_READ) written[i] = entry->tex;
    }
    // (the compute queue: a dispatch storing through the fast-copy table only, no textures or images, and no graphics
    // write to game memory still being recorded - its input could be one)
    uint64_t gfx_w = atomic_load(&g_guest_write_seq) > g_gfx_gw_seq ? atomic_load(&g_guest_write_seq) : g_gfx_gw_seq;
    bool on_cq = g_vk.cqueue && gw_guard_on() && gm_state != 1 && !g_debug_frame && cp->si->uses_gmem_map &&
                 cp->si->uses_gmem_store && gfx_w <= submit_seq;
    // (its textures and images: shared with the compute queue - small ones - and not written in the graphics submission
    // being recorded; looked up here, so an upload they need is recorded now, in the graphics queue: then not eligible)
    for (int i = 0; on_cq && i < cp->si->ntex; i++) {
        NvnTexture *t = shader_texture_object(5, &cp->si->tex[i]);
        TexBackend *b = t ? vk_tex(t, false) : NULL;
        on_cq = b && b->shared && b->gfx_wseq <= submit_seq;
        static int nlog = -1;  // CTOAD_LOG_CQ=1: why the first 40 textured dispatches stayed in the graphics queue
        if (nlog < 0) nlog = getenv("CTOAD_LOG_CQ") ? 0 : 40;
        if (!on_cq && nlog < 40 && nlog++ >= 0)
            LOG("[cq] cs %llx tex %d: %ux%u shared %d written %llu (submitted %llu) gpu_owned %d\n",
                (unsigned long long)st.program->stages[5].code_addr, i, t ? t->width : 0, t ? t->height : 0, b ? b->shared : -1,
                (unsigned long long)(b ? b->gfx_wseq : 0), (unsigned long long)submit_seq, b ? b->gpu_owned : -1);
    }
    for (int i = 0; on_cq && i < cp->si->nimages; i++) {
        TexBackend *b = written[i] ? (TexBackend *)written[i]->backend : NULL;  // (a read-only one: not eligible)
        on_cq = b && b->shared && b->gfx_wseq <= submit_seq;
    }
    {   // (stats) why a storing dispatch stayed in the graphics queue
        extern uint64_t prof_cq_not[3];
        if (!on_cq && g_vk.cqueue && gw_guard_on() && cp->si->uses_gmem_store)
            prof_cq_not[!cp->si->uses_gmem_map ? 0 : (cp->si->ntex || cp->si->nimages) ? 1 : 2]++;
    }
    VkCommandBuffer cb = on_cq ? cq_begin() : vk_cmd();
    g_on_cq = on_cq;
    vk_full_barrier(cb);
    if (!on_cq)
        gp_mark(cb, "dispatch %ux%ux%u (local %ux%ux%u) cs %llx gmem %d", gx, gy, gz, cp->local[0], cp->local[1], cp->local[2],
                (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem);
    dl_note("dispatch %ux%ux%u cs %llx gmem %d", gx, gy, gz, (unsigned long long)st.program->stages[5].code_addr, cp->si->uses_gmem);
    nfeedback = 0;
    if (ct_on() || g_debug_frame) {
        LOG("[ct] dispatch cs %llx %ux%ux%u | tex", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz);
        for (int i = 0; i < cp->si->ntex; i++) {
            NvnTexture *t = shader_texture_object(5, &cp->si->tex[i]);
            if (t) LOG(" %s%p/%#x", cp->si->tex[i].is_image ? "I:" : "", (void *)t, t->format);
        }
        LOG("\n");
    }
    if (cp->si->uses_gmem_map) gfast_prepare(cb);
    VkDescriptorSet ds = stage_set(&cp->p, cp->p.set_layout[0], 0, 5, cp->si, NULL, NULL, gx, gy, gz, NULL, storage_views);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cp->p.layout, 0, 1, &ds, 0, NULL);
    vk_checkpoint(cb, "dispatch cs=%llx %ux%ux%u gmem %d", (unsigned long long)st.program->stages[5].code_addr, gx, gy, gz,
                  cp->si->uses_gmem);
    vkCmdDispatch(cb, cp->split_x ? gx * 3 : gx, gy, gz);
    for (int i = 0; i < cp->si->nimages; i++)
        if (written[i]) renderer_mark_gpu_owned(written[i]);
    // (diagnostics) CTOAD_LOG_GPU_WRITES=<frame>: each dispatch storing to game memory in that frame - its shader, size
    // and the storage buffers it may write. CTOAD_GPU_WRITE_NOWAIT=1 or =<cs hex>,...: (experiment) those dispatches'
    // stores don't make the game's fence wait for the GPU (early fences): only right if the CPU never reads them.
    static int gw_init;
    static uint64_t gw_frame, gw_skip[16];
    static int gw_nskip, gw_all;
    if (!gw_init) {
        gw_init = 1;
        const char *e = getenv("CTOAD_LOG_GPU_WRITES");
        gw_frame = e ? strtoull(e, NULL, 10) : 0;
        if ((e = getenv("CTOAD_GPU_WRITE_NOWAIT")) && *e) {
            if (!strcmp(e, "1")) gw_all = 1;
            else for (const char *s = e; *s && gw_nskip < 16; s++) {
                char *end; uint64_t v = strtoull(s, &end, 16);
                if (end != s) gw_skip[gw_nskip++] = v, s = end;
                if (!*s) break;
            }
        }
    }
    uint64_t cs_addr = st.program->stages[5].code_addr;
    if (cp->si->uses_gmem_store && gw_frame && vk_frame_counter() == gw_frame) {
        LOG("[gpu-write] frame %llu cs %llx %ux%ux%u map %d:", (unsigned long long)gw_frame, (unsigned long long)cs_addr, gx, gy,
            gz, cp->si->uses_gmem_map);
        for (int i = 0; i < 16; i++)
            if (st.sbuf[5][i].addr) LOG(" %llx+%llx", (unsigned long long)st.sbuf[5][i].addr, (unsigned long long)st.sbuf[5][i].size);
        LOG(" | tex");
        for (int i = 0; i < cp->si->ntex; i++) {
            NvnTexture *t = shader_texture_object(5, &cp->si->tex[i]);
            if (t) LOG(" %ux%u f%#x fl%#x%s", t->width, t->height, t->format, t->flags,
                       t->backend && ((TexBackend *)t->backend)->scalable ? " rt" : "");
            else LOG(" -");
        }
        LOG("\n");
    }
    bool gw_wait = !gw_all;
    for (int i = 0; i < gw_nskip && gw_wait; i++) if (gw_skip[i] == cs_addr) gw_wait = false;
    // (its stores: through the fast-copy table, guarded - gfast_finish; otherwise the fence waits for the GPU)
    bool guarded = cp->si->uses_gmem_map && cp->si->uses_gmem_store && gfast_finish(cb, gw_wait);
    if (cp->si->uses_gmem_store) { vc_mark_sbufs(5); if (gw_wait && !guarded) vk_note_guest_write_k(2); else prof_gw[2]++; }
    if (on_cq) {
        vk_full_barrier(cb);
        g_on_cq = false;
        cq_submit(cb, gfx_w);
    }
    stat_dispatches++;
    split_if_pending();
}

// ================================================================== draws
static void debug_draw(Prog *pr, CmdRec *r, bool indexed);
static void debug_raw_before(Prog *pr);

// Quads / fans / polygons as a 32-bit triangle index list.
static uint32_t *expand_indices(uint32_t mode, uint32_t count, const void *indices, int itype, uint32_t first, uint32_t *out_count) {
    uint32_t tris = mode == 7 ? count / 4 * 2 : count >= 3 ? count - 2 : 0;
    uint32_t *out = malloc(tris * 3 * 4 + 4);
    uint32_t n = 0;
#define IDX(i) (indices ? (itype == 0 ? ((const uint8_t *)indices)[i] : itype == 1 ? ((const uint16_t *)indices)[i] : ((const uint32_t *)indices)[i]) : first + (i))
    if (mode == 7) {
        for (uint32_t q = 0; q + 3 < count; q += 4) {
            out[n++] = IDX(q); out[n++] = IDX(q + 1); out[n++] = IDX(q + 2);
            out[n++] = IDX(q); out[n++] = IDX(q + 2); out[n++] = IDX(q + 3);
        }
    } else {
        for (uint32_t i = 1; i + 1 < count; i++) { out[n++] = IDX(0); out[n++] = IDX(i); out[n++] = IDX(i + 1); }
    }
#undef IDX
    *out_count = n;
    return out;
}

static bool topology(uint32_t mode, VkPrimitiveTopology *t, uint8_t *cls) {
    switch (mode) {
    case 0: *t = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; *cls = 0; return true;
    case 1: *t = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; *cls = 1; return true;
    case 3: *t = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; *cls = 1; return true;
    case 4: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return true;
    case 5: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; *cls = 2; return true;
    default: *t = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; *cls = 2; return false;
    }
}

// (HUD layer) The game reads its picture while its layouts are in the layer - other than its copy into the window's
// texture: it keeps the frame (a capture drawn again in the next frames, while a stage loads after Mario's death:
// the scene came back for ~0.7 s between the closed wipe and the coin count, as the capture had no wipe in it -
// issue #114). The layer goes into the picture first, as the game had drawn it there
// (hud_flush). A few times a session (title, stage changes, deaths): the HUD stays on the layer otherwise.
// CTOAD_HUD_READ_FLUSH=0: not (as 0.5.4).
static void hud_read_flush(NvnTexture *dst) {
    static int env = -1;
    if (env < 0) { const char *e = getenv("CTOAD_HUD_READ_FLUSH"); env = !e || atoi(e) != 0; }
    if (!env || (dst && dst->window)) return;
    if (in_pass) { vk_end_pass(); st.rt_dirty = true; }
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    hud_flush(cb, hud.target);
    static int n;
    if (n++ < 3)
        LOG("[hud] frame %llu: the game read its picture under the layer (into %ux%u f%#x)\n",
            (unsigned long long)renderer_present_count(), dst ? dst->width : 0, dst ? dst->height : 0, dst ? dst->format : 0);
}
// (what the layer holds belongs to the picture as it is: drawn in this frame, or in an earlier one with the picture
// not drawn into since - a frame the game doesn't draw, where it only keeps its last picture)
static inline bool hud_layer_pending(void) { return hud.on && hud.target && hud.written && hud.written >= hud.drawn; }
static void hud_read_check(Prog *pr) {
    NvnTexture *dst = st.rt.ncolor ? st.rt.color[0] : NULL;
    if (dst == hud.target) return;  // (into the picture itself: begin_pass)
    ShaderInfo *infos[2] = {pr->vi, pr->fi};
    for (int sg = 0; sg < 2; sg++)
        for (int i = 0; i < infos[sg]->ntex; i++)
            if (shader_texture_object(sg, &infos[sg]->tex[i]) == hud.target) { hud_read_flush(dst); return; }
}

static void draw_(CmdRec *r, bool indexed);
static void draw(CmdRec *r, bool indexed) {
    PROF_T0();
    hud_want = hud_redirect();
    draw_(r, indexed);
    dq_mode = false;
    hud_want = false;
    PROF_ADD(prof_draw);
}
static uint64_t prof_tp_;

// (wide screen, draw_) A layout pane that covers the screen: its ui2d vertex uniforms (560 bytes: the projection in
// floats 0-15, the pane's model-view rows 16-27, its rect 132-135: width, height, left, top; y up) put it across all
// of the 16:9 screen's -640..640 (a background band, a dimmer, a fade, a captured image). The scene transitions' masks (a
// hole and the black around it, 5 panes scaled 3 times: each alone wouldn't cover the sides) are ui2d_mask_scale's, not
// stretched: the hole is round.
// tall (optional): it also covers the 16:9 screen's whole height (-360..360) - a background, not a band across it
static float ui2d_ylo, ui2d_yhi;  // (the last pane ui2d_covers_screen found across the screen: its bottom and top, -360..360)
static bool ui2d_is_pane(const float *u, uint64_t size) {
    return u && size == 560 && u[0] > 0 && u[1] == 0 && u[2] == 0 && u[14] == -1 && u[12] == 0 && u[13] == 0;  // (layouts' perspective)
}
static bool ui2d_covers_screen(const float *u, uint64_t size, bool *tall) {
    if (tall) *tall = false;
    ui2d_ylo = ui2d_yhi = 0;
    if (!ui2d_is_pane(u, size)) return false;
    float w = u[132], h = u[133], l = u[134], t = u[135];
    if (!(w > 0) || !(h > 0) || !(w < 1e5f) || !(h < 1e5f)) return false;
    float lo = 1e9f, hi = -1e9f, ylo = 1e9f, yhi = -1e9f;
    for (int i = 0; i < 4; i++) {
        float x = l + (i & 1 ? w : 0), y = t - (i & 2 ? h : 0), X = u[16] * x + u[17] * y + u[19], Y = u[20] * x + u[21] * y + u[23];
        lo = fminf(lo, X), hi = fmaxf(hi, X), ylo = fminf(ylo, Y), yhi = fmaxf(yhi, Y);
    }
    if (tall) *tall = ylo <= -359.0f && yhi >= 359.0f;
    ui2d_ylo = ylo, ui2d_yhi = yhi;
    return lo <= -639.0f && hi >= 639.0f;
}

// ... and one the game draws with the picture's own size (the curtain from the title to the book, hle/ct_fps.c
// slide_calculate): not stretched again - it was in sight as it slid, once its edge was past the 16:9 screen's
static bool ui2d_fits_shape(const float *u, float q) {
    float l = fmaxf(q, 1);  // (1296: the curtain's dashed line)
    return (fabsf(u[132] - 1280 * l) < 1 && fabsf(u[133] - 720 * fmaxf(1 / q, 1)) < 1) || (l > 1 && fabsf(u[132] - 1296 * l) < 1);
}

// (wide screen, draw_) A transition's mask in a picture of another shape (q: its aspect / 16:9): how much larger its
// panes are drawn, the same across and down so that the hole keeps its shape (stretched, the circle was an oval), about
// the pane's own centre (*fx, *fy: 0..1 of the picture), where the game put the hole. Just enough to cover the picture:
// Captain Toad's masks are windows of 512 units or more (512: closed) times their scale, 3; the game over's (WipeMiss)
// 800 x 1600 or more times 2 x 1, a scale no other pane of the game's layouts has. 0: the pane isn't one.
static float ui2d_mask_scale(const float *u, float q, float *fx, float *fy) {
    float sx = hypotf(u[16], u[20]), sy = hypotf(u[17], u[21]);
    bool miss = fabsf(u[16] - 2) < 0.01f && fabsf(u[21] - 1) < 0.01f && fabsf(u[17]) < 0.01f && fabsf(u[20]) < 0.01f;
    // (the others' scale stays 3 - 9 with one in another - and their pieces are 128 units or more: the pulsing rings of the
    // tutorials, 24 units and up to 3.5 times, and the cursor's, up to 2.7, were taken for masks and drawn larger)
    bool three = fabsf(sx - 3) < 0.02f && fabsf(sy - 3) < 0.02f, nine = fabsf(sx - 9) < 0.05f && fabsf(sy - 9) < 0.05f;
    if (!miss) {
        if (!three && !nine) return 0;
        // A mask's own middle is smaller than that while it is nearly closed (its window's size less 512: 83 as a level
        // opens around the player) and belongs to the larger pieces round it: left at its size, it was a square with a
        // gap round it (level 2, 16:10; owner 2026-12-10). It is drawn before them: told by where they were, this frame
        // or the two before.
        static struct { float x, y; uint64_t frame; } seen;
        uint64_t frame = renderer_present_count();
        if (fmaxf(u[132], u[133]) >= 100) seen.x = u[19], seen.y = u[23], seen.frame = frame;
        else if (!seen.frame || frame - seen.frame > 2 || fabsf(u[19] - seen.x) > 40 || fabsf(u[23] - seen.y) > 40) return 0;
    }
    // (half of the outermost one, closed. A mask within it - the level's colour, 3 times 3 - is drawn larger by the same
    // factor: it stops growing once out of a 16:9 picture, and in 32:9 stood still at 70% of the width, then went at once)
    float hw = miss ? 800 : 256 * 3, hh = hw;
    float lx = fmaxf(q, 1), ly = fmaxf(1 / q, 1);  // (the layouts' space: 1280 lx x 720 ly)
    *fx = 0.5f + u[19] / (1280 * lx), *fy = 0.5f - u[23] / (720 * ly);
    return fmaxf(1, fmaxf((640 * lx + fabsf(u[19])) / hw, (360 * ly + fabsf(u[23])) / hh));
}

// (a picture of another shape, draw_) The title's two pictures of the whole 16:9 screen with the logo's art in them
// (Captain Toad's TitleLogo and WindowBoot: NyBGSky, NyWindowBoot): stretched as any background, the art was out of
// shape, and didn't fit the logo's own pane over it. They are drawn in three slices: the middle, with all the art, in
// its own shape; the sky on either side (above and below, in a narrower picture) stretched to the edge. No other layout
// has an uncompressed 1280 x 720 texture (a captured picture has the target's scale, not 1).
static bool ui2d_title_picture(const ShaderInfo *fi) {
    for (int i = 0; i < fi->ntex && i < 64; i++) {
        if (fi->tex[i].type != TEXTYPE_2D || tex_wh[1][i][0] != 1280 || tex_wh[1][i][1] != 720 || tex_sc[1][i][0] != 1 || tex_sc[1][i][1] != 1) continue;
        NvnTexture *t = shader_texture_object(1, &fi->tex[i]);
        if (t && (t->format == 0x25 || t->format == 0x37 || t->format == 0x38)) return true;
    }
    return false;
}
static struct { bool on; float x, y, w, h, zn, zf, q; } title_pic;  // (this draw's viewport, unstretched; the shape / 16:9)
// Slice i (0..2) of it: the viewport and the scissor set. From layout fraction a..b to screen fraction A..B.
static void title_picture_slice(int i) {
    const float q = title_pic.q, l = q > 1 ? q : 1 / q, lo = q > 1 ? 0.31f : 0.02f, hi = q > 1 ? 0.74f : 0.965f;
    float LO = 0.5f + (lo - 0.5f) / l, HI = 0.5f + (hi - 0.5f) / l;
    float a = i == 0 ? 0 : i == 1 ? lo : hi, b = i == 0 ? lo : i == 1 ? hi : 1, A = i == 0 ? 0 : i == 1 ? LO : HI, B = i == 0 ? LO : i == 1 ? HI : 1;
    // unstretched, fraction f of the picture is drawn at 0.5 + (f - 0.5) / l of the viewport: the viewport s times as large
    float s = (B - A) / (b - a) * l, o = A - s * (0.5f + (a - 0.5f) / l);
    float x = title_pic.x, y = title_pic.y, w = title_pic.w, h = title_pic.h;
    VkRect2D r = scissor_rect();
    int32_t c0, c1;
    if (q > 1) {
        c0 = (int32_t)lroundf(x + A * w), c1 = (int32_t)lroundf(x + B * w), x += o * w, w *= s;
        int32_t e = r.offset.x + (int32_t)r.extent.width, n = r.offset.x > c0 ? r.offset.x : c0, m = e < c1 ? e : c1;
        r.offset.x = n, r.extent.width = m > n ? (uint32_t)(m - n) : 0;
    } else {
        c0 = (int32_t)lroundf(y + A * h), c1 = (int32_t)lroundf(y + B * h), y += o * h, h *= s;
        int32_t e = r.offset.y + (int32_t)r.extent.height, n = r.offset.y > c0 ? r.offset.y : c0, m = e < c1 ? e : c1;
        r.offset.y = n, r.extent.height = m > n ? (uint32_t)(m - n) : 0;
    }
    if (!r.extent.width || !r.extent.height) r.offset = (VkOffset2D){0, 0}, r.extent = (VkExtent2D){0, 0};
    set_viewport(x, y, w, h, title_pic.zn, title_pic.zf);
    if (!ss_need(SS_SC, !memcmp(&r, &ss.sc, sizeof r))) return;
    ss.sc = r;
    D_scissor(dq_mode ? vk_cmd_raw() : vk_cmd(), &r);
}

// ---- repeated draws: copied instead of drawn again
// A scene's setup draws a noise volume 64 times into the 64 layers of a 32x32 target, every draw the same (Odyssey 1.4.1,
// every kingdom's arrival, the title and the boot: same program, same constants, same vertices, no textures): a 7x7x7
// cell loop per pixel, ~1.2 ms a draw on an RTX 4090 - about 80 ms of GPU time in one frame, the GPU-side half of every
// kingdom's arrival hitch. A draw whose result can only depend on what is hashed here - no textures, images, global
// memory or discard; one color target, no depth; no blending, every channel written; the whole level covered - and
// whose hash equals the last such draw's, into another layer of the same target level with nothing written anywhere
// since, gets that layer copied in instead: the same bytes the draw would write. Only this program for now
// (REPEAT_FS). CTOAD_REPEAT_DRAWS=0: off.
#define REPEAT_FS 0x6005e82f2a61e98bull
// Frame rates above 60: the game draws a gameplay tick twice or more (the frame interpolation's extra draws), the shadow maps
// each time. (render thread) g_extra_frame: the lists being run are an extra draw's (rqueue.c RQ_EXTRA_FRAME).
// CTOAD_LOG_SHADOW=1: per 600 frames, the shadow maps' draws in first and extra draws, and which layers.
// CTOAD_SHADOW_REUSE=1: an extra draw's shadow map draws and clears are left out - the maps keep what the tick's
// first draw rendered.
static bool g_extra_frame;
void renderer_extra_frame(bool on) { g_extra_frame = on; }
static bool shadow_pass_extra(bool is_clear) {
    NvnTexture *d = st.rt.ncolor ? NULL : st.rt.depth;
    if (!d || d->width != d->height) return false;
    static int log = -1, reuse = -1;
    if (log < 0) log = getenv("CTOAD_LOG_SHADOW") != NULL;
    if (reuse < 0) { const char *e = getenv("CTOAD_SHADOW_REUSE"); reuse = e && atoi(e) != 0; }
    if (log) {
        static uint64_t n[2][2], layers[2], last;
        n[g_extra_frame][is_clear]++;
        if (st.rt.has_dview) layers[g_extra_frame] |= 1ull << (st.rt.dview.min_layer & 63);
        uint64_t f = renderer_present_count();
        if (f >= last + 600) {
            LOG("[shadow] 600 frames: first draws %llu draws %llu clears (layers %llx); extra draws %llu draws %llu clears (layers %llx); target %ux%u" "%s",
                (unsigned long long)n[0][0], (unsigned long long)n[0][1], (unsigned long long)layers[0], (unsigned long long)n[1][0],
                (unsigned long long)n[1][1], (unsigned long long)layers[1], d->width, d->height, "\n");
            memset(n, 0, sizeof n); layers[0] = layers[1] = 0; last = f;
        }
    }
    return reuse && g_extra_frame;
}
static uint64_t g_write_gen;  // anything else that may have written a texture since (draws, clears, copies, dispatches)
static struct { uint64_t key, gen; NvnTexture *tex; uint32_t level, layer; bool valid; } g_repeat;
static uint64_t repeat_key(Prog *pr, CmdRec *r, bool indexed) {
    uint64_t h = hash_words((uint64_t)(uintptr_t)pr, r->x, 4 * sizeof r->x[0]) ^ (uint64_t)indexed;
    for (int sg = 0; sg < 2; sg++) {
        const ShaderInfo *si = sg ? pr->fi : pr->vi;
        for (int k = 0; k < 18; k++) {
            if (!(si->cbuf_mask & (1u << k))) continue;
            Range rg = st.ubuf[sg][k];
            uint64_t n = rg.size < si->cbuf_size[k] ? rg.size : si->cbuf_size[k];
            uint64_t tag[2] = {(uint64_t)(sg * 32 + k), n};
            h = hash_words(h, tag, sizeof tag);
            if (rg.addr && n) h = hash_words(h, (const void *)(uintptr_t)rg.addr, n);
        }
    }
    for (int s = 0; s < st.nstream && s < 16; s++) {
        if (!st.vbuf[s].addr) continue;
        uint64_t n = st.vbuf[s].size < 4096 ? st.vbuf[s].size : 4096;
        h = hash_words(h, (const void *)(uintptr_t)st.vbuf[s].addr, n);
    }
    h = hash_words(h, st.attrib, sizeof st.attrib);
    h = hash_words(h, st.stream, sizeof st.stream);
    h = hash_words(h, st.viewport[0], sizeof st.viewport[0]);
    h = hash_words(h, st.scissor[0], sizeof st.scissor[0]);
    h = hash_words(h, st.ds, sizeof st.ds);
    h = hash_words(h, st.poly, sizeof st.poly);
    return h | 1;
}
static bool repeat_draw(Prog *pr, CmdRec *r, bool indexed) {
    static int on = -1;
    if (on < 0) on = !getenv("CTOAD_REPEAT_DRAWS") || atoi(getenv("CTOAD_REPEAT_DRAWS")) != 0;
    NvnTexture *t = st.rt.ncolor == 1 ? st.rt.color[0] : NULL;
    const ShaderInfo *vi = pr->vi, *fi = pr->fi;
    bool candidate = on && g_cur_fs_hash == REPEAT_FS && t && !st.rt.depth && !g_interp_log && !g_interp_replaying &&
                     vi && fi && !vi->ntex && !fi->ntex && !vi->nimages && !fi->nimages && !vi->uses_gmem && !fi->uses_gmem &&
                     !fi->uses_discard && !((st.color_state[0] & 1) && !rt_kind(t->format)) &&
                     (st.channel_mask & 0xF) == 0xF && (fi->out_mask & 0xF) == 0xF;
    uint32_t level = st.rt.has_cview[0] && (st.rt.cview[0].setmask & 1) ? st.rt.cview[0].base_level : 0;
    uint32_t layer = st.rt.has_cview[0] && (st.rt.cview[0].setmask & 2) ? st.rt.cview[0].min_layer : 0;
    uint32_t w = t ? (t->width >> level ? t->width >> level : 1) : 0, h = t ? (t->height >> level ? t->height >> level : 1) : 0;
    if (candidate)  // (the whole level: viewport and scissor cover it)
        candidate = st.viewport[0][0] <= 0 && st.viewport[0][1] <= 0 && st.viewport[0][2] >= (float)w && st.viewport[0][3] >= (float)h &&
                    st.scissor[0][0] <= 0 && st.scissor[0][1] <= 0 && st.scissor[0][2] >= (int32_t)w && st.scissor[0][3] >= (int32_t)h;
    if (!candidate) { g_write_gen++; g_repeat.valid = false; return false; }
    uint64_t key = repeat_key(pr, r, indexed);
    if (g_repeat.valid && g_repeat.key == key && g_repeat.gen == g_write_gen && g_repeat.tex == t && g_repeat.level == level &&
        g_repeat.layer != layer) {
        TexBackend *b = vk_tex(t, true);
        bool is3d = b->depth > 1;
        uint32_t layers = is3d ? (b->depth >> level ? b->depth >> level : 1) : b->layers;
        if (b->image && layer < layers && g_repeat.layer < layers && !(b->scalable && (b->sx != 1 || b->sy != 1)) && b->width == t->width && b->height == t->height) {
            vk_end_pass();
            VkCommandBuffer cb = vk_cmd();
            vk_full_barrier(cb);
            VkImageCopy c = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, is3d ? 0 : g_repeat.layer, 1},
                             .srcOffset = {0, 0, is3d ? (int32_t)g_repeat.layer : 0},
                             .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, is3d ? 0 : layer, 1},
                             .dstOffset = {0, 0, is3d ? (int32_t)layer : 0}, .extent = {w, h, 1}};
            vkCmdCopyImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, b->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
            vk_full_barrier(cb);
            renderer_mark_gpu_owned(t);
            st.rt_dirty = true;
            static uint64_t copied;
            if (++copied % 1000 == 1) LOG("[vk] repeated draws copied instead of drawn: %llu\n", (unsigned long long)copied);
            return true;  // (the source layer stays valid: the next one may copy it too)
        }
    }
    // drawn: the next identical draw into another layer may copy this one's
    g_write_gen++;
    g_repeat = (typeof(g_repeat)){key, g_write_gen, t, level, layer, true};
    return false;
}

static void draw_(CmdRec *r, bool indexed) {
    if (prof) prof_tp_ = SDL_GetTicksNS();
    g_draw_relaxed = false;
    if (!st.program) { stat_skipped++; return; }
    g_draw_fullscreen = r->x[2] <= 6 && st.rt.ncolor && st.rt.color[0] && st.viewport[0][2] >= st.rt.color[0]->width * 0.9f &&
                        st.viewport[0][3] >= st.rt.color[0]->height * 0.9f;
    g_draw_must_wait = g_draw_fullscreen;
    g_draw_clipped = g_draw_overlay = false;
    if (g_draw_fullscreen) {
        // A viewport can cover the target even when the draw is clipped to a small area.
        bool clipped = st.scissor[0][2] > 0 && st.scissor[0][3] > 0 &&
                       (st.scissor[0][2] < st.rt.color[0]->width * 0.9f || st.scissor[0][3] < st.rt.color[0]->height * 0.9f);
        // An overlay blended over color already drawn in this pass can arrive a frame later.
        bool overlay = in_pass && !st.rt_dirty && pass_color_drawn && st.rt.ncolor == 1 && !st.ds[1] &&
                       (st.color_state[0] & 1) && !rt_kind(st.rt.color[0]->format) && st.blend[0][5] == 1 &&
                       (st.blend[0][2] == 2 || st.blend[0][2] == 6);  // add with One or OneMinusSrcAlpha
        g_draw_clipped = clipped, g_draw_overlay = overlay;
        g_draw_rt_w = st.rt.color[0]->width, g_draw_rt_h = st.rt.color[0]->height, g_draw_rt_fmt = st.rt.color[0]->format;
        g_draw_blend = (st.color_state[0] & 1) | (uint32_t)st.blend[0][1] << 8 | (uint32_t)st.blend[0][2] << 16 | (uint32_t)st.blend[0][5] << 24;
        // A clipped or blended one doesn't hold the picture at any frame rate (was 120 only): a sprite close to the
        // camera covers the target too - a broken box's dust, a capture's effect - and its first build held the whole
        // picture 100-300 ms (owner's handheld, 2026-11-15: 17 frames at a capture, 10 at boxes) where any other new effect
        // just shows up a few frames late. CTOAD_HOLD_OVERLAYS=1: they hold it, as before.
        static int hold_overlays = -1;
        if (hold_overlays < 0) hold_overlays = getenv("CTOAD_HOLD_OVERLAYS") && atoi(getenv("CTOAD_HOLD_OVERLAYS"));
        if (!hold_overlays) g_draw_must_wait = !clipped && !overlay;
    }
    {   // (sync_shaders) a draw that may be drawn once waits while a scene warms up, the others don't
        static int all = -1;
        if (all < 0) { const char *e = getenv("CTOAD_WARMUP_WAIT"); all = e && !strcmp(e, "all"); }
        NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : st.rt.depth;
        bool once = g_draw_fullscreen || !t0 || t0->depth > 1 || (uint64_t)t0->width * t0->height <= 256 * 256;
        g_draw_relaxed = !all && !once && !g_settings.shader_wait;
    }
    ShaderKey vkey, fkey;
    base_keys(&vkey, &fkey);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) fkey.rt_kind[i] = (uint8_t)rt_kind(st.rt.color[i]->format);
    // (HUD quality High: the layouts' draws get the variant that enlarges their textures smoothly - in the vertex key
    // too: the program table keys on it)
    g_hud_draw_filter = ui_mark ? hud_filter_strength() : 0.0f;
    if (g_hud_draw_filter > 0) vkey.hud_filter = fkey.hud_filter = 1;
    {   // The game's HDR composite (scene + glow, tone mapped): the full-screen draw into the picture (R11G11B10F,
        // NVN format 0x3d) and its luma (R8, 0x1). Found by that rather than by its code: it has a dozen versions -
        // by kingdom, and while the camera turns - and two known by hash left Bloom quality and Motion blur doing
        // nothing in most kingdoms. Its variant reads its inputs through bloomUp (translate.c), steered per input below.
        NvnTexture *c0 = st.rt.ncolor == 2 ? st.rt.color[0] : NULL, *c1 = c0 ? st.rt.color[1] : NULL;
        static int comp_on = -1;
        if (comp_on < 0) { const char *e = getenv("CTOAD_GLOW_COMPOSITE"); comp_on = !e || atoi(e) != 0; }
        if (comp_on && g_dbg_exp != 2 && c0 && c1 && c0->format == 0x3d && c1->format == 0x1 && c0->width == c1->width &&
            c0->height == c1->height && g_draw_fullscreen)
            vkey.glow_comp = fkey.glow_comp = 1;
        // Captain Toad's (1.1.0, owner 2026-12-11): one full-screen draw, not blended, into the picture alone (RGB10A2,
        // 0x3d) - the scene (R11G11B10F) and its glow (a quarter of it) times the auto exposure (a 1x1 texture its
        // vertex shader reads), each channel through 1 - a^-x, some levels then through a 3D grading map. The draws
        // after it into the same picture blend (screen effects) and the HUD's are layouts. Its inputs: draw_ below.
        // Only while HDR or a grading slider is on: otherwise the game's own shaders, as in 1.0 (a switch compiles the
        // variants once).
        NvnTexture *p0 = st.rt.ncolor == 1 ? st.rt.color[0] : NULL;
        if (comp_on && g_dbg_exp != 2 && game_is_captain_toad() && p0 && p0->format == 0x3d && g_draw_fullscreen &&
            !(st.color_state[0] & 1) && !ui_mark && ((g_vk.sc_hdr && g_settings.hdr_tonemap) || comp_grade_on()))
            vkey.glow_comp = fkey.glow_comp = 1;
    }
    bool want_soft = false;  // (picked below, once the program's own shadow textures are known)
    // Shadow quality High / Ultra (Captain Toad, owner 2026-12-14): with its shadow map drawn larger - made once, at the
    // start: textures.c shadow_map_drawn_scale - the light pass in its version for it (ShaderKey.shadow_sharp).
    // CTOAD_SHADOW_SHARP=0 (tests): the game's own light pass on the larger map.
    bool want_sharp = false;
    {
        static int env = -2;
        if (env == -2) env = getenv("CTOAD_SHADOW_SHARP") ? atoi(getenv("CTOAD_SHADOW_SHARP")) : 1;
        want_sharp = env != 0 && game_is_captain_toad() && shadow_map_drawn_scale() > 1;
    }
    {   // Shadow edges Soft (settings shadow_soft; CTOAD_SOFT_SHADOW=0/1 overrides, tests): the variant whose shadow-map
        // compares are averaged over a small disc (translate.c softShadow)
        static int env = -2;
        if (env == -2) env = getenv("CTOAD_SOFT_SHADOW") ? atoi(getenv("CTOAD_SOFT_SHADOW")) : -1;
        want_soft = env >= 0 ? env != 0 : g_settings.shadow_soft != 0;
    }
    {   // (#102) a draw into the glow chain drawn larger than the game's (textures.c tex_scalable: its quarter-size
        // R11G11B10F targets at the picture's scale): the variant whose reads cover one game texel each (glowTap)
        NvnTexture *c0 = st.rt.ncolor ? st.rt.color[0] : NULL;
        TexBackend *cb = c0 ? c0->backend : NULL;
        if (c0 && cb && c0->format == 0x3f && c0->width <= 400 && c0->height <= 228 && cb->scalable &&
            (cb->sx > 1.01f || cb->sy > 1.01f) && !fkey.glow_comp)
            vkey.glow_chain = fkey.glow_chain = 1;
    }
    {   // the game's last copy of its picture into the window (through an 8-bit sRGB view): dithered (translate.c
        // rt_kind 3; the picture before it has half floats: textures.c "Banding"). HDR: the window texture has half
        // floats itself (textures.c hdr_window) - sRGB-encoded there without the clamp, highlights above 1 (rt_kind 4).
        for (int i = 0; i < st.rt.ncolor; i++) {
            NvnTexture *t = st.rt.color[i];
            if (t && t->window && t->backend && ((TexBackend *)t->backend)->hdr_window && fkey.rt_kind[i] == 0) fkey.rt_kind[i] = 4;
            if (t && t->window && getenv("CTOAD_HDR_DEBUG")) {
                static int last = -1;
                TexBackend *wb = t->backend;
                int now = (wb ? wb->hdr_able * 4 + wb->hdr_window * 2 : 1) * 8 + fkey.rt_kind[i];
                if (now != last) {
                    last = now;
                    LOG("[hdr] window copy (frame %llu): texture %p %ux%u fmt %#x, backend %s, able %d, float %d, kind %d\n",
                        (unsigned long long)renderer_present_count(), (void *)t, t->width, t->height, t->format, wb ? "yes" : "none",
                        wb ? wb->hdr_able : -1, wb ? wb->hdr_window : -1, fkey.rt_kind[i]);
                }
            }
        }
        bool deband = vk_deband();
        for (int i = 0; deband && i < st.rt.ncolor; i++) {
            NvnTexture *t = st.rt.color[i];
            VkFormat vf = t && st.rt.has_cview[i] && (st.rt.cview[i].setmask & 4) ? vk_format(st.rt.cview[i].format) : VK_FORMAT_UNDEFINED;
            if (t && t->window && fkey.rt_kind[i] == 0 && (vf == VK_FORMAT_R8G8B8A8_SRGB || vf == VK_FORMAT_B8G8R8A8_SRGB))
                fkey.rt_kind[i] = 3;
        }
    }
    // NVN's alpha test (the bound ColorState's byte 2, nvnColorStateSetAlphaTest): a version of the fragment program that
    // discards against st.alpha_ref (translate.c, ShaderKey.alpha_func). The title's dot wipe sweeps its layout's alpha
    // compare over a dot mask; without the test its panes drew whole - sky over the same sky, no dots.
    uint8_t afunc = st.color_state[2];
    if (afunc >= 1 && afunc <= 7) {
        fkey.alpha_func = afunc;
        // (a picture of another shape: the dot wipe's mask read by the screen - translate.c wipeSample, title_pic below)
        fkey.wipe_mask = pass_sx > pass_sy * 1.01f || pass_sy > pass_sx * 1.01f;
        static uint64_t logged[8];
        static int nlog;
        uint64_t fs = st.program ? st.program->stages[1].code_addr : 0;
        bool seen = false;
        for (int i = 0; i < nlog; i++) seen |= logged[i] == fs;
        if (!seen && nlog < 8) {
            logged[nlog++] = fs;
            LOG("[alpha] alpha test func %d for fs %llx (frame %llu)\n", afunc, (unsigned long long)fs,
                (unsigned long long)renderer_present_count());
        }
    }
    Prog *pr = get_program(st.program, &vkey, &fkey);
    // Shadow edges Soft: only a fragment program with a shadow-map compare changes (translate.c: c->soft_shadow is used
    // there alone). Set on every draw's keys, vertex and fragment, it made a variant of every program the game draws -
    // none of them in the shader preparation, which makes the default ones: a new player with Soft on translated
    // ~450 programs and built their pipelines while playing (2026-11-27, the owner's new-game recording: hitches turning
    // the camera at the start; the defaults: 2). The program as prepared first; its soft variant only when its
    // fragment shader has a shadow texture (known once translated - until then, a draw or two with hard edges).
    if (want_soft && pr && pr->fi) {
        bool shadow = false;
        for (int i = 0; i < pr->fi->ntex && !shadow; i++) shadow = pr->fi->tex[i].shadow;
        if (shadow) {
            fkey.soft_shadow = 1;
            Prog *ps = get_program(st.program, &vkey, &fkey);
            if (ps) pr = ps;
            else fkey.soft_shadow = 0;
            static Prog *logged[8];  // (the first programs that get it, once each: the log shows the variant in use)
            static int n;
            bool seen = false;
            for (int i = 0; i < n; i++) seen |= logged[i] == ps;
            if (ps && !seen && n < 8) {
                logged[n++] = ps;
                LOG("[shadow] soft shadow edges for fs %llx (frame %llu)\n", (unsigned long long)ps->code[1],
                    (unsigned long long)renderer_present_count());
            }
        }
    }
    if (want_sharp && pr && pr->fi) {
        bool shadow = false;
        for (int i = 0; i < pr->fi->ntex && !shadow; i++) shadow = pr->fi->tex[i].shadow;
        if (shadow) {
            fkey.shadow_sharp = 1;
            Prog *ps = get_program(st.program, &vkey, &fkey);
            if (ps) pr = ps;
            else fkey.shadow_sharp = 0;
            static Prog *logged[8];
            static int n;
            bool seen = false;
            for (int i = 0; i < n; i++) seen |= logged[i] == ps;
            if (ps && !seen && n < 8) {
                logged[n++] = ps;
                LOG("[shadow] sharper shadow edges (map %gx) for fs %llx\n", shadow_map_drawn_scale(),
                    (unsigned long long)ps->code[1]);
            }
        }
    }
    int program_step = pr ? atomic_load(&pr->step) : PSTEP_DONE;
    // Pipeline replay only needs the program's published metadata. A ready pipeline can draw while the
    // new program instance is still restoring its own libraries.
    bool lookup_warmed = pipe_prewarm_enabled && (program_step == PSTEP_LIBS || program_step == PSTEP_LIBSING);
    if (!pr || (!lookup_warmed && !(pr->huge ? atomic_load(&pr->state) == 1 : built(&pr->state, pr)))) {
        stat_skipped++;
        if (pr && atomic_load(&pr->state) == 2) prog_tell_failure(pr);
        bool t3d = st.rt.ncolor && st.rt.color[0] && st.rt.color[0]->depth > 1;
        static int n3d, log_skips = -1, nskips;  // (CTOAD_LOG_SKIPPED=1: every skipped draw's target, up to 2000)
        if (log_skips < 0) log_skips = getenv("CTOAD_LOG_SKIPPED") && atoi(getenv("CTOAD_LOG_SKIPPED"));
        if (log_skips && nskips++ < 2000) {
            NvnTexture *t0 = st.rt.ncolor ? st.rt.color[0] : st.rt.depth;
            LOG("[draw] skipped %s: vs=%llx fs=%llx target %dx%dx%d fmt %#x (%d color%s)%s%s\n",
                !pr ? "missing" : atomic_load(&pr->state) == 2 ? "failed" : "compiling",
                (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr,
                t0 ? (int)t0->width : 0, t0 ? (int)t0->height : 0, t0 ? (int)t0->depth : 0, t0 ? (unsigned)t0->format : 0,
                st.rt.ncolor, st.rt.depth ? " + depth" : "", g_draw_fullscreen ? ", full screen" : "", g_draw_relaxed ? "" : ", may be drawn once");
        }
        if (g_debug_frame || (t3d && n3d++ < 20))
            LOG("[draw] skipped (program %s): vs=%llx fs=%llx rt %d%s\n", !pr ? "missing" : atomic_load(&pr->state) == 2 ? "failed" : "compiling",
                (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr, st.rt.ncolor,
                st.rt.ncolor && st.rt.color[0] && st.rt.color[0]->depth > 1 ? " (3D target)" : "");
        return;
    }
    g_mirror_w = 0;
    {   // fragment-shader hash: skip lists (debug)
        static uint64_t last_fs, last_hash;
        uint64_t fs = st.program->stages[1].code_addr;
        if (fs != last_fs) {
            last_fs = fs;
            // (cached per program object and code address: hashed byte by byte at every change of fragment shader it was
            // ~2% of the render thread in Metro, where nearly every draw changes it)
            // (by the code address and three words of the code - memory reused for another shader - not by the program
            // object: Odyssey makes its program objects anew, and with it in the key most lookups missed and hashed
            // the 512 bytes again, ~0.4% of the game's CPU time on a handheld PC)
            static struct { uint64_t fs, word[3]; uint64_t hash; } fsc[4096];
            uint32_t slot = (uint32_t)((fs >> 4) * 0x9E3779B97F4A7C15ull >> 52) & 4095;
            uint64_t word[3] = {0};
            if (fs) {
                memcpy(&word[0], (const void *)(uintptr_t)(fs + 0x30), 8);
                memcpy(&word[1], (const void *)(uintptr_t)(fs + 0x130), 8);
                memcpy(&word[2], (const void *)(uintptr_t)(fs + 0x228), 8);
            }
            if (fs && fsc[slot].fs == fs && !memcmp(fsc[slot].word, word, sizeof word)) last_hash = fsc[slot].hash;
            else {
                last_hash = fs ? hmix(1469598103934665603ull, (const void *)(uintptr_t)(fs + 0x30), 0x200) : 0;
                fsc[slot].fs = fs, memcpy(fsc[slot].word, word, sizeof word), fsc[slot].hash = last_hash;
            }
        }
        static uint64_t skip[16];
        static int nskip = -1;
        if (nskip < 0) {
            nskip = 0;
            for (const char *p = getenv("CTOAD_SKIP_FSHASH"); p && *p && nskip < 16;) {
                skip[nskip++] = strtoull(p, (char **)&p, 16);
                while (*p == ',') p++;
            }
        }
        for (int i = 0; i < nskip; i++) if (last_hash == skip[i]) { stat_skipped++; return; }
        static uint64_t skip_vs[16];  // CTOAD_SKIP_VS=<vertex program address hex>[,...] (debug): those draws left out
        static int nskip_vs = -1;
        if (nskip_vs < 0) {
            nskip_vs = 0;
            for (const char *p = getenv("CTOAD_SKIP_VS"); p && *p && nskip_vs < 16;) {
                skip_vs[nskip_vs++] = strtoull(p, (char **)&p, 16);
                while (*p == ',') p++;
            }
        }
        for (int i = 0; i < nskip_vs; i++) if (st.program->stages[0].code_addr == skip_vs[i]) { stat_skipped++; return; }
        if (g_debug_frame && getenv("CTOAD_LOG_FSHASH")) LOG("[fshash] fs=%llx hash %016llx\n", (unsigned long long)fs, (unsigned long long)last_hash);
        g_cur_fs_hash = last_hash;
    }
    if (shadow_pass_extra(false)) return;
    if (repeat_draw(pr, r, indexed)) return;
    if (g_interp_log) {  // (frame interpolation, runtime/nvn/interp.c: the draw's identity across frames)
        // the draw arguments (not the index buffer's address: dynamic geometry's buffers move every frame), the programs
        // and the target's class (format, depth-only, shape - not its size: the game's dynamic resolution changes it)
        uint64_t args[7];
        memcpy(args, r->x, sizeof args);
        if (indexed) args[3] = 0;
        NvnTexture *kt = st.rt.ncolor ? st.rt.color[0] : st.rt.depth;
        uint64_t ids[4] = {st.program->stages[0].code_addr, st.program->stages[1].code_addr,
                           kt ? (uint64_t)kt->format << 32 | (st.rt.ncolor ? 0 : 1u << 31) | (kt->height ? kt->width * 16 / kt->height : 0) : 0, 0};
        // A square depth-only target is a shadow map: which one (and which layer, level) is part of the identity. The
        // game draws its cascades one per frame in turn into the same class of target: paired with the frame before's
        // draws - another cascade - the replay drew this one with a light matrix half-way between the two (Tostarena:
        // a huge dark silhouette on the ground for an in-between, ice with holes - the flicker while the camera moved)
        if (kt && !st.rt.ncolor && kt->width == kt->height)
            ids[3] = (uint64_t)(uintptr_t)kt ^ (uint64_t)(st.rt.has_dview ? st.rt.dview.min_layer | (uint32_t)st.rt.dview.base_level << 16 : 0) << 48;
        // (a shadow pass for interp.c's light rule: a square depth-only target - not the scene's depth pre-pass, whose
        // camera block that rule took for a light's: snapped with a light while the colour pass blended, the pass's
        // depth-equal test failed - a parasol near the camera black in the in-betweens)
        if (!interp_draw(hmix(hmix(1469598103934665603ull, args, sizeof args), ids, sizeof ids), ids[3] != 0)) return;
    }
    // A replay (frame interpolation's in-between) draws with blended uniforms: a shader that stores to game memory would
    // store through addresses / indices blended between two frames - garbage. NVIDIA reported "device fault: address
    // write invalid 0" and lost the device (#40: changing a key bind with 120 FPS interpolation on; #25), AMD crashed in
    // its driver (#19). Replays leave the game's memory alone (as its counters and fences): such draws are not replayed.
    if (g_interp_replaying && (pr->vi->uses_gmem_store || pr->fi->uses_gmem_store)) {
        static uint64_t n;
        if (n++ < 3) LOG("[interp] a draw storing to game memory left out of the in-between (vs %llx fs %llx)\n",
                         (unsigned long long)pr->code[0], (unsigned long long)pr->code[1]);
        stat_skipped++;
        return;
    }
    debug_raw_before(pr);  // (CTOAD_RAW_AT_FS: in any frame, the first draw of that program)
    if (g_draw_fullscreen && st.rt.color[0]->format == 0x3f) dlss_probe_scene(pr->fi);
    if (g_debug_frame) debug_draw(pr, r, indexed);
    else {
        static int log_cubes = -1;  // CTOAD_LOG_CUBES=2: every draw into a cube map, as in a debug frame
        if (log_cubes < 0) log_cubes = getenv("CTOAD_LOG_CUBES") ? atoi(getenv("CTOAD_LOG_CUBES")) : 0;
        static long long log_fs = -1;  // CTOAD_LOG_FS=<fragment program address>: its draws, as in a debug frame
        if (log_fs < 0) { const char *e = getenv("CTOAD_LOG_FS"); log_fs = e ? (long long)strtoull(e, NULL, 16) : 0; }
        bool cube = st.rt.ncolor && st.rt.color[0] && (st.rt.color[0]->target == 8 || st.rt.color[0]->target == 9);
        if ((cube && log_cubes >= 2) || (log_fs && st.program->stages[1].code_addr == (uint64_t)log_fs)) debug_draw(pr, r, indexed);
    }
    if (ct_on()) ct_draw(pr, "draw");
    alias_draw_check();
    if (hud_layer_pending() && !hud_want) hud_read_check(pr);
    resolve_feedback(pr);
    {   // (direct depth reads) a depth / stencil write after this pass sampled its depth: in a new pass
        bool writes_ds = st.rt.depth && ((st.ds[0] && st.ds[1]) || (st.ds[3] && ((st.stencil_mask[0] | st.stencil_mask[1]) & 0xFF)));
        if (writes_ds && in_pass && pass_depth_sampled) { vk_end_pass(); vk_full_barrier(vk_cmd()); st.rt_dirty = true; }
        if (writes_ds) pass_depth_written_next = true;
    }
    snap_reason = "draw-depthwrite";
    if (st.rt.depth && st.ds[0] && st.ds[1]) snapshots_invalidate(st.rt.depth);
    snap_reason = "draw-colorwrite";
    static int per_draw = -1;
    if (per_draw < 0) { const char *e = getenv("CTOAD_SNAP_PER_DRAW"); per_draw = e && atoi(e) != 0; }
    for (int i = 0; i < st.rt.ncolor; i++)
        if (st.rt.color[i] && ((st.channel_mask >> (i * 4)) & 0xF)) {
            bool sampled = false;  // (this draw read it through a snapshot: snapshots_mark_stale)
            for (int k = 0; k < nfeedback && !per_draw && g_dbg_exp != 4; k++) sampled |= feedback_tex[k] == st.rt.color[i];
            for (int k = 0; k < nunread_now && !per_draw && g_dbg_exp != 4; k++) sampled |= unread_now[k] == st.rt.color[i];
            if (sampled) snapshots_mark_stale(st.rt.color[i]);
            else snapshots_invalidate(st.rt.color[i]);
        }
    begin_pass();
    if (pass_depth_written_next) pass_depth_written = true, pass_depth_written_next = false;
    // (the recording thread: from here this draw's calls are queued - not with frame interpolation's replays)
    dq_mode = dq_enabled() && !g_settings.frame_interp;
    VkCommandBuffer cb = dq_mode ? vk_cmd_raw() : vk_cmd();

    uint32_t mode = (uint32_t)r->x[0];
    VkPrimitiveTopology topo;
    uint8_t cls;
    bool native = topology(mode, &topo, &cls);
    if (!native && mode != 6 && mode != 7 && mode != 9) { stat_skipped++; return; }

    uint64_t prof_tk_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_pre += prof_tk_ - prof_tp_;
    // ---- pipeline
    PipeKey k;
    memset(&k, 0, sizeof k);
    uint32_t akind[4] = {0};
    k.prog = pr;
    k.ncolor = pass_ncolor;
    memcpy(k.color, pass_color, sizeof k.color);
    k.depth = pass_depth;
    k.stencil = pass_stencil;
    k.samples = pass_samples;
    for (int i = 0; i < 32; i++) {
        if (!(pr->vi->attr_mask & (1u << i))) continue;
        k.attr_mask |= 1u << i;
        uint32_t a = i < st.nattrib ? st.attrib[i] : 0x2E;
        uint32_t fmt = a & 0xFF, stream = (a >> 8) & 0x1F, off = a >> 13;
        if (i >= st.nattrib || fmt == 0 || stream >= 16) {  // unbound attribute: (0, 0, 0, 1) from a constant stream
            k.attr_fmt[i] = VK_FORMAT_R32G32B32A32_SFLOAT;
            k.attr_bind[i] = ZERO_BINDING;
            k.used_streams |= 1u << ZERO_BINDING;
            continue;
        }
        uint32_t kind;
        k.attr_fmt[i] = vertex_format_supported(vertex_input_format(fmt, &kind));
        akind[i >> 3] |= kind << ((i & 7) * 4);
        k.attr_off[i] = off;
        k.attr_bind[i] = stream;
        k.used_streams |= 1u << stream;
    }
    for (int s = 0; s < 16; s++) {
        if (!(k.used_streams & (1u << s))) continue;
        k.stride[s] = s < st.nstream ? st.stream[s][0] : 0;
        k.divisor[s] = s < st.nstream && k.stride[s] ? st.stream[s][1] : 0;
        if (k.divisor[s] > 1 && !g_vk.divisor) k.divisor[s] = 1;
    }
    for (uint32_t i = 0; i < k.ncolor && i < 8; i++) {
        if (!st.rt.color[i] || k.color[i] == VK_FORMAT_UNDEFINED) continue;
        // Targets the fragment shader doesn't output keep their contents on Metal, but are undefined in Vulkan
        // (NVIDIA writes black): mask them. Foliage depth pre-passes left black silhouettes (user 2026-10-08).
        k.write_mask[i] = ((pr->fi->out_mask >> (i * 4)) & 0xF) ? (st.channel_mask >> (i * 4)) & 0xF : 0;
        if (((st.color_state[0] >> i) & 1) && !rt_kind(st.rt.color[i]->format)) {
            k.blend_on |= (uint8_t)(1u << i);
            memcpy(k.blend[i], st.blend[i], 8);
        }
    }
    if (pass_hud) {
        uint8_t on = k.blend_on & 1;
        hud_blend(k.blend[0], &on, &k.write_mask[0]);
        k.blend_on = (uint8_t)((k.blend_on & ~1u) | on);
    }
    k.a2c = st.ms[0xC] != 0;
    k.topo_class = cls;
    k.poly_fill = st.poly[2] != 1;
    {   // depth clamp (bit 1): CTOAD_DEPTH_CLAMP=0 leaves it out (as before)
        static int clamp_on = -1;
        if (clamp_on < 0) { const char *e = getenv("CTOAD_DEPTH_CLAMP"); clamp_on = !e || atoi(e) != 0; }
        if (st.depth_clamp && clamp_on && g_vk.features_depth_clamp) k.poly_fill |= 2;
    }
    bool recordable = pipe_prewarm_enabled && pr->spv_key[0] && pr->spv_key[1];
    PipeRecipe recipe;
    if (recordable) recipe = pipe_recipe(&k);
    uint64_t ph = recordable ? pipe_recipe_hash(&recipe) : hash_words(0xcbf29ce484222325ull, &k, sizeof k);
    if (!ph) ph = 1;
    uint32_t pslot = pipe_slot(ph);
    if (pslot == PIPE_TAB) {
        static int full;
        if (!full++) LOG("[vk] pipeline table full (%d)\n", PIPE_TAB);
        stat_skipped++;
        return;
    }
    Pipe *pp = pipe_tab[pslot].pipe;
    if (!pp) {
        if (lookup_warmed && !(pr->huge ? atomic_load(&pr->state) == 1 : built(&pr->state, pr))) {
            stat_skipped++;
            return;
        }
        // (the start-up warm-up still going in the background: the slot claimed under its lock, found again there -
        // it may have taken this one for another pipeline, or added this one meanwhile)
        bool warm_bg = atomic_load_explicit(&g_warm_bg, memory_order_acquire);
        if (warm_bg) {
            pthread_mutex_lock(&warm_lock);
            pslot = pipe_slot(ph);
            pp = pslot == PIPE_TAB ? NULL : pipe_tab[pslot].pipe;
            if (pslot == PIPE_TAB || pp) {
                pthread_mutex_unlock(&warm_lock);
                if (!pp) { stat_skipped++; return; }
                goto have_pipe;
            }
        }
        pp = calloc(1, sizeof *pp);
        pp->k = k;
        pipe_tab[pslot].key = ph;
        pipe_tab[pslot].pipe = pp;
        if (warm_bg) pthread_mutex_unlock(&warm_lock);
        static int logp = -1;
        if (logp < 0) logp = getenv("CTOAD_LOG_PROGS") != NULL;
        if (logp) LOG("[prog] pipe vs=%llx fs=%llx frame %llu ready %d\n", (unsigned long long)pr->code[0],
                      (unsigned long long)pr->code[1], (unsigned long long)renderer_present_count(), atomic_load(&pr->state));
        // (the huge shader: its link too on a worker, its draws skipped until it is ready. Linked here, on the render
        // thread, it stopped the picture for 40-70 s at a scene's first frames on RTX 50-series cards - one core
        // busy, "no draw waiting for shaders" - twice in a 2026-11-28 player's log (RTX 5070 Ti, game 1.0.0), and
        // kertel1991's (#188, RTX 5080) never came back; an RTX 4090 links it at once)
        // (a fill mode whose library this program has no version of yet - a shadow map's depth clamp, see FillRec: made
        // on a worker as the huge shader's link, the draws skipped meanwhile. Compiled here, six of them stopped the
        // picture for 30 s on an RTX 5070 Ti, #160)
        // A prepared one (saved binary, or the pipeline cache) is taken here at once: a shadow left out for a frame at
        // every scene's start otherwise. (CTOAD_FILL_LIB_INLINE=1: compiled here, as before - tests.)
        static int fill_inline = -1;
        if (fill_inline < 0) fill_inline = getenv("CTOAD_FILL_LIB_INLINE") && atoi(getenv("CTOAD_FILL_LIB_INLINE"));
        int fill = k.poly_fill & 3;
        bool fill_lib_due = !pr->huge && !fill_inline && g_vk.gpl && !pr->no_gpl && pr->lib_fs && !pr->lib_pr[fill];
        if (fill_lib_due && g_pcache_had_data) {  // (the cached-only lookup: with a pipeline cache from before only, see shader_lib_make)
            t_cached_takes_binary = true;
            VkPipeline lib = shader_lib(pr, false, fill, true);
            t_cached_takes_binary = false;
            // (a worker making it meanwhile gets the same library: shader_lib shares one per content, slib_claim)
            if (lib) { if (!pr->lib_pr[fill]) pr->lib_pr[fill] = lib; fill_lib_due = false; fill_record(pr, fill); }
        }
        if (fill_lib_due) {
            static int n;
            if (n++ < 8) LOG("[shader] program fs=%llx: its %s library is made on a worker (its draws skipped until then)\n",
                             (unsigned long long)pr->code[1], fill & 2 ? "depth-clamp (shadow map)" : "line-mode");
        }
        if (pr->huge || fill_lib_due) { pp->async_link = true; queue_job(link_or_build_pipeline, pp, 0); }
        else if (g_vk.gpl && link_pipeline(pp)) {}
        else if (!sync_shaders()) queue_job(build_pipeline, pp, 0);
        else run_job(build_pipeline, pp);
    }
have_pipe:
    if (!(pr->huge || pp->async_link ? atomic_load(&pp->state) == 1 : built(&pp->state, pr))) { stat_skipped++; return; }
    if (recordable && !pp->recorded) {
        pipe_recipe_remember(&recipe);
        pp->recorded = true;
    }
    ss_enabled();
    if (ss_need(SS_PIPE, ss.pipe == pp->pipe)) { ss.pipe = pp->pipe; D_bind_pipeline(cb, pp->pipe); }
    if (k.attr_mask && ss_need(SS_AK, !memcmp(ss.ak, akind, sizeof akind))) {
        memcpy(ss.ak, akind, sizeof akind);
        D_push_constants(cb, pr->layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof akind, akind);
    }
    uint64_t prof_td_ = prof ? SDL_GetTicksNS() : 0;
    if (prof) prof_key += prof_td_ - prof_tk_;

    // ---- depth / stencil (dynamic)
    static int nodt = -1;
    if (nodt < 0) nodt = getenv("CTOAD_NO_DEPTH_TEST") != NULL;
    bool dt = st.ds[0] && !nodt && pass_depth;
    if (ss_need(SS_DT, ss.dt == (VkBool32)dt)) { ss.dt = dt; D_dyn(cb, DQD_DT, dt); }
    VkBool32 dw = dt && st.ds[1];
    if (ss_need(SS_DW, ss.dw == dw)) { ss.dw = dw; D_dyn(cb, DQD_DW, dw); }
    uint8_t dfunc = st.ds[2];
    {   // CTOAD_DEPTH_FUNC_MAP=from:to (debug): run NVN depth func `from` as `to`
        static int map_from = -1, map_to;
        if (map_from < 0) { const char *e = getenv("CTOAD_DEPTH_FUNC_MAP"); map_from = 0; if (e) sscanf(e, "%d:%d", &map_from, &map_to); }
        if (map_from && dfunc == map_from) dfunc = (uint8_t)map_to;
    }
    VkCompareOp dop = dt ? compare_fn(dfunc) : VK_COMPARE_OP_ALWAYS;
    // EQUAL against a depth pre-pass written by a different vertex shader (foliage, trees) needs both shaders to land
    // on identical depths. They do since the translator stopped using unpackHalf2x16 (NVIDIA ran the half math after
    // it in fp16, differently per shader: black slashes in foliage). CTOAD_VK_EQUAL_TOL=1 brings back the old
    // workaround: LESS_OR_EQUAL with a few ulps of bias towards the camera, which also let walls paint over the
    // plants stuck flat on them (beach) - so it is off.
    static int tol = -1;
    if (tol < 0) tol = getenv("CTOAD_VK_EQUAL_TOL") != NULL;
    bool equal_tol = dop == VK_COMPARE_OP_EQUAL && tol;
    if (equal_tol) dop = VK_COMPARE_OP_LESS_OR_EQUAL;
    if (ss_need(SS_DOP, ss.dop == dop)) { ss.dop = dop; D_dyn(cb, DQD_DOP, dop); }
    bool sten = st.ds[3] && pass_stencil;
    if (ss_need(SS_STEN, ss.sten == (VkBool32)sten)) { ss.sten = sten; D_dyn(cb, DQD_STEN, sten); }
    if (sten) {
        uint32_t ops = st.ds[5] | st.ds[6] << 8 | st.ds[7] << 16;
        for (int f = 0; f < 2; f++) {
            uint32_t o = f ? ops >> 12 : ops;
            VkStencilFaceFlags face = f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
            uint32_t v[7] = {stencil_op(o & 0xF), stencil_op((o >> 8) & 0xF), stencil_op((o >> 4) & 0xF),
                             compare_fn(f ? st.ds[4] >> 4 : st.ds[4] & 0xF), st.stencil_vmask[f] & 0xFF, st.stencil_mask[f] & 0xFF,
                             st.stencil_ref[f]};
            if (!ss_need(f ? SS_SFACE1 : SS_SFACE0, !memcmp(v, ss.sface[f], sizeof v))) continue;
            memcpy(ss.sface[f], v, sizeof v);
            D_stencil(cb, face, v);
        }
    }
    if (ss_need(SS_BC, !memcmp(ss.bc, st.blend_color, sizeof ss.bc))) { memcpy(ss.bc, st.blend_color, sizeof ss.bc); D_blend_constants(cb, st.blend_color); }

    // ---- rasterizer
    uint8_t cull = st.poly[0];
    if (vkey.flip_x) cull = 0;  // (mirror mode's composite: one full-screen quad, either winding)
    VkCullModeFlags cm = cull == 1 ? VK_CULL_MODE_FRONT_BIT : cull == 2 ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    if (ss_need(SS_CULL, ss.cull == cm)) { ss.cull = cm; D_dyn(cb, DQD_CULL, cm); }
    bool ccw = st.poly[1] == 1;
    static int flipw = -1;  // CTOAD_VK_FLIP_WINDING: invert the front-face mapping (A/B against Metal)
    if (flipw < 0) flipw = getenv("CTOAD_VK_FLIP_WINDING") != NULL;
    bool front_ccw = (ccw != vkey.flip_y) != (flipw != 0);
    VkFrontFace ff = front_ccw ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    if (ss_need(SS_FF, ss.ff == ff)) { ss.ff = ff; D_dyn(cb, DQD_FF, ff); }
    VkPrimitiveTopology tp = native ? topo : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    if (ss_need(SS_TOPO, ss.topo == tp)) { ss.topo = tp; D_dyn(cb, DQD_TOPO, tp); }
    VkBool32 pre = st.prim_restart && native && (mode == 3 || mode == 5);
    if (ss_need(SS_PRE, ss.pre == pre)) { ss.pre = pre; D_dyn(cb, DQD_PRE, pre); }
    {
        float f[3] = {0, 0, 0};
        static int off = -1;
        if (off < 0) off = getenv("CTOAD_NO_DEPTH_BIAS") != NULL;
        bool on = (st.poly[3] & 4) && !off;
        if (on) memcpy(f, st.poly_offset, sizeof f);
        if (equal_tol) { f[1] -= 8; on = true; }  // (see the EQUAL comment above: a few depth ulps nearer)
        // Shadow quality High / Ultra (Captain Toad): the shadow map drawn with a slope-scaled depth bias, in place of
        // the light pass's normal offset (taken out there: translate.c cbuf_ref). CTOAD_SHADOW_BIAS=slope,constant.
        static int sb = -1;
        static float sb_slope = 4.0f, sb_const = 16.0f;  // (1.5, 4: lines of acne on lit faces - owner 2026-12-14)
        if (sb < 0) {
            const char *e = getenv("CTOAD_SHADOW_SHARP");
            sb = !(e && atoi(e) == 0) && game_is_captain_toad();
            const char *b = getenv("CTOAD_SHADOW_BIAS");
            if (b) sscanf(b, "%f,%f", &sb_slope, &sb_const);
            if (sb) LOG("[shadow] shadow map depth bias: slope %.2f, constant %.1f\n", sb_slope, sb_const);
        }
        if (sb && st.rt.depth && st.rt.depth->backend && ((TexBackend *)st.rt.depth->backend)->shadow) {
            f[0] += sb_slope, f[1] += sb_const;
            on = true;
        }
        if (ss_need(SS_DBE, ss.dbe == (VkBool32)on)) { ss.dbe = on; D_dyn(cb, DQD_DBE, on); }
        if (ss_need(SS_DB, !memcmp(ss.db, f, sizeof f))) { memcpy(ss.db, f, sizeof f); D_depth_bias(cb, f[1], f[2], f[0]); }
    }

    // ---- textures first (their scales feed the widescreen decision and the rscale table), then the viewport
    float *vp = st.viewport[0];
    float zn = st.depth_range[0][0], zf = st.depth_range[0][1];
    vp_sx = pass_sx; vp_sy = pass_sy; vp_ox = 0; vp_oy = 0;
    // (the fragment shaders' tint uniform - recolouring a draw - stays off: nothing sets it for Odyssey; kept in the
    // shaders so their translation, and with it the shader caches, stays as it is)
    float tint[20] = {0};
    tint[8] = st.alpha_ref;  // (ltint[2].x: translate.c, ShaderKey.alpha_func)
    // fragment textures are bound before deciding the viewport (tex_sc / tex_wh), rscale depends on the decision:
    // build the vertex set now and the fragment set after the decision (stage_set fills tex_sc for stage 1).
    if (prof) prof_dyn += SDL_GetTicksNS() - prof_td_;
    PROF_T0();
    VkDescriptorSet vset = stage_set(pr, pr->set_layout[0], 0, 0, pr->vi, NULL, NULL, 0, 0, 0, NULL, NULL);
    PROF_ADD(prof_sets);
    VkDescriptorImageInfo fii[64];
    uint64_t prof_tx_ = prof ? SDL_GetTicksNS() : 0;
    {   // CTOAD_LOG_RT_DRAWS=<target's address, hex>[:<every N frames, default 60>] (debug): the draws into the colour
        // target at that address - shaders, vertices, and each texture the fragment shader samples (a height map the
        // game reads on the CPU: what is it made from)
        static uint64_t want = ~0ull, every = 60;
        if (want == ~0ull) {
            const char *e = getenv("CTOAD_LOG_RT_DRAWS");
            unsigned long long a = 0, n = 0;
            if (e && sscanf(e, "%llx:%llu", &a, &n) >= 1 && n) every = n;
            want = a;
        }
        NvnTexture *t0 = want && st.rt.ncolor ? st.rt.color[0] : NULL;
        if (t0 && t0->addr == want && renderer_present_count() % every == 0) {
            LOG("[rt-draw] frame %llu into %llx %ux%u fmt %#x: vs %llx fs %llx, %d vertices%s, blend %d, %d textures\n",
                (unsigned long long)renderer_present_count(), (unsigned long long)t0->addr, t0->width, t0->height, t0->format,
                (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr,
                (int)r->x[2], indexed ? " (indexed)" : "", (int)(st.color_state[0] & 1), pr->fi->ntex);
            for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
                int slot = ((int)pr->fi->tex[i].handle_offset - 0x20) / 8;
                uint64_t h = (slot >= 0 && slot < 32) ? st.tex[1][slot] : 0;
                uint32_t tic = h & 0xFFFFF;
                NvnTexture *x = tex_handle_live(h) && st.tpool && tic < (uint32_t)st.tpool->count ? ((NvnTexEntry *)st.tpool->entries)[tic].tex : NULL;
                TexBackend *xb = x ? x->backend : NULL;
                LOG("[rt-draw]   texture %d (slot %d, handle %llx): %s %llx %ux%u fmt %#x%s%s%s\n", i, slot, (unsigned long long)h,
                    !h ? "NOT BOUND (handle 0)" : !x ? "NO TEXTURE at that pool id" : "texture", (unsigned long long)(x ? x->addr : 0),
                    x ? x->width : 0, x ? x->height : 0, x ? x->format : 0, x && !xb ? ", no GPU image yet" : "",
                    xb && xb->gpu_owned ? ", GPU-drawn" : "", xb && !xb->gpu_owned && xb->uploaded ? ", uploaded from memory" : "");
            }
        }
    }
    {   // CTOAD_LOG_BLOOM_CHAIN=<frame> (debug): that frame's draws into the glow chain's small R11G11B10F targets
        // and the draws that read them - target, shaders, and each sampled texture's size. CTOAD_LOG_SMALL_TARGETS=
        // <frame>: every draw into a 16:9 target smaller than the game's picture (its reduced-size passes) instead.
        static long at = -2;
        static int small = 0;
        if (at == -2) {
            at = getenv("CTOAD_LOG_BLOOM_CHAIN") ? atol(getenv("CTOAD_LOG_BLOOM_CHAIN")) : -1;
            if (getenv("CTOAD_LOG_SMALL_TARGETS")) at = atol(getenv("CTOAD_LOG_SMALL_TARGETS")), small = 1;
        }
        {   // CTOAD_LOG_SHOT_DRAWS=1 (debug): the screenshot key also logs every draw of the frame after it (small = 2)
            // - for what a test can't reach, like Moe-Eye's sunglasses
            static int shot_draws = -1;
            if (shot_draws < 0) shot_draws = getenv("CTOAD_LOG_SHOT_DRAWS") != NULL;
            extern char g_window_shot_request[256];
            if (shot_draws && g_window_shot_request[0] && at != (long)renderer_present_count() + 1) {
                at = (long)renderer_present_count() + 1, small = 2;
                LOG("[shot-draws] frame %ld: settings bloom %d, motion blur %d\n", at, g_settings.bloom_quality, g_settings.motion_blur);
            }
        }
        NvnTexture *t0 = at > 0 && st.rt.ncolor ? st.rt.color[0] : NULL;
        if (t0 && renderer_present_count() == (uint64_t)at) {
            bool chain = small == 2 ? true
                       : small ? t0->width < 1600 && t0->width >= 8 && fabsf((float)t0->width / t0->height - 1.7778f) < 0.07f
                               : t0->format == 0x3f && t0->width <= 400 && t0->height <= 228;
            char tx[600] = "";
            size_t o = 0;
            for (int i = 0; i < pr->fi->ntex && i < 8; i++) {
                int slot = ((int)pr->fi->tex[i].handle_offset - 0x20) / 8;
                uint64_t h = (slot >= 0 && slot < 32) ? st.tex[1][slot] : 0;
                uint32_t tic = h & 0xFFFFF;
                NvnTexture *x = tex_handle_live(h) && st.tpool && tic < (uint32_t)st.tpool->count ? ((NvnTexEntry *)st.tpool->entries)[tic].tex : NULL;
                if (!small && x && x->format == 0x3f && x->width <= 400 && x->height <= 228) chain = true;
                if (x && o < sizeof tx - 64)
                    o += snprintf(tx + o, sizeof tx - o, " t%d=%llx %ux%u f%#x lv%u", slot, (unsigned long long)x->addr, x->width,
                                  x->height, x->format, x->levels);
            }
            if (chain) {
                TexBackend *b0 = t0->backend;
                LOG("[bloom-chain] into %llx %ux%u f%#x lv%u vp %ux%u: fs %llx, blend %d, comp %d chain %d, scaled %.2f, rts %d;%s\n",
                    (unsigned long long)t0->addr, t0->width, t0->height, t0->format, t0->levels, st.viewport[0][2],
                    st.viewport[0][3], (unsigned long long)st.program->stages[1].code_addr, (int)(st.color_state[0] & 1),
                    (int)pr->fkey.glow_comp, (int)pr->fkey.glow_chain, b0 ? b0->sx : 0.0f, st.rt.ncolor, tx);
            }
        }
    }
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
        float sc[2]; uint32_t wh[2];
        texture_info(1, pr->fi, i, &fii[i], sc, wh);
        tex_sc[1][i][0] = sc[0]; tex_sc[1][i][1] = sc[1]; tex_wh[1][i][0] = wh[0]; tex_wh[1][i][1] = wh[1];
    }
    g_glow_inputs = g_light_inputs = 0;
    if (pr->fkey.glow_comp && st.rt.color[0]) {
        // The composite's inputs by their size against the picture's (all R11G11B10F, NVN 0x3f): a quarter is the glow
        // (Bloom quality steers it: stage_set), a half the blurred copy it mixes in while the camera turns, the
        // picture's own size the sharp scene. Motion blur off: the sharp scene in the blurred copy's place (#123).
        uint32_t w = st.rt.color[0]->width, h = st.rt.color[0]->height;
        int blurred = -1, sharp = -1;
        for (int i = 0; i < pr->fi->ntex && i < 64; i++) {
            NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
            if (!t || t->format != 0x3f || pr->fi->tex[i].type != TEXTYPE_2D) continue;
            g_light_inputs |= 1ull << i;
            if (t->width * 4 == w && t->height * 4 == h) g_glow_inputs |= 1ull << i;
            else if (t->width * 2 == w && t->height * 2 == h) blurred = i;
            else if (t->width == w && t->height == h) sharp = i;
        }
        if (!g_settings.motion_blur && blurred >= 0 && sharp >= 0) {
            fii[blurred] = fii[sharp];
            tex_sc[1][blurred][0] = tex_sc[1][sharp][0], tex_sc[1][blurred][1] = tex_sc[1][sharp][1];
            tex_wh[1][blurred][0] = tex_wh[1][sharp][0], tex_wh[1][blurred][1] = tex_wh[1][sharp][1];
        }
    }
    if (prof) prof_tex += SDL_GetTicksNS() - prof_tx_;
    if (fabsf(pass_sx - pass_sy) > 0.01f * pass_sy && st.rt.ncolor && renderer_texture_presented(st.rt.color[0])) {
        // Draws into the swapchain image (see renderer.m): composites fill the window, UI goes in a centred 16:9 box.
        // (The screen is the window's crop: in handheld mode the game shows the 1280x720 corner of its 1600x900 window
        // texture - a scene copy of that size is a composite too.)
        extern void renderer_present_crop(float crop[4]);
        float pc[4];
        renderer_present_crop(pc);
        uint32_t scr_w = (uint32_t)(pc[2] * st.rt.color[0]->width + 0.5f), scr_h = (uint32_t)(pc[3] * st.rt.color[0]->height + 0.5f);
        bool reads_scene = false;
        for (int i = 0; i < pr->fi->ntex && i < 64; i++)
            if ((tex_sc[1][i][0] != 1 || tex_sc[1][i][1] != 1) && tex_wh[1][i][0] == scr_w && tex_wh[1][i][1] == scr_h)
                reads_scene = true;
        bool fullscreen_quad = r->x[2] <= 6 && st.viewport[0][0] == 0 && st.viewport[0][1] == 0 &&
                               st.viewport[0][2] >= scr_w && st.viewport[0][3] >= scr_h;
        bool fullscreen_fill = pr->fi->ntex == 0 && fullscreen_quad;
        if (fullscreen_quad && !reads_scene && pr->fi->ntex == 1 && (tex_sc[1][0][0] != 1 || tex_sc[1][0][1] != 1)) reads_scene = true;
        static uint64_t wide_frame = ~0ull;
        if (reads_scene) wide_frame = renderer_present_count();
        bool fade_fill = false;
        if (fullscreen_fill && st.ubuf[1][0].addr && st.ubuf[1][0].size >= 12) {
            const float *c = (const float *)(uintptr_t)st.ubuf[1][0].addr;
            bool black = c[0] < 0.01f && c[1] < 0.01f && c[2] < 0.01f, white = c[0] > 0.99f && c[1] > 0.99f && c[2] > 0.99f;
            fade_fill = black || white;
        }
        bool composite = reads_scene || fade_fill || (fullscreen_fill && wide_frame == renderer_present_count());
        if (!composite) wide_frame = ~0ull;
        if (!composite) {
            int pw, ph;
            pass_size(&pw, &ph);
            float u = fminf(pass_sx, pass_sy);
            vp_sx = vp_sy = u;
            vp_ox = (pw - st.rt.color[0]->width * u) * 0.5f;
            vp_oy = (ph - st.rt.color[0]->height * u) * 0.5f;
        }
    }
    {
        // wide screen: the layouts' projection shows the 16:9 screen (-640..640) in the
        // middle of a wider target. A pane that covers it (ui2d_covers_screen) gets the viewport stretched by the
        // target's shape about the centre: it covers the whole width again. In a narrower target (16:10, 4:3) the HUD is
        // made shorter : a pane that covers the whole screen (a background) is stretched by the shape
        // vertically, covering the whole height again - not a band across it (the pause menu's footer: stretched, it
        // left its text above it).
        float k = 1.0f, ky = 1.0f, about_x = 0.5f, about_y = 0.5f;  // (stretched about this point of the picture)
        title_pic.on = false;
        bool tall = false;
        int band = 0;
        // (only a draw whose vertex shader reads those uniforms is a pane: the layouts' effects - the coin counter's flash -
        // come with the last pane's still bound, and after a magnified one they were drawn larger and out of place)
        const float *pane = (pr->vi->cbuf_mask >> 3) & 1 ? (const float *)(uintptr_t)st.ubuf[0][0].addr : NULL;
        float mask = 0;
        if ((pass_sx > pass_sy * 1.01f || pass_sy > pass_sx * 1.01f) && ui2d_is_pane(pane, st.ubuf[0][0].size) &&
            (mask = ui2d_mask_scale(pane, pass_sx / pass_sy, &about_x, &about_y)) > 0) {
            k = ky = mask;
        } else if ((pass_sx > pass_sy * 1.01f || pass_sy > pass_sx * 1.01f) &&
                   ui2d_covers_screen(pane, st.ubuf[0][0].size, &tall) &&
                   !ui2d_fits_shape(pane, pass_sx / pass_sy)) {
            if (tall && ui2d_title_picture(pr->fi)) title_pic.on = true;
            else if (pass_sx > pass_sy) k = pass_sx / pass_sy;
            else if (tall) ky = pass_sy / pass_sx;
            else if (ui2d_ylo <= -359.0f && ui2d_yhi < 200.0f) band = 1;   // (a band along the HUD's bottom edge)
            else if (ui2d_yhi >= 359.0f && ui2d_ylo > -200.0f) band = 2;   // (... its top edge)
        }
        {   // CTOAD_LOG_HUD_DRAWS=1 (tests): each fragment shader the layouts draw with, once, with its textures' sizes
            static int lg = -1;
            if (lg < 0) lg = getenv("CTOAD_LOG_HUD_DRAWS") != NULL;
            if (lg && ui_mark && g_debug_frame) {  // (a debug frame: every layout draw's textures, sizes and scales)
                char line[400];
                int n = snprintf(line, sizeof line, "[hud-draw] layout %llx fs hash %016llx:", (unsigned long long)ui_anchored,
                                 (unsigned long long)g_cur_fs_hash);
                for (int t = 0; t < pr->fi->ntex && t < 8; t++)
                    n += snprintf(line + n, sizeof line - n, " %ux%u x%.3f,%.3f", tex_wh[1][t][0], tex_wh[1][t][1], tex_sc[1][t][0], tex_sc[1][t][1]);
                LOG("%s\n", line);
            }
            if (lg && ui_mark) {
                static uint64_t seen[512];
                static int ns;
                int i = 0;
                while (i < ns && seen[i] != g_cur_fs_hash) i++;
                if (i == ns && ns < 512) {
                    seen[ns++] = g_cur_fs_hash;
                    char line[400];
                    int n = snprintf(line, sizeof line, "[hud-draw] fs %llx hash %016llx frame %llu, %d textures:",
                                     (unsigned long long)st.program->stages[1].code_addr, (unsigned long long)g_cur_fs_hash,
                                     (unsigned long long)renderer_present_count(), pr->fi->ntex);
                    for (int t = 0; t < pr->fi->ntex && t < 8; t++)
                        n += snprintf(line + n, sizeof line - n, " %ux%u(type %d)", tex_wh[1][t][0], tex_wh[1][t][1], pr->fi->tex[t].type);
                    LOG("%s\n", line);
                }
            }
        }
        if (ui_mark && !title_pic.on && (pass_sx > pass_sy * 1.01f || pass_sy > pass_sx * 1.01f)) {  // (HUD position: Edges; a stretched pane stays)
            float q = pass_sx / pass_sy, up = 0, shift = hud_edge_shift(q, &up);
            int pw, ph;
            pass_size(&pw, &ph);
            if (shift != 0 && k <= 1.0f) vp_ox += shift * pw / (1280.0f * q);
            // (narrower than 16:9: the HUD is q of the target's height - up is towards y 0)
            if (up != 0 && ky <= 1.0f && !band) vp_oy -= up * ph * q / 720.0f;
        }
        float vx = vp[0] * vp_sx + vp_ox, vw = vp[2] * vp_sx;
        if (k > 1.0f) { vx -= vw * (k - 1) * about_x; vw *= k; }
        float vy = vp[1] * vp_sy + vp_oy, vh = vp[3] * vp_sy;
        if (ky > 1.0f) { vy -= vh * (ky - 1) * about_y; vh *= ky; }
        // A band across the screen along the HUD's bottom or top edge (the button tutorials' dark strip, the pause menu's
        // footer) in a narrower target: the HUD is shorter than the screen there, and the band ended ~40 lines above the
        // bottom of a 1280x800 handheld's screen, the scene showing below it. Its inner edge stays where it is (next to its
        // text), its outer edge goes to the screen's: the viewport scaled about the inner edge. Layout y (up, -360..360)
        // is at vy + vh * (0.5 - q * y / 720) on the screen, q the HUD's height in the target's. CTOAD_HUD_BANDS=0: off.
        static int bands = -1;
        if (bands < 0) { const char *e = getenv("CTOAD_HUD_BANDS"); bands = !e || !*e || atoi(e) != 0; }
        if (band && bands) {
            float q = pass_sx / pass_sy;  // (< 1 here)
            if (band == 1) {
                float a = 0.5f - q * ui2d_yhi / 720.0f, b = 0.5f + q / 2;
                if (b - a > 0.01f) { float nh = vh * (1 - a) / (b - a); vy += vh * a - nh * a; vh = nh; }
            } else {
                float c = 0.5f - q * ui2d_ylo / 720.0f, a = 0.5f - q / 2;
                if (c - a > 0.01f) { float nh = vh * c / (c - a); vy -= nh * a; vh = nh; }
            }
        }
        float jitter[2] = {0};
#ifndef __APPLE__  // (the temporal upscalers: every Vulkan build)
        if (st.rt.depth && st.ds[0])
            vk_dlss_viewport_jitter(st.rt.depth->backend, renderer_present_count(), jitter);
#endif
        set_viewport(vx + jitter[0], vy + jitter[1], vw, vh, zn, zf);
        if (title_pic.on)
            title_pic.x = vx, title_pic.y = vy, title_pic.w = vw, title_pic.h = vh, title_pic.zn = zn, title_pic.zf = zf,
            title_pic.q = pass_sx / pass_sy;
        if (title_pic.on && fkey.wipe_mask) {  // (translate.c wipeSample: the dot wipe's mask over the whole picture)
            const float q = pass_sx / pass_sy;
            tint[12] = vx, tint[13] = vy, tint[14] = 1 / vw, tint[15] = 1 / vh;
            tint[16] = q < 1 ? 1 : 2, tint[17] = q < 1 ? 1 / q : q, tint[18] = 56.0f / 1280, tint[19] = 56.0f / 720;
        }
        if (g_debug_frame) {
            VkRect2D sr = scissor_rect();
            LOG("[draw]   vp %.2f %.2f %.2f %.2f (stretch %.3f, fs hash %016llx) scissor %d %d %u %u | guest sc %d %d %d %d | pass %ux%u s %.4f %.4f\n",
                vx, vp[1] * vp_sy + vp_oy, vw, vp[3] * vp_sy, k, (unsigned long long)g_cur_fs_hash, sr.offset.x, sr.offset.y,
                sr.extent.width, sr.extent.height, st.scissor[0][0], st.scissor[0][1], st.scissor[0][2], st.scissor[0][3], pass_w, pass_h,
                vp_sx, vp_sy);
        }
    }
    apply_scissor();
    float rs0[4] = {vp_sx, vp_sy, vp_ox, vp_oy};
    uint64_t prof_t1_ = prof ? SDL_GetTicksNS() : 0;
    VkDescriptorSet fset = stage_set(pr, pr->set_layout[1], 1, 1, pr->fi, rs0, tint, 0, 0, 0, fii, NULL);
    if (prof) prof_sets += SDL_GetTicksNS() - prof_t1_;
    VkDescriptorSet sets[2] = {vset, fset};
    D_bind_sets(cb, pr->layout, sets[0], sets[1]);  // (always new sets)
    if (pr->vi->uses_gmem_store) vc_mark_sbufs(0), vk_note_guest_write_k(3);
    if (pr->fi->uses_gmem_store) vc_mark_sbufs(1), vk_note_guest_write_k(4);

    uint64_t prof_t2_ = prof ? SDL_GetTicksNS() : 0;
    // ---- indices (copied; the largest index bounds the vertex data copied below)
    uint32_t first = 0, count = (uint32_t)r->x[2], inst, base_inst, max_index = 0;
    int32_t base_vertex = 0;
    VkSpan ib = {0};
    VkIndexType itype_vk = VK_INDEX_TYPE_UINT32;
    uint32_t icount = 0;
    bool use_index = indexed || !native;
    const void *scan_src = NULL;  // deferred index scan (direct index buffer)
    uint32_t scan_isz = 0, scan_restart = 0;
    // Vertices past the end of a bound vertex buffer read as zeros on the Switch: Odyssey's screen composites (the
    // waterfall mist, the half-resolution particle buffer onto the scene) draw nine vertices from a buffer holding one
    // full-screen triangle, and the two extra triangles collapse to a point. Vulkan fetches past that range into the
    // heap or the upload buffer instead - extra triangles that composite the particles again (a hard-edged dark area
    // behind Cap Kingdom's smoke). A non-indexed list draw stops at the last whole primitive its buffers hold.
    bool bounded = false;
    if (!indexed && (topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST || topo == VK_PRIMITIVE_TOPOLOGY_LINE_LIST ||
                     topo == VK_PRIMITIVE_TOPOLOGY_POINT_LIST)) {
        uint64_t cap = UINT64_MAX;
        for (int i = 0; i < 32; i++) {
            if (!((k.attr_mask >> i) & 1)) continue;
            uint32_t s = k.attr_bind[i];
            if (s >= 16 || k.divisor[s] || !k.stride[s] || !st.vbuf[s].addr || !st.vbuf[s].size) continue;
            uint64_t size = st.vbuf[s].size, off = k.attr_off[i];
            uint64_t n = size > off ? (size - off + k.stride[s] - 1) / k.stride[s] : 0;  // (vertices starting inside)
            if (n < cap) cap = n;
        }
        uint64_t first_v = r->x[1];
        if (cap != UINT64_MAX && first_v + count > cap) {
            uint32_t per = topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST ? 3 : topo == VK_PRIMITIVE_TOPOLOGY_LINE_LIST ? 2 : 1;
            uint32_t n = cap > first_v ? (uint32_t)(cap - first_v) : 0;
            if (g_debug_frame) LOG("[draw] %u vertices asked, the buffers hold %u from %llu: bounded\n", count, n,
                                   (unsigned long long)first_v);
            count = n / per * per;
            bounded = true;
        }
    }
    static long long snap_max = -1;
    if (snap_max < 0) { const char *e = getenv("CTOAD_VK_SNAPSHOT_VERTICES"); snap_max = e ? atoll(e) : 2048; }
    bool snap_draw = bounded && count <= 12 && snap_max >= 36;
    if (!indexed) {
        first = (uint32_t)r->x[1]; base_inst = (uint32_t)r->x[3]; inst = (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 1;
        max_index = first + count;
        if (!native) {
            uint32_t *e = expand_indices(mode, count, NULL, 0, first, &icount);
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            free(e);
        }
    } else {
        uint32_t itype = (uint32_t)r->x[1];
        uint64_t iaddr = r->x[3];
        base_vertex = (int32_t)r->x[4];
        base_inst = (uint32_t)r->x[5];
        inst = (uint32_t)r->x[6] ? (uint32_t)r->x[6] : 1;
        const void *src = (const void *)(uintptr_t)iaddr;
        uint32_t restart = st.prim_restart ? st.restart_index : 0xFFFFFFFFu;
        if (native && itype != 0) {
            uint32_t isz = itype == 1 ? 2 : 4;
            itype_vk = itype == 1 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
            icount = count;
            if (iaddr % isz == 0 && guest_direct(iaddr, (uint64_t)count * isz, &ib.buf, &ib.off)) {
                scan_src = src; scan_isz = isz; scan_restart = restart;  // max_index only if a stream gets copied
            } else {
                ib = vk_transient_copy(src, (uint64_t)count * isz + 4, 4);
                if (isz == 2) { const uint16_t *s = src; for (uint32_t i = 0; i < count; i++) if (s[i] > max_index && s[i] != (uint16_t)restart) max_index = s[i]; }
                else { const uint32_t *s = src; for (uint32_t i = 0; i < count; i++) if (s[i] > max_index && s[i] != restart) max_index = s[i]; }
            }
        } else if (native) {  // 8-bit indices: widen to 16
            ib = vk_transient((uint64_t)count * 2 + 4, 4);
            uint16_t *w = ib.ptr;
            const uint8_t *s = src;
            for (uint32_t i = 0; i < count; i++) { w[i] = s[i] == 0xFF && st.prim_restart ? 0xFFFF : s[i]; if (s[i] > max_index && w[i] != 0xFFFF) max_index = s[i]; }
            itype_vk = VK_INDEX_TYPE_UINT16;
            icount = count;
        } else {
            uint32_t *e = expand_indices(mode, count, src, (int)itype, 0, &icount);
            for (uint32_t i = 0; i < icount; i++) if (e[i] > max_index) max_index = e[i];
            ib = vk_transient_copy(e, (uint64_t)icount * 4 + 4, 4);
            free(e);
        }
        if (!scan_src) {
            max_index += 1;
            if (base_vertex > 0) max_index += (uint32_t)base_vertex;
        }
    }
    if (use_index && ss_need(SS_IB, ss.ib == ib.buf && ss.io == ib.off && ss.it == itype_vk)) {
        ss.ib = ib.buf; ss.io = ib.off; ss.it = itype_vk;
        D_index_buffer(cb, ib.buf, ib.off, itype_vk);
    }

    // ---- vertex streams: the range this draw can read, copied once per submission
    for (int s = 0; s < 17; s++) {
        if (!(k.used_streams & (1u << s))) continue;
        VkSpan sp;
        if (s == ZERO_BINDING) {
            static const float zero[4] = {0, 0, 0, 1};
            sp = vk_transient_copy(zero, 16, 16);
        } else {
            Range v = st.vbuf[s];
            VkBuffer dbuf;
            VkDeviceSize doff;
            if (!snap_draw && v.addr && v.size && guest_direct(v.addr, v.size, &dbuf, &doff)) {
                if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == dbuf && ss.vo[s] == doff) continue;
                ss.vb[s] = dbuf; ss.vo[s] = doff; ss.vb_known |= 1u << s;
                D_vertex_buffer(cb, (uint32_t)s, dbuf, doff);
                continue;
            }
            if (scan_src) {  // copying after all: the index scan bounds the copy
                if (scan_isz == 2) { const uint16_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > max_index && q[i] != (uint16_t)scan_restart) max_index = q[i]; }
                else { const uint32_t *q = scan_src; for (uint32_t i = 0; i < icount; i++) if (q[i] > max_index && q[i] != scan_restart) max_index = q[i]; }
                max_index += 1;
                if (base_vertex > 0) max_index += (uint32_t)base_vertex;
                scan_src = NULL;
            }
            uint64_t stride = k.stride[s], need;
            if (!stride) need = 256;
            else if (k.divisor[s]) need = ((uint64_t)base_inst + inst + k.divisor[s] - 1) / k.divisor[s] * stride + 256;
            else need = (uint64_t)max_index * stride + 256;
            if (v.size && need > v.size) need = v.size;
            if (!v.addr) { static const uint8_t zero[256]; sp = vk_transient_copy(zero, 256, 16); }
            else if (snap_draw) sp = vk_transient_copy((const void *)(uintptr_t)v.addr, need, 256);
            else sp = guest_copy(v.addr, need ? need : 16);
        }
        VkDeviceSize off = sp.off;
        if (ss_on && (ss.vb_known >> s & 1) && ss.vb[s] == sp.buf && ss.vo[s] == off) continue;
        ss.vb[s] = sp.buf; ss.vo[s] = off; ss.vb_known |= 1u << s;
        D_vertex_buffer(cb, (uint32_t)s, sp.buf, off);
    }

    if (prof) prof_vtx += SDL_GetTicksNS() - prof_t2_;
    // ---- draw
    if (g_vk.checkpoints)
        vk_checkpoint(cb, "draw%s vs=%llx fs=%llx count %u inst %u rt %d %ux%u f%#x", use_index ? " indexed" : "",
                      (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr,
                      use_index ? icount : count, inst, st.rt.ncolor, st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->width : 0,
                      st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->height : 0, st.rt.ncolor && st.rt.color[0] ? st.rt.color[0]->format : 0);
    for (int i = 0; i < (title_pic.on ? 3 : 1); i++) {
        if (title_pic.on) title_picture_slice(i);
        if (!use_index) D_draw(cb, count, inst, first, base_inst);
        else D_draw_indexed(cb, icount, inst, 0, base_vertex, base_inst);
    }
    stat_draws++;
    if (k.write_mask[0]) pass_color_drawn = true;
    dbg_draws++;
    debug_raw_after();
    debug_tex_trace("draw");
    if (g_debug_frame) { debug_probe(); debug_watch_max(); debug_rg16f_max(); }
    {   // CTOAD_MARK_RG16F=<x>,<y>,<w>,<h>,<value> (tests): after the fluid surface's final blend into its persistent
        // height map (fs 72698eae00), that rectangle of it set to value - a marker whose hollow shows where the fog
        // reads that texel
        static int mark = -1;
        static int mx, my, mw, mh;
        static float mv;
        if (mark < 0) {
            const char *e = getenv("CTOAD_MARK_RG16F");
            mark = e && sscanf(e, "%d,%d,%d,%d,%f", &mx, &my, &mw, &mh, &mv) == 5 && mw > 0 && mh > 0;
        }
        if (mark && st.program->stages[1].code_addr == 0x72698eae00ull && st.rt.ncolor && st.rt.color[0] &&
            st.rt.color[0]->format == 0x11 && st.rt.color[0]->backend && st.rt.color[0]->width == 256) {
            int x0 = mx < 0 ? 0 : mx, y0 = my < 0 ? 0 : my;
            int x1 = mx + mw > 256 ? 256 : mx + mw, y1 = my + mh > 256 ? 256 : my + mh;
            if (x1 > x0 && y1 > y0) {
                vk_end_pass();
                st.rt_dirty = true;
                uint32_t w = (uint32_t)(x1 - x0), h = (uint32_t)(y1 - y0);
                VkSpan s = vk_transient((uint64_t)w * h * 4, 16);
                uint16_t hv;
                { _Float16 f = (_Float16)mv; memcpy(&hv, &f, 2); }
                uint16_t *px = s.ptr;
                for (uint32_t i = 0; i < w * h * 2; i++) px[i] = hv;
                VkCommandBuffer cb = vk_cmd();
                vk_full_barrier(cb);
                VkBufferImageCopy c = {.bufferOffset = s.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                       .imageOffset = {x0, y0, 0}, .imageExtent = {w, h, 1}};
                vkCmdCopyBufferToImage(cb, s.buf, ((TexBackend *)st.rt.color[0]->backend)->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
                vk_full_barrier(cb);
            }
        }
    }
    {   // CTOAD_FILL_RG16F=<r>,<g> (tests): every 256x256 RG16F target filled with that value after each draw into it -
        // does what samples it (Cap Kingdom's fog) change with it?
        static int fill = -1;
        static float fv[2];
        if (fill < 0) { const char *e = getenv("CTOAD_FILL_RG16F"); fill = e && sscanf(e, "%f,%f", &fv[0], &fv[1]) == 2; }
        if (fill && st.rt.ncolor && st.rt.color[0] && st.rt.color[0]->format == 0x11 && st.rt.color[0]->backend &&
            st.rt.color[0]->width == 256 && st.rt.color[0]->height == 256) {
            vk_end_pass();
            st.rt_dirty = true;
            VkCommandBuffer cb = vk_cmd();
            vk_full_barrier(cb);
            VkClearColorValue cv = {.float32 = {fv[0], fv[1], 0, 0}};
            VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(cb, ((TexBackend *)st.rt.color[0]->backend)->image, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &rg);
            vk_full_barrier(cb);
        }
    }
    cum_draws++;
    if (g_gpuprof_frame && gp_n) {
        if (!gp_draws[gp_n - 1]) {  // first draw of the row: its fragment shader hash
            size_t l = strlen(gp_label[gp_n - 1]);
            snprintf(gp_label[gp_n - 1] + l, sizeof gp_label[0] - l, ", first fs %016llx", (unsigned long long)g_cur_fs_hash);
        }
        gp_draws[gp_n - 1]++;
    }
}

static void debug_raw_before(Prog *pr) {  // (CTOAD_RAW_AT_FS=<fs>[:<from frame>[,<from>...][:<target 0 texel address>]])
    static long long at = -1;  // (each from frame: one dump, the first as build/raw_*, the next as build/raw1_*, ...)
    static unsigned long long from[8], rt_addr;
    static int nfrom, cur;
    if (at < 0) {
        const char *e = getenv("CTOAD_RAW_AT_FS"), *c = e ? strchr(e, ':') : NULL, *c2 = c ? strchr(c + 1, ':') : NULL;
        at = e ? (long long)strtoull(e, NULL, 16) : 0;
        for (const char *f = c ? c + 1 : NULL; f && nfrom < 8; f = strchr(f, ',') && (!c2 || strchr(f, ',') < c2) ? strchr(f, ',') + 1 : NULL)
            from[nfrom++] = strtoull(f, NULL, 10);
        rt_addr = c2 ? strtoull(c2 + 1, NULL, 16) : 0;
    }
    if (raw_state == 2 && cur + 1 < nfrom) {
        raw_state = 0;
        snprintf(raw_prefix, sizeof raw_prefix, "build/raw%d_", ++cur);
    }
    if (raw_state || !at || st.program->stages[1].code_addr != (uint64_t)at || renderer_present_count() < from[cur]) return;
    if (rt_addr && !(st.rt.ncolor && st.rt.color[0] && st.rt.color[0]->addr == rt_addr)) return;
    char path[64];
    for (int i = 0; i < pr->fi->ntex; i++) {
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        if (!t || !t->backend) continue;
        snprintf(path, sizeof path, "%stex%d.bin", raw_prefix, i);
        LOG("[vk] raw tex%d: texture %p addr %llx %ux%u f%#x target %u levels %u (frame %llu)\n", i, (void *)t, (unsigned long long)t->addr,
            t->width, t->height, t->format, t->target, t->levels, (unsigned long long)renderer_present_count());
        debug_raw_dump(t->backend, path);
    }
    snprintf(path, sizeof path, "%starget_before.bin", raw_prefix);
    if (st.rt.ncolor && st.rt.color[0] && st.rt.color[0]->backend) debug_raw_dump(st.rt.color[0]->backend, path);
    raw_state = 1;
}

static void debug_draw(Prog *pr, CmdRec *r, bool indexed) {
    LOG("[draw] %s inst %llu mode %llu count %llu prog vs=%llx fs=%llx | vs cb %#x fs cb %#x | rt %d", indexed ? "e" : "a",
        (unsigned long long)(indexed ? r->x[6] : r->x[4]), (unsigned long long)r->x[0], (unsigned long long)r->x[2],
        (unsigned long long)st.program->stages[0].code_addr, (unsigned long long)st.program->stages[1].code_addr,
        pr->vi->cbuf_mask, pr->fi->cbuf_mask, st.rt.ncolor);
    for (int i = 0; i < st.rt.ncolor; i++) if (st.rt.color[i]) LOG(" %ux%u/f%#x", st.rt.color[i]->width, st.rt.color[i]->height, st.rt.color[i]->format);
    if (st.rt.depth) LOG(" d%#x %p", st.rt.depth->format, (void *)st.rt.depth);
    LOG(" | vp %.0f %.0f %.0f %.0f | attrs %#x blend %#x ds %02x%02x%02x poly %02x%02x chmask %08x\n", st.viewport[0][0], st.viewport[0][1],
        st.viewport[0][2], st.viewport[0][3], pr->vi->attr_mask, st.color_state[0], st.ds[0], st.ds[1], st.ds[2], st.poly[0], st.poly[1],
        st.channel_mask);
    if (st.color_state[0] & 1)  // target 0's blend: src/dst color, src/dst alpha factors, color/alpha equations (NVN enums)
        LOG("[draw]   blend0 %x %x %x %x eq %x %x\n", st.blend[0][1], st.blend[0][2], st.blend[0][3], st.blend[0][4], st.blend[0][5],
            st.blend[0][6]);
    LOG("[draw]   depth range %g %g, poly mode %x offset enables %x (%g %g %g), attr0 %#x stride %u\n", st.depth_range[0][0],
        st.depth_range[0][1], st.poly[2], st.poly[3], st.poly_offset[0], st.poly_offset[1], st.poly_offset[2],
        st.nattrib ? st.attrib[0] : 0, st.nstream ? st.stream[0][0] : 0);
    if (!indexed && r->x[2] <= 12 && st.nattrib && st.nstream && st.vbuf[0].addr && ((st.attrib[0] >> 8) & 0x1F) == 0 &&
        st.stream[0][0] >= 8) {  // a few vertices (screen passes): their first attribute as floats, first..first+count
        uint32_t stride = st.stream[0][0], off = st.attrib[0] >> 13;
        LOG("[draw]   first %llu, a0:", (unsigned long long)r->x[1]);
        for (uint64_t v = r->x[1]; v < r->x[1] + r->x[2]; v++) {
            uint64_t at = (uint64_t)v * stride + off;
            if (at + 8 > st.vbuf[0].size) { LOG(" (past the buffer)"); break; }
            const float *f = (const float *)(uintptr_t)(st.vbuf[0].addr + at);
            if (stride >= 12) LOG(" (%g %g %g)", f[0], f[1], f[2]);
            else LOG(" (%g %g)", f[0], f[1]);
        }
        LOG("\n");
    }
    if (getenv("CTOAD_DEBUG_DATA")) {  // every attribute the vertex shader reads: NVN format / stream / offset
        LOG("[draw]   attribs:");
        for (int i = 0; i < 32; i++)
            if ((pr->vi->attr_mask >> i) & 1) {
                uint32_t a = i < st.nattrib ? st.attrib[i] : 0;
                LOG(" a%d=%#x/s%u+%u", i, a & 0xFF, (a >> 8) & 0x1F, a >> 13);
            }
        LOG(" | streams:");
        for (int s = 0; s < st.nstream && s < 16; s++)
            if (st.vbuf[s].addr || st.stream[s][0])
                LOG(" s%d %llx+%llu stride %u div %u", s, (unsigned long long)st.vbuf[s].addr, (unsigned long long)st.vbuf[s].size,
                    st.stream[s][0], st.stream[s][1]);
        LOG("\n");
        if (((pr->vi->attr_mask >> 11) & 1) && st.ubuf[0][3].addr) {  // skinning: every bone matrix's translation (cb6)
            const float *m = (const float *)(uintptr_t)st.ubuf[0][3].addr;
            LOG("[draw]   bones (%llu bytes):", (unsigned long long)st.ubuf[0][3].size);
            for (uint64_t b = 0; b < st.ubuf[0][3].size / 48 && b < 64; b++) LOG(" %llu:(%.0f %.0f %.0f)", (unsigned long long)b, m[b * 12 + 3], m[b * 12 + 7], m[b * 12 + 11]);
            LOG("\n");
        }
        if (st.vbuf[0].addr && st.nstream && st.stream[0][0] >= 12) {  // positions: their bounding box
            const uint8_t *p = (const uint8_t *)(uintptr_t)st.vbuf[0].addr;
            uint32_t stride = st.stream[0][0], nv = (uint32_t)(st.vbuf[0].size / stride);
            float mn[3] = {1e30f, 1e30f, 1e30f}, mx[3] = {-1e30f, -1e30f, -1e30f};
            for (uint32_t v = 0; v < nv; v++)
                for (int k = 0; k < 3; k++) {
                    float f = ((const float *)(p + (uint64_t)v * stride))[k];
                    if (f < mn[k]) mn[k] = f;
                    if (f > mx[k]) mx[k] = f;
                }
            LOG("[draw]   positions %u: (%g %g %g) .. (%g %g %g)\n", nv, mn[0], mn[1], mn[2], mx[0], mx[1], mx[2]);
            // 4-bone skinning (RGBA8 weights a10, RGBA8UI indices a11, 3x4 bone rows in cb6) on the CPU: world bounds
            uint32_t a10 = st.nattrib > 10 ? st.attrib[10] : 0, a11 = st.nattrib > 11 ? st.attrib[11] : 0;
            uint32_t sw = (a10 >> 8) & 0x1F, si = (a11 >> 8) & 0x1F;
            if (((pr->vi->attr_mask >> 10) & 3) == 3 && (a10 & 0xFF) == 0x25 && (a11 & 0xFF) == 0x27 && sw < 16 && si < 16 &&
                st.vbuf[sw].addr && st.vbuf[si].addr && st.ubuf[0][3].addr) {
                const float *bm = (const float *)(uintptr_t)st.ubuf[0][3].addr;
                uint32_t nb = (uint32_t)(st.ubuf[0][3].size / 48), sws = st.stream[sw][0], sis = st.stream[si][0];
                float wmn[3] = {1e30f, 1e30f, 1e30f}, wmx[3] = {-1e30f, -1e30f, -1e30f};
                for (uint32_t v = 0; v < nv; v++) {
                    const float *pos = (const float *)(p + (uint64_t)v * stride);
                    const uint8_t *w = (const uint8_t *)(uintptr_t)(st.vbuf[sw].addr + (a10 >> 13) + (uint64_t)v * sws);
                    const uint8_t *ix = (const uint8_t *)(uintptr_t)(st.vbuf[si].addr + (a11 >> 13) + (uint64_t)v * sis);
                    float o[3] = {0, 0, 0};
                    for (int k = 0; k < 4; k++) {
                        if (ix[k] >= nb) continue;
                        const float *m = bm + ix[k] * 12;
                        for (int r = 0; r < 3; r++) o[r] += w[k] / 255.0f * (m[r * 4] * pos[0] + m[r * 4 + 1] * pos[1] + m[r * 4 + 2] * pos[2] + m[r * 4 + 3]);
                    }
                    for (int k = 0; k < 3; k++) { if (o[k] < wmn[k]) wmn[k] = o[k]; if (o[k] > wmx[k]) wmx[k] = o[k]; }
                }
                LOG("[draw]   skinned on the CPU: (%g %g %g) .. (%g %g %g)\n", wmn[0], wmn[1], wmn[2], wmx[0], wmx[1], wmx[2]);
            }
        }
        for (int i = 10; i < 12; i++) {  // (skinning: weights a10, bone indices a11) their first vertices' raw bytes
            if (!((pr->vi->attr_mask >> i) & 1) || i >= st.nattrib) continue;
            uint32_t a = st.attrib[i], s = (a >> 8) & 0x1F;
            if (s >= 16 || !st.vbuf[s].addr) continue;
            const uint8_t *p = (const uint8_t *)(uintptr_t)(st.vbuf[s].addr + (a >> 13));
            uint32_t stride = s < st.nstream ? st.stream[s][0] : 0;
            LOG("[draw]   a%d stream %u stride %u size %llu:", i, s, stride, (unsigned long long)st.vbuf[s].size);
            for (int v = 0; v < 6; v++) LOG(" %02x%02x%02x%02x", p[v * stride], p[v * stride + 1], p[v * stride + 2], p[v * stride + 3]);
            if (stride >= 4 && ((a & 0xFF) == 0x27 || (a & 0xFF) == 0x25)) {  // all vertices: largest byte / byte sums
                uint32_t nv = (uint32_t)(st.vbuf[s].size / stride), mxb = 0, mns = 1024, mxs = 0;
                for (uint32_t v = 0; v < nv; v++) {
                    const uint8_t *q = p + (uint64_t)v * stride;
                    uint32_t sum = q[0] + q[1] + q[2] + q[3];
                    for (int k = 0; k < 4; k++) if (q[k] > mxb) mxb = q[k];
                    if (sum < mns) mns = sum;
                    if (sum > mxs) mxs = sum;
                }
                LOG(" | %u vertices: largest byte %u, byte sums %u..%u", nv, mxb, mns, mxs);
            }
            LOG("\n");
        }
    }
    if (indexed && getenv("CTOAD_DEBUG_DATA")) {  // index type, buffer, base vertex; the index range used
        uint32_t itype = (uint32_t)r->x[1], cnt = (uint32_t)r->x[2], mn = UINT32_MAX, mx = 0;
        const void *ib = (const void *)(uintptr_t)r->x[3];
        for (uint32_t i = 0; ib && i < cnt; i++) {
            uint32_t v = itype == 0 ? ((const uint8_t *)ib)[i] : itype == 1 ? ((const uint16_t *)ib)[i] : ((const uint32_t *)ib)[i];
            if (v < mn) mn = v;
            if (v > mx) mx = v;
        }
        LOG("[draw]   indices type %u at %llx, base vertex %d: %u..%u\n", itype, (unsigned long long)r->x[3], (int32_t)r->x[4], mn, mx);
        // CTOAD_DUMP_DRAW=<index count>: such a draw's indices and vertex stream 0 to build/drawdump_<count>_<n>.bin
        // (header: index type, index count, base vertex, stream 0 size; then the indices, then stream 0)
        const char *dd = getenv("CTOAD_DUMP_DRAW");
        if (dd && (uint32_t)atoi(dd) == cnt && ib && st.vbuf[0].addr) {
            static int ndump;
            char path[96];
            snprintf(path, sizeof path, "build/drawdump_%u_%d.bin", cnt, ndump++);
            FILE *f = fopen(path, "wb");
            if (f) {
                uint32_t hdr[4] = {itype, cnt, (uint32_t)r->x[4], (uint32_t)st.vbuf[0].size};
                fwrite(hdr, 4, 4, f);
                fwrite(ib, itype == 0 ? 1 : itype == 1 ? 2 : 4, cnt, f);
                fwrite((const void *)(uintptr_t)st.vbuf[0].addr, 1, st.vbuf[0].size, f);
                fclose(f);
                LOG("[draw]   dumped to %s\n", path);
            }
        }
    }
    if (st.ds[3])  // stencil: funcs (front | back << 4), ops, then ref / write mask / compare mask per face
        LOG("[draw]   stencil func %02x ops %02x%02x%02x ref %x/%x mask %x/%x vmask %x/%x%s\n", st.ds[4], st.ds[5], st.ds[6], st.ds[7],
            st.stencil_ref[0], st.stencil_ref[1], st.stencil_mask[0], st.stencil_mask[1], st.stencil_vmask[0], st.stencil_vmask[1],
            pass_stencil ? "" : " (no stencil attachment)");
    if (getenv("CTOAD_DEBUG_DATA")) {  // vertex streams 0-1 and fragment cbufs: the first floats
        for (int s = 0; s < 2; s++) {
            if (!st.vbuf[s].addr) continue;
            const float *v = (const float *)(uintptr_t)st.vbuf[s].addr;
            LOG("[draw]   vbuf%d %llx size %llu:", s, (unsigned long long)st.vbuf[s].addr, (unsigned long long)st.vbuf[s].size);
            for (int k = 0; k < 16; k++) LOG(" %.4g", v[k]);
            LOG("\n");
        }
        for (int s = 0; s < 2; s++) {  // compiler constants (c1): after the code, offset / size from the control section
            const ShaderInfo *si = s ? pr->fi : pr->vi;
            const NvnShaderStage *ss = &st.program->stages[s];
            if (!((si->cbuf_mask >> 1) & 1)) continue;
            const float *u = (const float *)(uintptr_t)(ss->code_addr + ss->const_offset);
            LOG("[draw]   %ccb1 (compiler constants) offset %#x size %#x, shader reads %#x:", s ? 'f' : 'v', ss->const_offset, ss->const_size,
                si->cbuf_size[1]);
            for (int k = 0; k < 24 && k * 4 < (int)ss->const_size; k++) LOG(" %.6g", u[k]);
            LOG("\n");
        }
        for (int s = 0; s < 2; s++)  // shader cbuf c is NVN uniform binding c - 3 (cbuf_base, as stage_set)
            for (int c = 3; c < 18; c++) {
                const ShaderInfo *si = s ? pr->fi : pr->vi;
                const Range *b = &st.ubuf[s][c - 3];
                if (!((si->cbuf_mask >> c) & 1) || !b->addr) continue;
                const float *u = (const float *)(uintptr_t)b->addr;
                LOG("[draw]   %ccb%d %llx size %u:", s ? 'f' : 'v', c, (unsigned long long)b->addr, (unsigned)b->size);
                static int nfl = -1;  // (CTOAD_DEBUG_CB_FLOATS=<n>: more than the first 96)
                if (nfl < 0) nfl = getenv("CTOAD_DEBUG_CB_FLOATS") ? atoi(getenv("CTOAD_DEBUG_CB_FLOATS")) : 96;
                for (int k = 0; k < nfl && k * 4 < (int)b->size; k++) LOG(" %.6g", u[k]);
                LOG("\n");
            }
        for (int st_ = 0; st_ < 2; st_++) {  // small textures (LUTs, exposure) as the GPU has them
            const ShaderInfo *si = st_ ? pr->fi : pr->vi;
            for (int i = 0; i < si->ntex; i++) {
                NvnTexture *t = shader_texture_object(st_, (ShaderTexture *)&si->tex[i]);
                if (!t || !t->backend || (uint64_t)t->width * t->height * (t->depth ? t->depth : 1) > 4096) continue;
                char what[32];
                snprintf(what, sizeof what, "%s tex%d", st_ ? "fs" : "vs", i);
                debug_tex_readback(t->backend, what);
                extern void nvn_log_overlapping_textures(const NvnTexture *self, uint64_t addr, uint64_t size);
                LOG("[draw]   (%s: %p addr %llx size %#llx target %u)\n", what, (void *)t, (unsigned long long)t->addr,
                    (unsigned long long)tegra_total_size(&t->layout), t->target);
                if (t->addr) nvn_log_overlapping_textures(t, t->addr, tegra_total_size(&t->layout));
            }
        }
    }
    {   // CTOAD_LOG_CB=<code address>[,...]: for a draw using that vertex or fragment shader, its constant buffers
        // (each bound one's first 32 vec4, as floats) - a shader's transforms next to the data it reads
        static uint64_t want[8];
        static int nwant = -1;
        if (nwant < 0) {
            nwant = 0;
            const char *e = getenv("CTOAD_LOG_CB");
            while (e && *e && nwant < 8) { char *end; want[nwant++] = strtoull(e, &end, 16); e = *end == ',' ? end + 1 : NULL; }
        }
        for (int k = 0; k < nwant; k++) {
            int stg = st.program->stages[0].code_addr == want[k] ? 0 : st.program->stages[1].code_addr == want[k] ? 1 : -1;
            if (stg < 0) continue;
            for (int cb = 0; cb < 18; cb++) {
                uint64_t a = st.ubuf[stg][cb].addr, sz = st.ubuf[stg][cb].size;
                if (!a || a < GUEST_LO || a >= GUEST_HI) continue;
                const float *f = (const float *)(uintptr_t)a;
                uint64_t nv = sz / 16 < 32 ? sz / 16 : 32;
                for (uint64_t v = 0; v < nv; v++)
                    LOG("[cb] %s cb%d[%llu] = %g %g %g %g\n", stg ? "fs" : "vs", cb + 3, (unsigned long long)v, f[v * 4], f[v * 4 + 1],
                        f[v * 4 + 2], f[v * 4 + 3]);
            }
        }
    }
    {   // the fragment shader by the translator's own hash (translate.c, CTOAD_LOG_FS_HASH / CTOAD_LOG_GLSL): the
        // log's "fs hash" above is another; and whether it is the HDR composite's variant (ShaderKey glow_comp)
        uint64_t th = 0;
        if (pr->code[1]) {
            size_t ext = maxwell_code_extent((const uint8_t *)(uintptr_t)pr->code[1], pr->cmax[1], STAGE_FRAGMENT);
            th = 1469598103934665603ull;
            for (size_t i = 0x30; i < ext; i++) th = (th ^ ((const uint8_t *)(uintptr_t)pr->code[1])[i]) * 1099511628211ull;
        }
        LOG("[draw]   fs translator hash %016llx%s, rscale %d\n", (unsigned long long)th,
            pr->fkey.glow_comp ? " (HDR composite)" : "", (int)pr->fi->uses_rscale);
    }
    for (int i = 0; i < pr->vi->ntex && i < 64; i++) {  // vertex textures (displacement maps): which, size, format
        NvnTexture *t = shader_texture_object(0, &pr->vi->tex[i]);
        if (!t) { LOG("[draw]   vtex%d: none\n", i); continue; }
        LOG("[draw]   vtex%d: %p addr %llx %ux%u f%#x lv %u\n", i, (void *)t, (unsigned long long)t->addr, t->width, t->height,
            t->format, t->layout.levels);
    }
    for (int i = 0; i < pr->fi->ntex && i < 64; i++) {  // fragment textures: guest size / format, allocation, scale
        NvnTexture *t = shader_texture_object(1, &pr->fi->tex[i]);
        const TexBackend *b = t ? (const TexBackend *)t->backend : NULL;
        if (!t) { LOG("[draw]   tex%d: none\n", i); continue; }
        LOG("[draw]   tex%d: %p %ux%u f%#x lv %u -> %ux%u scale %.4f %.4f%s", i, (void *)t, t->width, t->height, t->format,
            b ? b->levels : 0, b ? b->width : 0, b ? b->height : 0, b ? b->sx : 0, b ? b->sy : 0, b && b->scalable ? " scalable" : "");
        int slot = ((int)pr->fi->tex[i].handle_offset - 0x20) / 8;  // (its sampler, as texture_info picks it)
        uint64_t h = slot >= 0 && slot < 32 ? st.tex[1][slot] : 0;
        {   // the component swizzle it is sampled with: the texture's own, and its pool entry's view (if it set one)
            uint32_t tic = (uint32_t)h & 0xFFFFF;
            const NvnTexEntry *e = tex_handle_live(h) && st.tpool && tic < (uint32_t)st.tpool->count ? &((const NvnTexEntry *)st.tpool->entries)[tic] : NULL;
            LOG(" | swz tex %u%u%u%u", t->swizzle[0], t->swizzle[1], t->swizzle[2], t->swizzle[3]);
            if (e && e->has_view) LOG(" view(mask %#x) %u%u%u%u", e->view.setmask, e->view.swizzle[0], e->view.swizzle[1],
                                      e->view.swizzle[2], e->view.swizzle[3]);
        }
        uint32_t tsc = (uint32_t)(h >> 20) & 0xFFF;
        if (tex_handle_live(h) && st.spool && tsc < (uint32_t)st.spool->count) {
            const NvnSamplerDesc *sd = &((const NvnSamplerDesc *)st.spool->entries)[tsc];
            LOG(" | sampler %u: min %u mag %u wrap %u %u %u reduction %u lod %.2f..%.2f bias %.2f aniso %.0f compare %u/%u", tsc,
                sd->min_filter, sd->mag_filter, sd->wrap[0], sd->wrap[1], sd->wrap[2], sd->reduction, sd->lod_min, sd->lod_max,
                sd->lod_bias, sd->max_aniso, sd->compare_mode, sd->compare_func);
        }
        LOG("\n");
    }
}

typedef struct { NvnTexture *tex; uint64_t id, addr, size; } PaintShared;
static PaintShared *paint_shared;
static size_t paint_shared_count, paint_shared_capacity;
static bool paint_list_copies_into(uint64_t handle, int depth);
static uint64_t g_paint_set_epoch;  // (the set of paint maps changed: paint_ask_poll)
static uint64_t paint_cpu_epoch;

static bool paint_register_shared(NvnTexture *t, uint64_t span) {
    size_t slot = paint_shared_count;
    for (size_t i = 0; i < paint_shared_count; i++) {
        if (paint_shared[i].tex == t && paint_shared[i].id == t->debug_id) return true;
        if (!paint_shared[i].tex->backend || paint_shared[i].tex->live <= 0) slot = i;
    }
    if (slot == paint_shared_count) {
        if (paint_shared_count == paint_shared_capacity) {
            size_t capacity = paint_shared_capacity ? paint_shared_capacity * 2 : 16;
            void *p = realloc(paint_shared, capacity * sizeof *paint_shared);
            if (!p) return false;
            paint_shared = p; paint_shared_capacity = capacity;
        }
        paint_shared_count++;
    }
    paint_shared[slot] = (PaintShared){t, t->debug_id, t->addr, span};
    g_paint_set_epoch++;
    if (t->backend) ((TexBackend *)t->backend)->paint_map = true;
    return true;
}

static bool paint_write_overlaps(const PaintShared *p, uint64_t addr, uint64_t size) {
    return p->tex->backend && p->tex->live > 0 && p->tex->debug_id == p->id &&
        (addr >= p->addr ? addr - p->addr < p->size : p->addr - addr < size);
}

// A paint map copied out in the submission that wrote it (vk_submit_extra, before it is closed). While Cappy clears
// poison the GPU does write the map between the game's reads, so each read needs the GPU's bytes - and it got them by
// recording a copy at the read and waiting for everything queued, the frame's scene with it (the owner's recording
// with Cappy's throws added, 4K, 120 FPS asked: ~119 FPS fell to 104-112 while clearing, ~0.75 ms waited ~150 times
// a second). The submission that wrote the map had already finished on the GPU at 84% of those reads, and was sent
// at all of them: with the copy made there the read waits for that submission alone, mostly not at all.
// The copy is the map as long as nothing has written it since (gpu_wgen), the last write was not the compute
// queue's (its order to this queue's copy is not known here), and no CPU edit waits to be uploaded.
// CTOAD_PAINT_COPY_AT_WRITE=0: off, a copy at each read as before.
typedef struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; uint64_t cap, size, seq; uint32_t wgen; } PaintCopySlot;
typedef struct { uint64_t id; uint32_t copied_wgen; bool any; PaintCopySlot slot[3]; } PaintCopy;
static PaintCopy paint_copy[8];
static unsigned paint_copy_next;
static uint64_t paint_copy_made, paint_copy_used, paint_copy_waited;
static int paint_copy_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("CTOAD_PAINT_COPY_AT_WRITE"); on = !e || atoi(e) != 0; }
    return on;
}
static bool paint_copy_ok(const NvnTexture *t, const TexBackend *b) {  // (renderer_cpu_texel's own conditions)
    const FormatInfo *fi = t->layout.fmt;
    return b && b->image && fi && fi->bpb == 4 && t->format == 0x25 && b->gpu_owned && !b->guest_format && !b->paint_cpu_pending &&
           b->width == t->width && b->height == t->height && b->layers == 1 && b->depth == 1 && b->samples == 1 &&
           b->width <= 1024 && b->height <= 1024;
}
static PaintCopy *paint_copy_of(uint64_t id, bool make) {
    for (int i = 0; i < 8; i++) if (paint_copy[i].any && paint_copy[i].id == id) return &paint_copy[i];
    if (!make) return NULL;
    PaintCopy *pc = &paint_copy[paint_copy_next++ % 8];
    pc->id = id, pc->any = true, pc->copied_wgen = ~0u;
    for (int i = 0; i < 3; i++) pc->slot[i].seq = 0, pc->slot[i].size = 0;  // (buffers kept: sized again when needed)
    return pc;
}
void paint_copy_at_submit(void) {
    if (!paint_shared_count || !paint_copy_on()) return;
    for (size_t i = 0; i < paint_shared_count; i++) {
        NvnTexture *t = paint_shared[i].tex;
        TexBackend *b = t->backend;
        if (!b || t->live <= 0 || t->debug_id != paint_shared[i].id || !paint_copy_ok(t, b)) continue;
        PaintCopy *pc = paint_copy_of(t->debug_id, true);
        if (pc->copied_wgen == b->gpu_wgen) continue;         // (not written since its last copy)
        if (b->cq_wgen == b->gpu_wgen) continue;              // (last written on the compute queue)
        uint64_t size = (uint64_t)b->width * b->height * 4, done = vk_completed_seq();
        PaintCopySlot *sl = NULL;
        for (int k = 0; k < 3 && !sl; k++) if (pc->slot[k].seq <= done) sl = &pc->slot[k];  // (not read by a pending submission)
        if (sl)  // (of the free ones the oldest: a newer finished copy may be the one a read still wants)
            for (int k = 0; k < 3; k++) if (pc->slot[k].seq <= done && pc->slot[k].seq < sl->seq) sl = &pc->slot[k];
        if (!sl) continue;
        if (sl->cap < size) {
            if (sl->buf) vmaDestroyBuffer(g_vk.vma, sl->buf, sl->mem);
            sl->buf = VK_NULL_HANDLE, sl->cap = 0;
            VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
            VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                          .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
            VmaAllocationInfo info;
            if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &sl->buf, &sl->mem, &info) != VK_SUCCESS) { sl->buf = VK_NULL_HANDLE; continue; }
            sl->ptr = info.pMappedData, sl->cap = size;
        }
        VkCommandBuffer cb = vk_cmd();
        vk_full_barrier(cb);
        VkBufferImageCopy cp = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {b->width, b->height, 1}};
        vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, sl->buf, 1, &cp);
        sl->seq = vk_pending_seq(), sl->size = size, sl->wgen = b->gpu_wgen;
        pc->copied_wgen = b->gpu_wgen;
        paint_copy_made++;
    }
}
// The copy of the map as it is now, if one was made at its last write: waited for (its submission only) and returned.
static const uint8_t *paint_copy_current(const NvnTexture *t, const TexBackend *b, uint64_t size) {
    if (!paint_copy_on() || !paint_copy_ok(t, b) || b->cq_wgen == b->gpu_wgen) return NULL;
    PaintCopy *pc = paint_copy_of(t->debug_id, false);
    if (!pc) return NULL;
    for (int k = 0; k < 3; k++) {
        PaintCopySlot *sl = &pc->slot[k];
        if (!sl->seq || sl->wgen != b->gpu_wgen || sl->size != size || !sl->buf) continue;
        if (sl->seq >= vk_pending_seq()) return NULL;  // (in the submission still being recorded: the read flushes, as before)
        if (sl->seq > vk_completed_seq()) { paint_copy_waited++; wait_why = "paint map copy"; vk_wait_seq(sl->seq); }
        vmaInvalidateAllocation(g_vk.vma, sl->mem, 0, VK_WHOLE_SIZE);
        paint_copy_used++;
        return sl->ptr;
    }
    return NULL;
}

static bool paint_tex_is(const NvnTexture *t) {
    if (!t || !t->addr) return false;
    for (size_t i = 0; i < paint_shared_count; i++) {
        const PaintShared *p = &paint_shared[i];
        if (t == p->tex || (t->addr >= p->addr ? t->addr - p->addr < p->size : p->addr - t->addr < 4096)) return true;
    }
    return false;
}
uint64_t renderer_paint_last_writer(const int *types, const uint64_t *a, const uint64_t *tickets, int n) {
    uint64_t last = 0;
    bool target = false;
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) target |= paint_tex_is(st.rt.color[i]);
    for (int i = 0; i < n; i++) {
        bool w = false;
        if (types[i] == RQ_PAINT_WRITE) w = true;
        else if (types[i] == RQ_EXEC) {
            // (texture to texture copies and downsamples: their destination is the second reference of the record)
            w = paint_list_writes(a[i], 0, &target) || paint_list_copies_into(a[i], 0);
        }
        if (w) last = tickets[i];
    }
    return last;
}
bool renderer_paint_texture(const NvnTexture *t) { return paint_tex_is(t); }
bool renderer_paint_known(uint64_t addr) {
    for (size_t i = 0; i < paint_shared_count; i++) {
        const NvnTexture *t = paint_shared[i].tex;
        if (paint_shared[i].addr == addr && t->backend && t->live > 0 && t->debug_id == paint_shared[i].id && t->addr == addr) return true;
    }
    return false;
}
bool renderer_paint_upload_pending(void) {
    for (size_t i = 0; i < paint_shared_count; i++) {
        const NvnTexture *t = paint_shared[i].tex;
        const TexBackend *b = t->backend;
        if (b && t->live > 0 && t->debug_id == paint_shared[i].id && b->paint_cpu_pending) return true;
    }
    return false;
}

// Only textures fully synchronized for PaintObj's verified CPU filter qualify.
// An explicit game CPU flush then hands those bytes back to the GPU uploader.
void renderer_paint_cpu_written(uint64_t addr, uint64_t size) {
    if (!size) return;
    bool any = false;
    for (size_t i = 0; i < paint_shared_count; i++) any |= paint_write_overlaps(&paint_shared[i], addr, size);
    if (!any) return;
    vk_end_pass();
    wait_why = "paint CPU edits";
    renderer_flush();
    for (size_t i = 0; i < paint_shared_count; i++) if (paint_write_overlaps(&paint_shared[i], addr, size)) {
        TexBackend *b = paint_shared[i].tex->backend;
        b->gpu_owned = false; b->dynamic = true; b->uploaded = false;
        b->paint_cpu_pending = true;
        b->checked_frame = UINT64_MAX;
    }
    paint_cpu_epoch++;
    vk_view_gen++;
    st.rt_dirty = true;
    static unsigned count;
    if (++count <= 4) LOG("[paint-sync] CPU edits flushed at %llx +%llu\n", (unsigned long long)addr, (unsigned long long)size);
}

// The newest finished copy of the fog map, for the game thread itself (renderer_fog_texel_cached): it reads texels
// many times a frame, and each read waiting its turn behind the render thread's queue was most of what was left of
// the readback's cost once the copy no longer waited for the GPU.
// (several: Cap Kingdom's fog reads two maps every frame, 128x128 RGBA16F and 512x512 R16F)
#define FOG_PUB 4
typedef struct { uint64_t addr, size; uint32_t w, h, bpb; uint8_t *bytes; } FogPub;
static FogPub fog_pub[FOG_PUB];
static unsigned fog_pub_next;
static pthread_mutex_t fog_pub_lock = PTHREAD_MUTEX_INITIALIZER;
static void fog_publish(uint64_t addr, uint32_t w, uint32_t h, uint32_t bpb, const uint8_t *bytes, uint64_t size) {
    pthread_mutex_lock(&fog_pub_lock);
    FogPub *e = NULL;
    for (int i = 0; i < FOG_PUB && !e; i++) if (fog_pub[i].addr == addr) e = &fog_pub[i];
    if (!e) e = &fog_pub[fog_pub_next++ % FOG_PUB];
    if (e->size != size) { free(e->bytes); e->bytes = malloc(size); e->size = e->bytes ? size : 0; }
    if (e->bytes) {
        memcpy(e->bytes, bytes, size);
        e->addr = addr, e->w = w, e->h = h, e->bpb = bpb;
    } else e->addr = 0;
    pthread_mutex_unlock(&fog_pub_lock);
}
bool renderer_fog_texel_cached(uint64_t addr, uint32_t x, uint32_t y, uint32_t component, uint32_t components, uint16_t *out) {
    bool ok = false;
    pthread_mutex_lock(&fog_pub_lock);
    for (int i = 0; i < FOG_PUB; i++) {
        FogPub *e = &fog_pub[i];
        if (e->bytes && e->addr == addr && components && component < components && e->bpb == components * 2 && x < e->w && y < e->h) {
            memcpy(out, e->bytes + ((uint64_t)y * e->w + x) * e->bpb + component * 2, 2);
            ok = true;
            break;
        }
    }
    static uint64_t hits, misses;
    if (ok) hits++; else misses++;
    static int lg = -1;
    if (lg < 0) lg = getenv("CTOAD_LOG_LINREAD") != NULL;
    if (lg) {  // (per map, every 300 frames: reads answered from its copy, reads that found none - the guest's own memory was read)
        static struct { uint64_t addr, hit, miss; } pm[16];
        static uint64_t last;
        int k = 0;
        while (k < 16 && pm[k].addr && pm[k].addr != addr) k++;
        if (k < 16) { pm[k].addr = addr; if (ok) pm[k].hit++; else pm[k].miss++; }
        uint64_t f = renderer_present_count();
        if (f - last >= 300) {
            last = f;
            for (k = 0; k < 16 && pm[k].addr; k++) {
                if (pm[k].hit + pm[k].miss)
                    LOG("[fog-read] frame %llu map %llx: %llu reads from its copy, %llu without one\n", (unsigned long long)f,
                        (unsigned long long)pm[k].addr, (unsigned long long)pm[k].hit, (unsigned long long)pm[k].miss);
                pm[k].hit = pm[k].miss = 0;
            }
        }
    }
    pthread_mutex_unlock(&fog_pub_lock);
    return ok;
}

// Experimental CPU feedback: read only the resource and texel explicitly requested
// by the game. Stage on the render thread; never DMA into the live guest heap.
// Under the render lock (recursive: also called from inside a list, rq_ask_mid_serve): the render queue's RQ_CPU_TEXEL
// and the game thread without the queue called it without, while a loading thread can free the texture's backend
// under the lock (textures.c backend_texture_destroyed) - a read of freed memory, as #217's crash looks.
static void cpu_texel_locked(RqCpuTexel *q);
void renderer_cpu_texel(RqCpuTexel *q) {
    vk_render_lock();
    cpu_texel_locked(q);
    vk_render_unlock();
}
static void cpu_texel_locked(RqCpuTexel *q) {
    NvnTexture *t = tex_trace_find(q->addr);
    TexBackend *b = t ? t->backend : NULL;
    const FormatInfo *fi = t ? t->layout.fmt : NULL;
    unsigned bytes = q->component_bytes ? q->component_bytes : 2;
    bool format_ok = t && ((bytes == 2 && (t->format == 0x05 || t->format == 0x11 || t->format == 0x29)) ||
        (bytes == 4 && q->components == 1 && t->format == 0x25 && b && b->gpu_owned));
    if (!b || !b->image || !fi || !format_ok || !q->components || q->components > 4 || fi->bpb != q->components * bytes || q->component >= q->components ||
        b->guest_format ||
        b->width != t->width || b->height != t->height || b->layers != 1 || b->depth != 1 || b->samples != 1 ||
        q->x >= b->width || q->y >= b->height || b->width > 1024 || b->height > 1024) {
        static int lg = -1, n;
        if (lg < 0) lg = getenv("CTOAD_LOG_LINREAD") != NULL;
        if (lg && n++ < 60)
            LOG("[fog-read] frame %llu no readback for %llx (%u components of %u bytes, texel %u %u): %s%s texture %llu %ux%u fmt %#x, image %ux%u layers %u samples %u guest format %d\n",
                (unsigned long long)renderer_present_count(), (unsigned long long)q->addr, q->components, bytes, q->x, q->y,
                !t ? "no texture at that address" : !b ? "no GPU image" : "not readable:", t && !format_ok ? " format" : "",
                (unsigned long long)(t ? t->debug_id : 0), t ? t->width : 0, t ? t->height : 0, t ? t->format : 0, b ? b->width : 0,
                b ? b->height : 0, b ? b->layers : 0, b ? b->samples : 0, b ? (int)b->guest_format : 0);
        return;
    }
    uint64_t row_bytes = (uint64_t)b->width * fi->bpb;
    if (q->snapshot && (bytes != 4 || !nvn_flags_linear(t->flags) || q->guest_pitch != t->stride ||
        !nvn_linear_rows_fit(q->guest_capacity, q->guest_pitch, row_bytes, b->height) ||
        !nvn_linear_rows_fit(q->snapshot_capacity, row_bytes, row_bytes, b->height))) return;
    typedef struct { VkBuffer buf; VmaAllocation mem; uint8_t *ptr; uint64_t cap, seq, size; } Slot;
    typedef struct { uint64_t id, frame, size, epoch, wseq, gen; uint8_t *bytes; Slot slot[3]; uint64_t issued_frame, have_seq; } Cache;
    static Cache cache[8];
    static unsigned next;
    Cache *e = NULL;
    for (int i = 0; i < 8; i++) if (cache[i].id == t->debug_id) { e = &cache[i]; break; }
    if (!e) {
        e = &cache[next++ % 8];
        e->id = t->debug_id; e->frame = UINT64_MAX; e->issued_frame = UINT64_MAX; e->have_seq = 0; e->wseq = UINT64_MAX; e->gen = 0;
        for (int i = 0; i < 3; i++) e->slot[i].seq = 0, e->slot[i].size = 0;
    }
    uint64_t frame = renderer_present_count(), size = (uint64_t)b->width * b->height * fi->bpb;
    // The fog map (2-byte texels, read only): asynchronous. Its copy is recorded once a frame and never waited for;
    // the game reads the newest finished one, a frame or two old - as on the Switch, where the CPU reads that memory
    // while the GPU is a frame behind. Waiting for the GPU at every frame's first read (renderer_flush) stalled both:
    // Cap Kingdom ran 44-58 FPS for ~10 s after it appeared (97 frames over 20 ms; 27 with the readback off), and
    // issue #32 measured ~27 FPS on AMD. The first read of a map (nothing finished yet) still waits once.
    // CTOAD_FOG_READBACK_SYNC=1: wait every frame, as before.
    static int fog_sync = -1;
    if (fog_sync < 0) fog_sync = getenv("CTOAD_FOG_READBACK_SYNC") && atoi(getenv("CTOAD_FOG_READBACK_SYNC"));
    if (bytes == 2 && !q->snapshot && !q->refresh_snapshot && !fog_sync) {
        // The finished copy is taken BEFORE this frame's copy is recorded. The other way round - as it was - the frame's
        // copy went into the first slot the GPU had finished, which is the very copy about to be taken: whenever the GPU
        // kept exactly a frame behind (finished the last copy by the next ask), each frame's copy overwrote the one
        // before it unread, no copy was ever taken, and the game read its own memory instead of the map for as long as
        // that timing held - zeros, or texels left from earlier reads. Which it was changed from one stage entry to the
        // next (Seaside's sea in the Koopa race scene: 0 of 5,686 reads of its wave map answered; the stage before it:
        // 12,997 of 13,013). #116 (Luncheon's stew under a captured Lava Bubble: LavaWave::calcPos) and #117.
        // CTOAD_FOG_READBACK_ORDER=old: the copy recorded first, as before.
        static int harvest_late = -1;
        if (harvest_late < 0) { const char *o = getenv("CTOAD_FOG_READBACK_ORDER"); harvest_late = o && !strcmp(o, "old"); }
        uint64_t done = vk_completed_seq();
        for (int pass = 0; pass < 2; pass++) {
            if (pass == !harvest_late && e->issued_frame != frame) {
                Slot *s = NULL;
                uint64_t done = vk_completed_seq();
                for (int i = 0; i < 3 && !s; i++) if (e->slot[i].seq <= done) s = &e->slot[i];  // (a free one)
                if (s) {
                    if (s->cap < size) {
                        if (s->buf) vmaDestroyBuffer(g_vk.vma, s->buf, s->mem);
                        s->buf = VK_NULL_HANDLE;
                        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
                                                 .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
                        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
                        VmaAllocationInfo info;
                        if (vmaCreateBuffer(g_vk.vma, &bi, &ai, &s->buf, &s->mem, &info) == VK_SUCCESS) s->ptr = info.pMappedData, s->cap = size;
                        else s->buf = VK_NULL_HANDLE, s->cap = 0;
                    }
                    if (s->buf) {
                        vk_end_pass();
                        st.rt_dirty = true;
                        VkCommandBuffer cb = vk_cmd();
                        vk_full_barrier(cb);
                        VkBufferImageCopy cp = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {b->width, b->height, 1}};
                        vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, s->buf, 1, &cp);
                        s->seq = vk_pending_seq();
                        s->size = size;
                        e->issued_frame = frame;
                    }
                }
            }

            if (pass != harvest_late) continue;
            done = vk_completed_seq();
            {   // (CTOAD_LOG_LINREAD: the first asks about each map)
                static int lg = -1;
                static struct { uint64_t addr; int n; } seen[16];
                if (lg < 0) lg = getenv("CTOAD_LOG_LINREAD") != NULL;
                int k = 0;
                while (lg && k < 16 && seen[k].addr && seen[k].addr != q->addr) k++;
                if (lg && k < 16 && (seen[k].addr = q->addr, seen[k].n++ < 6))
                    LOG("[fog-read] frame %llu ask %llx: texture %llu %ux%u fmt %#x live %d, copy issued frame %llu, slots %llu %llu %llu, finished up to %llu, have %llu\n",
                        (unsigned long long)frame, (unsigned long long)q->addr, (unsigned long long)t->debug_id, t->width, t->height, t->format, t->live,
                        (unsigned long long)e->issued_frame, (unsigned long long)e->slot[0].seq, (unsigned long long)e->slot[1].seq,
                        (unsigned long long)e->slot[2].seq, (unsigned long long)done, (unsigned long long)e->have_seq);
            }
            Slot *best = NULL;  // (the newest finished copy)
            for (int i = 0; i < 3; i++) {
                Slot *s = &e->slot[i];
                if (s->seq && s->seq <= done && s->size == size && (!best || s->seq > best->seq)) best = s;
            }
            if (best && best->seq > e->have_seq) {
                if (e->size != size) { free(e->bytes); e->bytes = malloc(size); e->size = size; }
                if (!e->bytes) { e->size = 0; return; }
                vmaInvalidateAllocation(g_vk.vma, best->mem, 0, VK_WHOLE_SIZE);
                memcpy(e->bytes, best->ptr, size);
                e->have_seq = best->seq;
                e->frame = frame;
                fog_publish(q->addr, b->width, b->height, fi->bpb, e->bytes, size);
            }
        }
        if (e->have_seq && e->size == size) {
            memcpy(&q->value, e->bytes + ((uint64_t)q->y * b->width + q->x) * fi->bpb + q->component * bytes, bytes);
            q->valid = true;
            return;
        }
        // Nothing finished yet (a map's first frame): no value this time - the guest keeps what its memory holds, as a
        // Switch CPU reading before the GPU wrote would - unless no copy could be issued. Waiting here cost a stage's
        // first frame in Cap Kingdom ~25 ms of render thread and game thread (Handheld, 2026-11-15); a missed value
        // costs at most one ripple request for a frame or two.
        for (int i = 0; i < 3; i++) if (e->slot[i].seq > done && e->slot[i].size == size) return;
    }
    if (bytes == 4) {  // CTOAD_LOG_PAINT_SYNC=1: what each paint map readback finds changed (tests)
        static int lg = -1;
        static uint64_t n, n_refresh, n_frame, n_epoch, n_gpu, n_none, t_ns, last_wseq[8], last_frame_logged;
        if (lg < 0) lg = getenv("CTOAD_LOG_PAINT_SYNC") != NULL;
        if (lg) {
            int ci = (int)(e - cache);
            bool will = q->refresh_snapshot || e->frame != frame || e->size != size || e->epoch != paint_cpu_epoch;  // (asked, before the check below)
            bool gpu = b->gpu_wgen != last_wseq[ci];
            n++;
            if (will) {
                if (q->refresh_snapshot) n_refresh++;
                if (e->frame != frame) n_frame++;
                if (e->epoch != paint_cpu_epoch) n_epoch++;
                if (gpu) n_gpu++; else n_none++;
                // (would a copy made when the map was written be ready now? the submission that wrote it: done on the
                // GPU, sent but still running, or the one still being recorded)
                { static uint64_t w_done, w_run, w_rec, w_log;
                  if (gpu) { if (b->gfx_wseq <= vk_completed_seq()) w_done++; else if (b->gfx_wseq < vk_pending_seq()) w_run++; else w_rec++; }
                  if (frame - w_log >= 240) { w_log = frame; LOG("[paint-sync] the writing submission at those readbacks: finished %llu, running %llu, not sent yet %llu\n", (unsigned long long)w_done, (unsigned long long)w_run, (unsigned long long)w_rec); w_done = w_run = w_rec = 0; } }
            }
            last_wseq[ci] = b->gpu_wgen;
            if (frame - last_frame_logged >= 240) {
                LOG("[paint-sync] 240 frames: %llu reads; readbacks asked by refresh %llu, new frame %llu, CPU edit %llu; the GPU had written the map before %llu of them, not before %llu\n",
                    (unsigned long long)n, (unsigned long long)n_refresh, (unsigned long long)n_frame, (unsigned long long)n_epoch, (unsigned long long)n_gpu, (unsigned long long)n_none);
                n = n_refresh = n_frame = n_epoch = n_gpu = n_none = t_ns = 0; last_frame_logged = frame;
            }
        }
    }
    // The paint map (4-byte texels: the Wooded Kingdom's poison, PaintObj) is read every frame while Mario is near
    // it, and each frame's first read copied the map back and waited for the GPU to finish everything queued: in the
    // owner's recording (Wooded Kingdom, 4K, 120 FPS asked) the game thread waited there for half of every frame and
    // the game ran at ~51 FPS for as long as he stood there. The map itself rarely changes: in that recording the
    // GPU had not written it since the last copy before ~90-100% of those readbacks. A copy is still the map while
    // nothing recorded has written the texture since (gpu_wgen: drawn, copied, stored, uploaded - on either queue) and the CPU has not
    // handed edits back (paint_cpu_epoch). CTOAD_PAINT_SYNC_ALWAYS=1: a readback every frame, as before.
    static int paint_always = -1;
    if (paint_always < 0) paint_always = getenv("CTOAD_PAINT_SYNC_ALWAYS") && atoi(getenv("CTOAD_PAINT_SYNC_ALWAYS"));
    bool stale = e->frame != frame;
    // (by the map's write count alone, not by the presented frame too: an ask run ahead of the queue comes before the
    // frame's present, and "one copy a frame" then kept a copy the map had since been drawn over - the verification's
    // asks ahead of and behind the queue differed in 91 of 102,000, each with the write count one ahead of the copy's)
    if (bytes == 4 && !paint_always) stale = e->frame == UINT64_MAX || e->wseq != b->gpu_wgen;
    // CTOAD_PAINT_SYNC_VERIFY=1 (tests): each readback left out is made all the same and compared with the copy
    // kept - "[paint-verify]" counts those that differ (none may) and logs the first.
    static int paint_verify = -1;
    if (paint_verify < 0) paint_verify = getenv("CTOAD_PAINT_SYNC_VERIFY") != NULL;
    if (paint_verify && bytes == 4 && e->frame != frame && !stale && !q->refresh_snapshot && e->size == size && e->epoch == paint_cpu_epoch && e->bytes) {
        static uint64_t n_same, n_diff, n_gen_seen, last_log;
        static uint64_t last_gen;
        vk_end_pass();
        st.rt_dirty = true;
        VkCommandBuffer vcb = vk_cmd();
        vk_full_barrier(vcb);
        VkSpan vout = vk_readback(size);
        VkBufferImageCopy vcp = {.bufferOffset = vout.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                 .imageExtent = {b->width, b->height, 1}};
        vkCmdCopyImageToBuffer(vcb, b->image, VK_IMAGE_LAYOUT_GENERAL, vout.buf, 1, &vcp);
        wait_why = "paint verify";
        renderer_flush();
        if (!memcmp(e->bytes, vout.ptr, size)) n_same++;
        else {
            uint64_t nd = 0, first = 0;
            for (uint64_t i = 0; i < size; i++) if (e->bytes[i] != ((const uint8_t *)vout.ptr)[i]) { if (!nd) first = i; nd++; }
            if (n_diff++ < 8) LOG("[paint-verify] DIFFERENT: texture %llx frame %llu: %llu bytes differ, the first at %llu (kept gen %llu)\n",
                                  (unsigned long long)q->addr, (unsigned long long)frame, (unsigned long long)nd, (unsigned long long)first, (unsigned long long)e->gen);
        }
        if (e->gen != last_gen) last_gen = e->gen, n_gen_seen++;
        e->frame = frame;  // (once a frame, as the readback it stands for)
        if (frame - last_log >= 600) {
            last_log = frame;
            LOG("[paint-verify] so far: %llu left-out readbacks equal to the kept copy, %llu different; %llu copies made in between\n",
                (unsigned long long)n_same, (unsigned long long)n_diff, (unsigned long long)n_gen_seen);
        }
    }
    static uint64_t paint_gens;
    bool need = q->refresh_snapshot || stale || e->size != size || (bytes == 4 && e->epoch != paint_cpu_epoch);
    q->dbg_path = 1, q->dbg_wgen = b->gpu_wgen, q->dbg_wseq = (uint32_t)e->wseq, q->dbg_frame = frame;
    if (need && bytes == 4 && !paint_always) {
        const uint8_t *cp = paint_copy_current(t, b, size);
        if (cp) {
            if (e->size != size) { free(e->bytes); e->bytes = malloc(size); e->size = size; }
            if (!e->bytes) { e->size = 0; return; }
            memcpy(e->bytes, cp, size);
            e->wseq = b->gpu_wgen, e->frame = frame, e->epoch = paint_cpu_epoch, e->gen = ++paint_gens;
            need = false;
            q->dbg_path = 2;
            if (paint_verify) {  // (the copy at the read, made all the same and compared)
                static uint64_t v_same, v_diff, v_log;
                vk_end_pass();
                st.rt_dirty = true;
                VkCommandBuffer vcb = vk_cmd();
                vk_full_barrier(vcb);
                VkSpan vout = vk_readback(size);
                VkBufferImageCopy vcp = {.bufferOffset = vout.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                         .imageExtent = {b->width, b->height, 1}};
                vkCmdCopyImageToBuffer(vcb, b->image, VK_IMAGE_LAYOUT_GENERAL, vout.buf, 1, &vcp);
                wait_why = "paint verify";
                renderer_flush();
                if (!memcmp(e->bytes, vout.ptr, size)) v_same++;
                else if (v_diff++ < 8) LOG("[paint-verify] DIFFERENT (copy at the write): texture %llx frame %llu\n", (unsigned long long)q->addr, (unsigned long long)frame);
                if (frame - v_log >= 600) {
                    v_log = frame;
                    LOG("[paint-verify] copies made at the write: %llu equal to a copy at the read, %llu different\n", (unsigned long long)v_same, (unsigned long long)v_diff);
                }
            }
        }
    }
    {   // CTOAD_LOG_PAINT_SYNC=1: how the copies at the write are doing
        static uint64_t pl;
        if (bytes == 4 && getenv("CTOAD_LOG_PAINT_SYNC") && frame - pl >= 240) {
            pl = frame;
            LOG("[paint-sync] copies at the write: %llu made, %llu used at a read (%llu of them waited for their submission)\n",
                (unsigned long long)paint_copy_made, (unsigned long long)paint_copy_used, (unsigned long long)paint_copy_waited);
            paint_copy_made = paint_copy_used = paint_copy_waited = 0;
        }
    }
    if (need) {
        q->dbg_path = 3;
        vk_end_pass();
        st.rt_dirty = true;
        VkCommandBuffer cb = vk_cmd();
        vk_full_barrier(cb);
        e->wseq = b->gpu_wgen;  // (what the copy holds: writes up to here)
        VkSpan out = vk_readback(size);
        VkBufferImageCopy cp = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                .imageExtent = {b->width, b->height, 1}};
        vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &cp);
        wait_why = bytes == 4 ? "paint CPU feedback probe" : "fog CPU feedback probe";
        renderer_flush();
        if (e->size != size) { free(e->bytes); e->bytes = malloc(size); e->size = size; }
        if (!e->bytes) { e->size = 0; return; }
        memcpy(e->bytes, out.ptr, size);
        e->frame = frame;
        e->epoch = paint_cpu_epoch;
        e->gen = ++paint_gens;
    }
    if (q->snapshot) {
        uint64_t span = q->guest_pitch * (b->height - 1) + row_bytes;
        if (!paint_register_shared(t, span)) return;
        // (the caller's rows already hold this copy: PaintObj's attack sensor asks ~28 times a frame, and each ask
        // copied the 553 KB map here and again into the game's rows)
        q->gen = e->gen;
        q->unchanged = !paint_always && e->gen && q->have_gen == e->gen;
        if (!q->unchanged) memcpy(q->snapshot, e->bytes, size);
        q->snapshot_width = b->width; q->snapshot_height = b->height;
    }
    memcpy(&q->value, e->bytes + ((uint64_t)q->y * b->width + q->x) * fi->bpb + q->component * bytes, bytes);
    q->valid = true;
}

// ================================================================== texture copies
typedef struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; } TexRefRec;
// (renderer_paint_last_writer) a list, with the lists it calls, copies or downsamples into a paint map
static bool paint_list_copies_into(uint64_t handle, int depth) {
    uint64_t p = (uint64_t)(uintptr_t)cmd_list(handle);
    for (int guard = 0; p && guard < 10000000; guard++) {
        CmdRec *r = (CmdRec *)(uintptr_t)p;
        switch (r->op) {
        case CMD_END: return false;
        case CMD_JUMP: p = r->x[0]; continue;
        case CMD_CALL: {
            const uint64_t *h = (const uint64_t *)(void *)r->extra;
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) if (paint_list_copies_into(h[i], depth + 1)) return true;
            break;
        }
        case CMD_COPY_TEXTURE_TO_TEXTURE:
        case CMD_DOWNSAMPLE: {
            const TexRefRec *t = (const TexRefRec *)(void *)r->extra;
            if (paint_tex_is((const NvnTexture *)(uintptr_t)t[1].tex)) return true;
            break;
        }
        default: break;
        }
        p += r->size;
    }
    return false;
}

static void copy_region_dims(NvnTexture *t, const TexRefRec *ref, const FormatInfo **fi, int32_t rg[6], int *level,
                             uint64_t *row, uint64_t *img) {
    *fi = nvn_format_info(t->format);
    memcpy(rg, ref->region, sizeof ref->region);
    if (!rg[3]) rg[3] = (int32_t)t->width;
    if (!rg[4]) rg[4] = (int32_t)t->height;
    if (!rg[5]) rg[5] = 1;
    *level = ref->has_view && (ref->view.setmask & 1) ? ref->view.base_level : 0;
    uint32_t wb = ((uint32_t)rg[3] + (*fi)->bw - 1) / (*fi)->bw, hb = ((uint32_t)rg[4] + (*fi)->bh - 1) / (*fi)->bh;
    *row = st.copy_row_stride ? st.copy_row_stride : (uint64_t)wb * (*fi)->bpb;
    *img = st.copy_image_stride ? st.copy_image_stride : *row * hb;
}

static void copy_buffer_to_texture(uint64_t src, const TexRefRec *dst) {
    snap_reason = "buf2tex"; snapshots_invalidate(NULL);
    NvnTexture *t = (NvnTexture *)(uintptr_t)dst->tex;
    if (!t || !src) return;
    alias_before_write(t, 0, "upload");
    vk_end_pass();
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, dst, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb) return;
    TexBackend *b = vk_tex(t, false);  // prior CPU contents uploaded first
    renderer_mark_gpu_owned(t);
    if (b->aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) return;
    if (b->astc_bw) {  // (blocks would need the CPU decode: not seen in the game yet)
        static int nlog;
        if (nlog++ < 5) LOG("[vk] buffer -> ASTC texture copy skipped (%ux%u)\n", t->width, t->height);
        return;
    }
    bool array = b->layers > 1 && b->depth == 1;
    static int n3d;
    static int ncube;
    if (((b->depth > 1 || g_debug_frame) && n3d++ < 20) || (getenv("CTOAD_LOG_CUBES") && (t->target == 8 || t->target == 9) && ncube++ < 200))
        LOG("[copybuf] %llx -> %p %ux%ux%u f%#x lv%d region %d,%d,%d %dx%dx%d row %llu img %llu\n", (unsigned long long)src, (void *)t,
            t->width, t->height, t->depth, t->format, level, rg[0], rg[1], rg[2], rg[3], rg[4], rg[5], (unsigned long long)row,
            (unsigned long long)img);
    uint32_t hb = ((uint32_t)rg[4] + fi->bh - 1) / fi->bh, wb = ((uint32_t)rg[3] + fi->bw - 1) / fi->bw;
    uint32_t out_bpb = fi->bpb == 3 ? 4 : fi->bpb;
    uint32_t nz = (uint32_t)rg[5];
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    uint64_t out_row = (uint64_t)wb * out_bpb;
    VkSpan s = vk_transient(out_row * hb * nz, 16);
    for (uint32_t z = 0; z < nz; z++)
        for (uint32_t y = 0; y < hb; y++) {
            const uint8_t *sr = (const uint8_t *)(uintptr_t)(src + (uint64_t)z * img + (uint64_t)y * row);
            uint8_t *dr = (uint8_t *)s.ptr + ((uint64_t)z * hb + y) * out_row;
            if (out_bpb == fi->bpb) memcpy(dr, sr, out_row);
            else for (uint32_t x = 0; x < wb; x++) { memcpy(dr + x * 4, sr + x * 3, 3); dr[x * 4 + 3] = 255; }
        }
    VkBufferImageCopy c = {.bufferOffset = s.off, .bufferRowLength = wb * fi->bw, .bufferImageHeight = hb * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    vk_copy_buffer_to_image(cb, b, s.buf, &c);  // (guest texels; a scaled allocation gets them scaled in)
}

// What the GPU writes that the CPU may read - draws into linear textures, copies to / from them, texture -> buffer
// copies (the poison's PaintObj reads its paint map on the CPU: al::getColorFromLinearTexture; issue #3): logged, the
// first 200 of each, so a player's log shows the path. CTOAD_LOG_LINEAR=0: off.
static bool log_linear(void) {
    static int on = -1;
    if (on < 0) on = !getenv("CTOAD_LOG_LINEAR") || atoi(getenv("CTOAD_LOG_LINEAR")) != 0;
    return on;
}

static void copy_texture_to_buffer(const TexRefRec *src, uint64_t dst) {
    NvnTexture *t = (NvnTexture *)(uintptr_t)src->tex;
    if (log_linear()) {
        static int n;
        if (n++ < 200 && t) LOG("[linear] texture %p %ux%u f%#x%s -> buffer %llx (frame %llu)\n", (void *)t, t->width, t->height,
                                t->format, t->flags & 0x10 ? " linear" : "", (unsigned long long)dst,
                                (unsigned long long)renderer_present_count());
    }
    if (!t || !dst || dst < HEAP_BASE) return;
    t = alias_read(t);
    vk_end_pass();
    const FormatInfo *fi;
    int32_t rg[6];
    int level;
    uint64_t row, img;
    copy_region_dims(t, src, &fi, rg, &level, &row, &img);
    if (!fi || !fi->bpb || fi->bpb == 3 || row % fi->bpb) return;
    TexBackend *b = vk_tex(t, false);
    float tsx, tsy;
    renderer_texture_scale(t, &tsx, &tsy);
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImage srcimg = b->image;
    VmaAllocation small_mem = NULL;
    if (b->guest_format && level == 0) {  // (converted back by a blit into the game's format: the driver must allow it)
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(g_vk.phys, b->guest_format, &fp);
        if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) {
            // (an SNORM target drawn as floats on a driver that can't blit into SNORM - textures.c: the float image
            // copied as it is would write twice the bytes asked for; zeros instead, said once)
            static int n;
            if (n++ < 1) LOG("[vk] texture %p (format %d) can't be converted back for the CPU here: zeros\n", (void *)t, b->guest_format);
            memset((void *)(uintptr_t)dst, 0, (size_t)img * (size_t)(rg[5] > 0 ? rg[5] : 1));
            return;
        }
    }
    if (((tsx != 1 || tsy != 1) && level == 0 && !renderer_format_is_depth(t->format)) || (b->guest_format && level == 0)) {
        // the CPU expects guest-sized texels in the game's format: filter the scaled allocation down / convert first
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = b->guest_format ? b->guest_format : b->format,
                                .extent = {t->width, t->height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &srcimg, &small_mem, NULL));
        vk_image_init_layout(cb, srcimg, VK_IMAGE_ASPECT_COLOR_BIT);
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)b->width, (int32_t)b->height, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)t->width, (int32_t)t->height, 1}}};
        vkCmdBlitImage(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, srcimg, VK_IMAGE_LAYOUT_GENERAL, 1, &bl,
                       tsx != 1 || tsy != 1 ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
        vk_full_barrier(cb);
    }
    bool array = b->layers > 1 && b->depth == 1;
    uint32_t nz = (uint32_t)rg[5];
    uint64_t total = img * nz;
    VkSpan out = vk_readback(total);
    VkBufferImageCopy c = {.bufferOffset = out.off, .bufferRowLength = (uint32_t)(row / fi->bpb) * fi->bw,
                           .bufferImageHeight = (uint32_t)(img / row) * fi->bh,
                           .imageSubresource = {b->aspect & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : b->aspect,
                                                (uint32_t)level, array ? (uint32_t)rg[2] : 0, array ? nz : 1},
                           .imageOffset = {rg[0], rg[1], array ? 0 : rg[2]},
                           .imageExtent = {(uint32_t)rg[3], (uint32_t)rg[4], array ? 1 : nz}};
    vkCmdCopyImageToBuffer(cb, srcimg, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    wait_why = "texture -> buffer readback";
    renderer_flush();  // the CPU may read the result right after the fence
    memcpy((void *)(uintptr_t)dst, out.ptr, total);
    if (small_mem) vmaDestroyImage(g_vk.vma, srcimg, small_mem);
}

static void copy_texture(const TexRefRec *src, const TexRefRec *dst, uint64_t flags) {
    snap_reason = "tex2tex"; snapshots_invalidate(NULL);
    NvnTexture *st_ = (NvnTexture *)(uintptr_t)src->tex, *dt = (NvnTexture *)(uintptr_t)dst->tex;
    if (!st_ || !dt) return;
    if (((st_->flags | dt->flags) & 0x10) && log_linear()) {
        static int n;
        if (n++ < 200) LOG("[linear] copy %p %ux%u f%#x%s -> %p addr %llx %ux%u f%#x%s (frame %llu)\n", (void *)st_, st_->width,
                           st_->height, st_->format, st_->flags & 0x10 ? " linear" : "", (void *)dt, (unsigned long long)dt->addr,
                           dt->width, dt->height, dt->format, dt->flags & 0x10 ? " linear" : "",
                           (unsigned long long)renderer_present_count());
    }
    vk_end_pass();
    if (st_ == hud.target && dt != st_ && hud_layer_pending()) hud_read_flush(dt);
    if (dl_on == 2) renderer_flush();  // (CTOAD_VK_DEVLOST_TRACE=2: each copy its own submission, waited on)
    gp_mark(vk_cmd(), "copy texture %ux%u -> %ux%u", st_->width, st_->height, dt->width, dt->height);
    dl_note("copy texture %ux%u f%#x -> %ux%u f%#x (%p -> %p)", st_->width, st_->height, st_->format, dt->width, dt->height,
            dt->format, (void *)st_, (void *)dt);
    TexBackend *s = vk_tex(st_, false), *d = vk_tex(dt, true);
    renderer_mark_gpu_owned(dt);
    if (renderer_texture_presented(dt) && st_->width == dt->width && st_->height == dt->height) renderer_texture_mark_presented(st_);
    renderer_texture_first_write(dt);
    renderer_texture_level_fresh(dt);
    const int32_t *sr = src->region, *dr = dst->region;
    float ssx, ssy, dsx, dsy;
    renderer_texture_scale(st_, &ssx, &ssy);
    renderer_texture_scale(dt, &dsx, &dsy);
    int sx0 = (int)lroundf(sr[0] * ssx), sy0 = (int)lroundf(sr[1] * ssy);
    int dx0 = (int)lroundf(dr[0] * dsx), dy0 = (int)lroundf(dr[1] * dsy);
    int sw = sr[3] ? (int)lroundf(sr[3] * ssx) : (int)s->width, sh = sr[4] ? (int)lroundf(sr[4] * ssy) : (int)s->height;
    int dw = dr[3] ? (int)lroundf(dr[3] * dsx) : (int)d->width, dh = dr[4] ? (int)lroundf(dr[4] * dsy) : (int)d->height;
    uint32_t slv = src->has_view && (src->view.setmask & 1) ? src->view.base_level : 0;
    uint32_t dlv = dst->has_view && (dst->view.setmask & 1) ? dst->view.base_level : 0;
    uint32_t sly = src->has_view && (src->view.setmask & 2) ? src->view.min_layer : 0;
    uint32_t dly = dst->has_view && (dst->view.setmask & 2) ? dst->view.min_layer : 0;
    if (slv >= s->levels || dlv >= d->levels || sly >= s->layers || dly >= d->layers) return;
    {   // whole-image regions are the level's extent, and every region stays inside its level: scaled allocations
        // (internal resolution below 1x) round guest regions past the edge, and out-of-bounds copies / blits are
        // undefined in Vulkan (garbage that changed every frame on NVIDIA: flicker in the depth pyramid's users)
        int slw = (int)level_extent(s->width, slv), slh = (int)level_extent(s->height, slv);
        int dlw = (int)level_extent(d->width, dlv), dlh = (int)level_extent(d->height, dlv);
        if (!sr[3]) sw = slw - sx0;
        if (!sr[4]) sh = slh - sy0;
        if (!dr[3]) dw = dlw - dx0;
        if (!dr[4]) dh = dlh - dy0;
        if (sx0 + sw > slw) sw = slw - sx0;
        if (sy0 + sh > slh) sh = slh - sy0;
        if (dx0 + dw > dlw) dw = dlw - dx0;
        if (dy0 + dh > dlh) dh = dlh - dy0;
        if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    }
    static int n3d;
    static int ncube;  // (cube destinations: CTOAD_LOG_CUBES=1)
    if (g_debug_frame || ct_on() || ((s->depth > 1 || d->depth > 1) && n3d++ < 20) ||
        (getenv("CTOAD_LOG_CUBES") && (dt->target == 8 || dt->target == 9) && ncube++ < 200))
        LOG("[copytex] %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] -> %p %ux%u f%#x lv%u (%d,%d %dx%d) [%ux%u] phys (%d,%d %dx%d) -> (%d,%d %dx%d) flags %llx\n",
            (void *)st_, st_->width, st_->height, st_->format, slv, sr[0], sr[1], sr[3], sr[4], s->width, s->height, (void *)dt, dt->width,
            dt->height, dt->format, dlv, dr[0], dr[1], dr[3], dr[4], d->width, d->height, sx0, sy0, sw, sh, dx0, dy0, dw, dh,
            (unsigned long long)flags);
    if (copy_opt() && sx0 == 0 && sy0 == 0 && dx0 == 0 && dy0 == 0 && sw == (int)s->width && sh == (int)s->height && dw == (int)d->width &&
        dh == (int)d->height && slv == 0 && dlv == 0 && sly == 0 && dly == 0 && alias_make(st_, dt, s, d)) {
        if (ct_on()) LOG("[ct] alias made %p -> %p\n", (void *)st_, (void *)dt);
        return;
    }
    alias_before_write(dt, 0, "copy dst");
    if (naliases) s = alias_read(st_)->backend;
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    vk_checkpoint(cb, "copy texture %ux%u f%#x -> %ux%u f%#x (%d,%d %dx%d -> %d,%d %dx%d)", s->width, s->height, st_->format, d->width,
                  d->height, dt->format, sx0, sy0, sw, sh, dx0, dy0, dw, dh);
    VkImageAspectFlags sa = s->aspect, da = d->aspect;
    if (s->samples > 1 && d->samples == 1 && sw == dw && sh == dh && s->format == d->format && !(sa & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        VkImageResolve rv = {.srcSubresource = {sa, slv, sly, 1}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, 1},
                             .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
        vkCmdResolveImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &rv);
        return;
    }
    if (s->samples != d->samples) return;
    if (sw == dw && sh == dh && s->format == d->format) {
        VkImageCopy c = {.srcSubresource = {sa, slv, sly, 1}, .srcOffset = {sx0, sy0, 0}, .dstSubresource = {da, dlv, dly, 1},
                         .dstOffset = {dx0, dy0, 0}, .extent = {(uint32_t)sw, (uint32_t)sh, 1}};
        vkCmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
        return;
    }
    // scaled / converting copy: the game builds its depth pyramid this way (nearest), colour copies filter if asked
    bool depth = (sa | da) & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    if (depth && s->format != d->format) return;
    VkImageBlit bl = {.srcSubresource = {depth ? (sa & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : sa) : sa, slv, sly, 1},
                      .srcOffsets = {{sx0, sy0, 0}, {sx0 + sw, sy0 + sh, 1}},
                      .dstSubresource = {depth ? (da & VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_ASPECT_DEPTH_BIT : da) : da, dlv, dly, 1},
                      .dstOffsets = {{dx0, dy0, 0}, {dx0 + dw, dy0 + dh, 1}}};
    bool linear = (flags & 1) && !depth && !rt_kind(st_->format);
    dl_note("  blit %p lv%u/%u %ux%u (%d,%d %dx%d) -> %p lv%u/%u %ux%u (%d,%d %dx%d) %s", (void *)s->image, slv, s->levels, s->width,
            s->height, sx0, sy0, sw, sh, (void *)d->image, dlv, d->levels, d->width, d->height, dx0, dy0, dw, dh, linear ? "linear" : "nearest");
    vkCmdBlitImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &bl, linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
}

// ================================================================== present helpers (device.c)
static VkPipelineLayout present_layout;
static VkDescriptorSetLayout present_set_layout;

static VkPipeline present_pipeline(VkFormat fmt) {
    static struct { VkFormat f; VkPipeline p; } cache[4];
    for (int i = 0; i < 4; i++) if (cache[i].p && cache[i].f == fmt) return cache[i].p;
    if (!present_layout) {
        VkDescriptorSetLayoutBinding b = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &present_set_layout));
        // (vertex: flip and crop; fragment: the Colour settings, present_colour)
        VkPushConstantRange r[2] = {{VK_SHADER_STAGE_VERTEX_BIT, 0, 32}, {VK_SHADER_STAGE_FRAGMENT_BIT, 32, 64}};
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &present_set_layout, .pushConstantRangeCount = 2, .pPushConstantRanges = r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &present_layout));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("present.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader("present.frag"), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = present_layout};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    for (int i = 0; i < 4; i++) if (!cache[i].p) { cache[i].f = fmt; cache[i].p = p; break; }
    return p;
}

// Scanout shows the bytes the game wrote: sRGB images are read through a UNORM view (no decode), like metal.m.
static VkImageView raw_view(TexBackend *b) {
    VkFormat f = b->format == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM
               : b->format == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM : b->format;
    static const VkComponentMapping id = {0};
    return vk_image_view(b, VK_IMAGE_VIEW_TYPE_2D, f, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

// ---- post passes (Video tab "Anti-aliasing" / "Upscaler"): SMAA 1x at the game image's size, then AMD FSR 1 (EASU
// upscale to the image's size in the window, RCAS sharpen) when it is smaller than its place in the window, as
// metal.m does with MetalFX; or the Mitchell-Netravali filter in FSR 1's place, one pass (owner 2026-12-10). Each pass: a fullscreen triangle into an RGBA8 image (gamma-encoded, like the input);
// up to three inputs (bindings 0-2), sampled linear / clamp.
static VkPipelineLayout post_layout;
static VkDescriptorSetLayout post_set_layout;

// (fmt: the output's format; flush: the HUD layer over a game target - exec.c hud_flush: rgb = src + dst x src alpha)
static VkPipeline post_pipeline_fmt(const char *fs, VkFormat fmt, bool flush) {
    static struct { const char *fs; VkFormat fmt; VkPipeline p; } cache[16];
    for (int i = 0; i < 16; i++) if (cache[i].p && cache[i].fmt == fmt && !strcmp(cache[i].fs, fs)) return cache[i].p;
    if (!post_layout) {
        VkDescriptorSetLayoutBinding b[3];
        for (uint32_t i = 0; i < 3; i++)
            b[i] = (VkDescriptorSetLayoutBinding){i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL};
        VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = b};
        VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &li, NULL, &post_set_layout));
        VkPushConstantRange r = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 64};  // (ui_hdr.frag's: 64; the others 32)
        VkPipelineLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                         .pSetLayouts = &post_set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &r};
        VK_CHECK(vkCreatePipelineLayout(g_vk.dev, &ci, NULL, &post_layout));
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
         .module = vk_builtin_shader("post.vert"), .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
         .module = vk_builtin_shader(fs), .pName = "main"}};
    VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                 .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                 .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                               .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xF};
    if (flush)
        cba = (VkPipelineColorBlendAttachmentState){.blendEnable = VK_TRUE, .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
                                                    .dstColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA, .colorBlendOp = VK_BLEND_OP_ADD,
                                                    .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
                                                    .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 7};
    VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1,
                                              .pAttachments = &cba};
    VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn};
    VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                        .pColorAttachmentFormats = &fmt};
    VkPipelineDepthStencilStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2,
                                       .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vs,
                                       .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
                                       .pColorBlendState = &cb, .pDynamicState = &dy, .layout = post_layout};
    VkPipeline p;
    VK_CHECK(vkCreateGraphicsPipelines(g_vk.dev, g_vk.pcache, 1, &pi, NULL, &p));
    for (int i = 0; i < 16; i++) if (!cache[i].p) { cache[i].fs = fs; cache[i].fmt = fmt; cache[i].p = p; break; }
    return p;
}
// (HDR output: the anti-aliased / upscaled picture in half floats too - its highlights above 1 stay: post_image 2..4)
static bool post_colour_hdr(const char *fs) {
    return vk_hdr_picture() && (!strcmp(fs, "smaa_blend.frag") || !strcmp(fs, "fxaa.frag") || !strcmp(fs, "easu.frag") ||
                                !strcmp(fs, "rcas.frag"));
}
static VkPipeline post_pipeline(const char *fs) {
    VkFormat fmt = !strcmp(fs, "cas.frag") || !strcmp(fs, "dlss_rcas.frag") || !strcmp(fs, "hud_over.frag") || post_colour_hdr(fs)
                 ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
    return post_pipeline_fmt(fs, fmt, false);
}

// The game draws into its picture after a layout drew into the HUD layer in this frame (a 3D picture over a menu's
// background - the pause menu's Mario and Cappy): the layer goes into the picture first, as the game had drawn it
// there (at the picture's resolution), and starts empty again - what the game draws next lands over it, in order.
static void hud_flush(VkCommandBuffer cb, NvnTexture *t) {
    TexBackend *d = post_image(7, hud.w, hud.h), *b = vk_tex(t, true);
    NvnTextureView nv = {0};
    VkImageView v = vk_view(t, &nv, false, true, TEXTYPE_2D);
    if (!d->image || !b || !v) return;
    VkPipeline pipe = post_pipeline_fmt("hud_flush.frag", b->format, true);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = v,
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {b->width, b->height}},
                          .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    VkDescriptorSet ds = vk_alloc_set(post_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), post_view(d), VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, post_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)b->width, (float)b->height, 0, 1};
    VkRect2D sc = {{0, 0}, {b->width, b->height}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pc[8] = {1.0f / b->width, 1.0f / b->height};
    vkCmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    vk_full_barrier(cb);
    hud.written = 0;  // (empty: the next layout draw clears it)
    static int n;
    if (n++ < 3) LOG("[hud] the game drew into its picture over the layer: the layer flattened into it first\n");
}

static void prewarm_post_pipelines(void) {
    static const char *const filters[] = {
        "smaa_edge.frag", "smaa_weight.frag", "smaa_blend.frag", "easu.frag", "rcas.frag", "mitchell.frag",
#ifdef _WIN32
        "cas.frag",
        "dlss_rcas.frag",
#endif
    };
    for (size_t i = 0; i < sizeof filters / sizeof *filters; i++) post_pipeline(filters[i]);
}

// Post image `i` at w x h. 0, 1: SMAA edges / weights, 2: SMAA output,
// 3, 4: FSR EASU / RCAS (RGBA8). 5, 6: CAS / RCAS on DLSS (half float).
static TexBackend *post_image(int i, uint32_t w, uint32_t h) {
    static TexBackend img[9];
    TexBackend *d = &img[i];
    VkFormat format = i >= 5 || (i >= 2 && i <= 4 && vk_hdr_picture()) ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
    if (d->image && (d->width != w || d->height != h || d->format != format)) {
        vk_views_forget(d);
        vk_defer_image(d->image, d->mem);
        d->image = VK_NULL_HANDLE;
        d->mem = VK_NULL_HANDLE;
    }
    if (!d->image) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = format, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = format; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        vk_image_init_layout(vk_cmd(), d->image, d->aspect);
    }
    return d;
}

static VkImageView post_view(TexBackend *d) {
    static const VkComponentMapping id = {0};
    return vk_image_view(d, VK_IMAGE_VIEW_TYPE_2D, d->format, 0, 1, 0, 1, id, VK_IMAGE_ASPECT_COLOR_BIT);
}

// SMAA's lookup textures (runtime/nvn/smaa_data.c): 0 = area (160 x 560 R8G8), 1 = search (64 x 16 R8), uploaded once.
static VkImageView smaa_lut(int i) {
    static TexBackend t[2];
    TexBackend *d = &t[i];
    if (!d->image) {
        extern const unsigned char *smaa_area_tex(void);
        extern const unsigned char *smaa_search_tex(void);
        uint32_t w = i ? 64 : 160, h = i ? 16 : 560, bpp = i ? 1 : 2;
        VkFormat f = i ? VK_FORMAT_R8_UNORM : VK_FORMAT_R8G8_UNORM;
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                                .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &d->image, &d->mem, NULL));
        d->format = f; d->width = w; d->height = h; d->depth = 1; d->layers = 1; d->levels = 1;
        d->samples = 1; d->aspect = VK_IMAGE_ASPECT_COLOR_BIT; d->base_type = VK_IMAGE_VIEW_TYPE_2D;
        VkCommandBuffer cb = vk_cmd();
        vk_image_init_layout(cb, d->image, d->aspect);
        VkSpan s = vk_transient_copy(i ? smaa_search_tex() : smaa_area_tex(), (uint64_t)w * h * bpp, 16);
        VkBufferImageCopy c = {.bufferOffset = s.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
        vkCmdCopyBufferToImage(cb, s.buf, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    }
    return post_view(d);
}

// One post pass (outside the window image's rendering): srcs (bindings 0..n-1) -> dst, fragment shader `fs`.
// clear: start from zero (SMAA's edge pass only writes edge pixels; its weights / output read them).
static void post_pass(VkCommandBuffer cb, const char *fs, const VkImageView *srcs, int n, TexBackend *dst, const float pc[8],
                      bool clear) {
    VkPipeline pipe = post_pipeline(fs);  // (before the rendering begins: created inside it, the NVIDIA driver crashed)
    vk_full_barrier(cb);
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = post_view(dst),
                                    .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {dst->width, dst->height}},
                          .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    VkDescriptorSet ds = vk_alloc_set(post_set_layout);
    VkDescriptorImageInfo ii[3];
    VkWriteDescriptorSet w[3];
    for (int i = 0; i < n; i++) {
        ii[i] = (VkDescriptorImageInfo){vk_default_sampler(true), srcs[i], VK_IMAGE_LAYOUT_GENERAL};
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = (uint32_t)i,
                                      .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                      .pImageInfo = &ii[i]};
    }
    vkUpdateDescriptorSets(g_vk.dev, (uint32_t)n, w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, post_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)dst->width, (float)dst->height, 0, 1};
    VkRect2D sc = {{0, 0}, {dst->width, dst->height}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    vkCmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
}

// The view the present samples: the game image, or its anti-aliased / upscaled version. ow x oh: the whole image's
// size in the window (its crop is drawn into the viewport).
static VkImageView post_process(VkCommandBuffer cb, TexBackend *b, double ow_d, double oh_d) {
    VkImageView v = raw_view(b);
    bool smaa = g_settings.antialias == AA_SMAA;
    uint32_t ow = (uint32_t)lround(ow_d), oh = (uint32_t)lround(oh_d);
    if (ow > 16384) ow = 16384;
    if (oh > 16384) oh = 16384;
#ifndef __APPLE__  // (the temporal upscalers: every Vulkan build)
    // Native AA resolves at the chosen internal resolution. Present can then
    // sample that image at the window size, just as it does without temporal AA.
    // Passing the window extent here rejected fixed-resolution Native AA while
    // leaving its viewport jitter active (e.g. 4K internal on a 1080p display).
    bool native_aa = vk_temporal_enabled() && *settings_temporal_mode() == DLSS_DLAA;
    uint32_t temporal_w = native_aa ? b->width : ow, temporal_h = native_aa ? b->height : oh;
    VkImageView dlss = vk_dlss_upscale(cb, b, v, temporal_w, temporal_h, renderer_present_count());
    if (dlss) {
        ow = temporal_w;
        oh = temporal_h;
        bool fsr3 = g_settings.temporal_backend == TEMPORAL_FSR3 || g_settings.temporal_backend == TEMPORAL_FSR4 ||
                    g_settings.temporal_backend == TEMPORAL_FSR2;  // (FSR 2 too: its RCAS in its own passes)
        int cas_strength = *settings_temporal_cas_sharpness();
        bool cas = *settings_temporal_cas() && cas_strength > 0;
        int rcas_strength = fsr3 ? 0 : *settings_temporal_sharpness(); // FSR's own RCAS ran inside its dispatch
        if (!cas && !rcas_strength) return dlss;
        extern void vk_frame_suspend(void), vk_frame_resume(void);
        vk_frame_suspend();
        if (rcas_strength > 0) {
            TexBackend *sharp = post_image(6, ow, oh);
            float pc[8] = {exp2f(-2.0f * (1.0f - rcas_strength * 0.01f)), 0, 0, 0, (float)ow, (float)oh};
            post_pass(cb, "dlss_rcas.frag", &dlss, 1, sharp, pc, false);
            vk_full_barrier(cb);
            dlss = post_view(sharp);
        }
        if (cas) {
            TexBackend *sharp = post_image(5, ow, oh);
            float pc[8] = {cas_strength * 0.01f};
            post_pass(cb, "cas.frag", &dlss, 1, sharp, pc, false);
            vk_full_barrier(cb);
            dlss = post_view(sharp);
        }
        vk_frame_resume();
        return dlss;
    }
#endif
    bool larger = ow > b->width + 1 || oh > b->height + 1;  // (an upscale only)
    bool fsr = larger && g_settings.upscaler == UPSCALE_FSR1, mitchell = larger && g_settings.upscaler == UPSCALE_MITCHELL;
    bool fxaa = g_settings.antialias == AA_FXAA;
    if (!smaa && !fsr && !mitchell && !fxaa) return v;
    extern void vk_frame_suspend(void);
    extern void vk_frame_resume(void);
    vk_frame_suspend();
    if (smaa) {  // SMAA 1x: luma edges -> blending weights -> neighbourhood blending
        float w = (float)b->width, h = (float)b->height;
        float m[8] = {1.0f / w, 1.0f / h, w, h};
        TexBackend *edges = post_image(0, b->width, b->height), *weights = post_image(1, b->width, b->height);
        TexBackend *out = post_image(2, b->width, b->height);
        VkImageView in[3] = {v};
        post_pass(cb, "smaa_edge.frag", in, 1, edges, m, true);
        VkImageView wi[3] = {post_view(edges), smaa_lut(0), smaa_lut(1)};
        post_pass(cb, "smaa_weight.frag", wi, 3, weights, m, true);
        VkImageView bi[3] = {v, post_view(weights)};
        post_pass(cb, "smaa_blend.frag", bi, 2, out, m, false);
        v = post_view(out);
    }
    if (fxaa) {  // FXAA: one pass (shaders.c fxaa.frag), into SMAA's output image (only one of them runs)
        float m[8] = {1.0f / b->width, 1.0f / b->height, (float)b->width, (float)b->height};
        TexBackend *out = post_image(2, b->width, b->height);
        VkImageView in[3] = {v};
        post_pass(cb, "fxaa.frag", in, 1, out, m, false);
        v = post_view(out);
    }
    if (fsr) {
        float iw = (float)b->width, ih = (float)b->height;
        TexBackend *e = post_image(3, ow, oh), *r = post_image(4, ow, oh);
        float pe[8] = {iw / ow, ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f, iw, ih};
        VkImageView ei[3] = {v};
        post_pass(cb, "easu.frag", ei, 1, e, pe, false);
        v = post_view(e);
        if (g_settings.fsr1_sharpness > 0) {
            float pr[8] = {exp2f(-2.0f * (1.0f - g_settings.fsr1_sharpness * 0.01f)), 0, 0, 0, (float)ow, (float)oh};
            VkImageView ri_[3] = {v};
            post_pass(cb, "rcas.frag", ri_, 1, r, pr, false);
            v = post_view(r);
        }
    }
    if (mitchell) {
        float iw = (float)b->width, ih = (float)b->height;
        TexBackend *e = post_image(3, ow, oh);  // (EASU's image: only one of them runs)
        float pe[8] = {iw / ow, ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f, iw, ih};
        VkImageView ei[3] = {v};
        post_pass(cb, "mitchell.frag", ei, 1, e, pe, false);
        v = post_view(e);
    }
    vk_full_barrier(cb);
    vk_frame_resume();
    {
        static uint32_t piw, pih, pow_, poh;
        static int psm = -1, pup = -1, up;
        up = fsr ? 1 : mitchell ? 2 : 0;
        if (b->width != piw || b->height != pih || ow != pow_ || oh != poh || smaa != psm || up != pup)
            LOG("[post] %ux%u%s%s -> %ux%u\n", b->width, b->height, smaa ? " smaa" : "", fsr ? " fsr1" : mitchell ? " mitchell" : "", ow, oh);
        piw = b->width; pih = b->height; pow_ = ow; poh = oh; psm = smaa; pup = up;
    }
    return v;
}

// Inside the window image's rendering (device.c vk_frame_begin): the game image into (vx, vy, vw, vh).
// (The layer was also sharpened here, 0.4.4 - 0.5.4, "Sharper HUD and menus": an unsharp mask over the enlarged art,
// which made its bilinear steps stand out. HUD quality High enlarges the art itself instead: hud_filter_strength.)
// The HUD layer over the (upscaled) picture, at the layer's size (begin_hud_pass); then whether the next frames use it.
// The picture is the window texture's bytes (sRGB: the game copies its picture in through an sRGB view), the layer
// linear (as the game's picture): mixed in linear light.
static VkImageView hud_composite(VkCommandBuffer cb, TexBackend *b, VkImageView src, double ow_d, double oh_d) {
    uint32_t ow = (uint32_t)lround(fmin(ow_d, 16384)), oh = (uint32_t)lround(fmin(oh_d, 16384));
    if (hud.written && hud.written >= hud.drawn && hud.w && hud.h && ow && oh) {
        TexBackend *layer = post_image(7, hud.w, hud.h);
        extern void vk_frame_suspend(void), vk_frame_resume(void);
        vk_frame_suspend();
        TexBackend *out = post_image(8, ow, oh);
        VkImageView in[3] = {src, post_view(layer)};
        float pc[8] = {1.0f / ow, 1.0f / oh};
        post_pass(cb, "hud_over.frag", in, 2, out, pc, false);
        vk_full_barrier(cb);
        vk_frame_resume();
        src = post_view(out);
    }
    static int env = -1;
    if (env < 0) env = getenv("CTOAD_HUD_LAYER") ? atoi(getenv("CTOAD_HUD_LAYER")) != 0 : 1;
#ifndef __APPLE__
    bool temporal = vk_temporal_enabled();
#else
    bool temporal = false;
#endif
    // (Only then: a picture already at the window's size has its HUD drawn into it at that size. The 0.4.4 sharpening
    // turned the layer on for itself, also in handheld mode - the window showing the 1280x720 corner of a 1600x900
    // texture - where the layer is not placed for that crop: the pause menu lost its blurred scene and its footer on
    // a handheld PC, 0.4.4 / 0.4.5.)
    bool on = env && ow && oh && (temporal || ow > b->width + 1 || oh > b->height + 1);
    if (on != hud.on || (on && (ow != hud.w || oh != hud.h)))
        LOG("[hud] layer %s (%ux%u, the picture %ux%u%s)\n", on ? "on" : "off", ow, oh, b->width, b->height, temporal ? ", temporal" : "");
    hud.on = on;
    if (on) hud.w = ow, hud.h = oh;
    hud.epoch++;
    return src;
}

static void present_view(VkCommandBuffer cb, VkImageView src, float vx, float vy, float vw, float vh, const float pv[8]);
// (the menu's live picture: the picture this frame was presented from, after its post-processing and HUD layer)
static VkImageView g_present_last;
static float g_present_last_pv[8];

bool g_present_hidden;  // (device.c: the settings menu covers the window - only its live picture shows the game)
void vk_present_draw(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh, const float pv[8]) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    VkImageView src = post_process(cb, b, pv[6] > 0 ? vw / pv[6] : vw, pv[7] > 0 ? vh / pv[7] : vh);
    src = hud_composite(cb, b, src, pv[6] > 0 ? vw / pv[6] : vw, pv[7] > 0 ? vh / pv[7] : vh);
    g_present_last = src;
    memcpy(g_present_last_pv, pv, sizeof g_present_last_pv);
    if (!g_present_hidden) present_view(cb, src, vx, vy, vw, vh, pv);
}

// The menu's HDR calibration (menu.mm hdr_cal), this frame: r[0..3] its pattern's rectangle (window pixels: x0 y0 x1
// y1) and r[4..7] the card's (x1 <= x0: none); r[8] the pattern's white in nits, r[9] its black, r[10] the card's white.
// Called each frame the calibration is drawn, before the menu goes over the window; NULL: off.
static float g_hdr_cal[11];
static bool g_hdr_cal_on;
void vk_hdr_cal(const float r[11]) {
    g_hdr_cal_on = r != NULL;
    if (r) memcpy(g_hdr_cal, r, sizeof g_hdr_cal);
}

// HDR output: the menu and overlays, drawn into an SDR image of their own (device.c overlay_draw), over the HDR10
// window inside its rendering (ui_hdr.frag). vk_ui_hdr_prepare first, outside any rendering (the pipeline is made there).
void vk_ui_hdr_prepare(void) { (void)post_pipeline_fmt("ui_hdr.frag", g_vk.sc_format, true); }
void vk_ui_hdr_draw(VkCommandBuffer cb, VkImageView ui, uint32_t w, uint32_t h) {
    VkPipeline pipe = post_pipeline_fmt("ui_hdr.frag", g_vk.sc_format, true);
    VkDescriptorSet ds = vk_alloc_set(post_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(false), ui, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &wr, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, post_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
    VkRect2D sc = {{0, 0}, {w, h}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pc[16] = {(float)g_settings.hdr_ui_white, 0, 0, 0, g_settings.hdr_eotf22 ? 1.0f : 0.0f};
    if (g_hdr_cal_on) {  // (the menu's HDR calibration: vk_hdr_cal)
        pc[1] = g_hdr_cal[8], pc[2] = g_hdr_cal[9], pc[3] = g_hdr_cal[10];
        memcpy(pc + 8, g_hdr_cal, 8 * sizeof *pc);
    }
    vkCmdPushConstants(cb, post_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 64, pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
}

// The picture vk_present_draw just drew, again at another place and size - plainly scaled, without running the
// post-processing (anti-aliasing, upscalers, their history) a second time: the settings menu's live picture.
void vk_present_draw_again(VkCommandBuffer cb, float vx, float vy, float vw, float vh) {
    if (g_present_last) present_view(cb, g_present_last, vx, vy, vw, vh, g_present_last_pv);
}

// present.frag's output (device.c sets it per target): 0 SDR bytes, 1 HDR10 (the window is HDR: g_vk.sc_hdr), 2 the
// source as it is (a window image already presented, drawn again)
int g_present_out;

// present.frag's constants (shaders.c): c.y the output (g_present_out), c.w gamma 2.2 decoding (HDR: SDR gamma
// emulation), e.x UI brightness (nits). (The scene's colour grading is in the game's HDR composite: translate.c
// comp_main - the HUD and menus keep their colours.) SDR: the picture's bytes as before.
static void present_colour(float out[16]) {
    const Settings *s = &g_settings;
    float k[16] = {0, (float)g_present_out, 0, s->hdr_eotf22 ? 1.0f : 0.0f, 0, 0, 0, 0,
                   (float)s->hdr_ui_white, 0, 0, 0, 0, 0, 0, 0};
    memcpy(out, k, sizeof k);
}

static void present_view(VkCommandBuffer cb, VkImageView src, float vx, float vy, float vw, float vh, const float pv[8]) {
    VkPipeline p = present_pipeline(g_vk.sc_format);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), src, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                              .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &w, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {vx, vy, vw, vh, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pv);
    float colour[16];
    present_colour(colour);
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 32, 64, colour);
    vkCmdDraw(cb, 3, 1, 0, 0);
    VkViewport full = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    vkCmdSetViewport(cb, 0, 1, &full);
}

// Screenshot of a game texture (presented crop applied to build/frame_* shots), via the present shader into RGBA8.
void renderer_save_texture_tex(TexBackend *b, const char *path) {
    if (!b || !b->image || (b->aspect & ~VK_IMAGE_ASPECT_COLOR_BIT)) return;
    extern const float *vk_shot_crop(void);
    float crop[4] = {0, 0, 1, 1};
    if (strstr(path, "frame_")) memcpy(crop, vk_shot_crop(), sizeof crop);
    uint32_t w = (uint32_t)(b->width * crop[2]), h = (uint32_t)(b->height * crop[3]);
    if (!w || !h) return;
    vk_end_pass();
    VkImage img;
    VmaAllocation mem;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &img, &mem, NULL));
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    vk_image_init_layout(cb, img, VK_IMAGE_ASPECT_COLOR_BIT);
    VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                 .format = VK_FORMAT_R8G8B8A8_UNORM, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkImageView tv;
    VK_CHECK(vkCreateImageView(g_vk.dev, &vci, NULL, &tv));
    VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = tv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
    VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = 1,
                          .colorAttachmentCount = 1, .pColorAttachments = &ca};
    vkCmdBeginRendering(cb, &ri);
    VkPipeline p = present_pipeline(VK_FORMAT_R8G8B8A8_UNORM);
    VkDescriptorSet ds = vk_alloc_set(present_set_layout);
    VkDescriptorImageInfo ii = {vk_default_sampler(true), raw_view(b), VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = 0, .descriptorCount = 1,
                               .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii};
    vkUpdateDescriptorSets(g_vk.dev, 1, &wr, 0, NULL);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout, 0, 1, &ds, 0, NULL);
    VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
    VkRect2D sc = {{0, 0}, {w, h}};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    float pv[8] = {renderer_origin_lower_left() && !strstr(path, "window") ? 1.0f : 0.0f, 0, 0, 0, crop[0], crop[1], crop[2], crop[3]};
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 32, pv);
    static const float neutral[16] = {0};  // (a game texture as SDR bytes: no Colour settings)
    vkCmdPushConstants(cb, present_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 32, 64, neutral);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
    vk_full_barrier(cb);
    VkSpan out = vk_readback((uint64_t)w * h * 4);
    VkBufferImageCopy c = {.bufferOffset = out.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, out.buf, 1, &c);
    renderer_flush();
    vk_save_png(path, out.ptr, w, h);
    vkDestroyImageView(g_vk.dev, tv, NULL);
    vmaDestroyImage(g_vk.vma, img, mem);
}

// ================================================================== executor (renderer.m exec_list)
// ---- A paint map ask answered inside a list (rqueue.c rq_ask). The render thread looked at a waiting ask only
// between two queued lists, and one list is most of a frame: on a handheld PC each ask waited 2.3 ms on average, four
// or five a frame, in the Wooded Kingdom's poison (the owner's recording there: 36-61 FPS; the game thread 27% of its
// time in that wait). The ask needs only what writes a paint map to be recorded - so the commands of the running list
// that do are counted ahead (the whole list, with the lists it calls) and as they run, and once none is left, no
// paint map is the colour target and no CPU edit waits for its upload, the ask is answered between two commands.
// CTOAD_PAINT_MID=0: between lists only, as before.
static bool paint_cmd_writes(const CmdRec *r) {
    const void *x = r->extra;
    switch (r->op) {
    case CMD_SET_RENDER_TARGETS: {
        const struct { uint64_t tex[8]; } *rt = x;
        int n = (int)r->x[0] > 8 ? 8 : (int)r->x[0];
        for (int i = 0; i < n; i++) if (paint_tex_is((const NvnTexture *)(uintptr_t)rt->tex[i])) return true;
        return false;
    }
    case CMD_CLEAR_TEXTURE: case CMD_COPY_BUFFER_TO_TEXTURE: {
        const struct { uint64_t tex; } *t = x;
        return paint_tex_is((const NvnTexture *)(uintptr_t)t->tex);
    }
    case CMD_COPY_TEXTURE_TO_TEXTURE: case CMD_DOWNSAMPLE: {
        const TexRefRec *t = (const TexRefRec *)x;
        return paint_tex_is((const NvnTexture *)(uintptr_t)t[1].tex);
    }
    default: return false;
    }
}
static uint64_t paint_list_count(uint64_t handle, int depth) {  // (the walk exec_list makes)
    uint64_t p = (uint64_t)(uintptr_t)cmd_list(handle), n = 0;
    for (int guard = 0; p && guard < 10000000; guard++) {
        CmdRec *r = (CmdRec *)(uintptr_t)p;
        if (r->op == CMD_END) break;
        if (r->op == CMD_JUMP) { p = r->x[0]; continue; }
        if (r->op == CMD_CALL) {
            const uint64_t *h = (const uint64_t *)(void *)r->extra;
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) n += paint_list_count(h[i], depth + 1);
        } else n += paint_cmd_writes(r);
        p += r->size;
    }
    return n;
}
static uint64_t g_item_handle, g_item_serial, g_item_paint_done;  // the queued list being run; its paint map writes run so far
static bool g_item_active;
static void paint_ask_poll(uint64_t seq) {
    extern bool rq_ask_mid_begin(uint64_t seq);
    extern void rq_ask_mid_serve(uint64_t seq);
    extern bool renderer_paint_upload_pending(void);
    static int on = -1;
    if (on < 0) { const char *e = getenv("CTOAD_PAINT_MID"); on = !e || atoi(e) != 0; }
    static struct { uint64_t seq, item, total, epoch; bool ok; } mid;
    if (!on || !g_item_active || dq_on) return;
    if (mid.seq != seq || mid.item != g_item_serial) {
        mid.seq = seq, mid.item = g_item_serial, mid.epoch = g_paint_set_epoch;
        mid.ok = rq_ask_mid_begin(seq);
        // (counted once a list, not once an ask: the single texel reads ask hundreds of times a frame)
        static struct { uint64_t item, epoch, total; } cnt;
        if (mid.ok && (cnt.item != g_item_serial || cnt.epoch != g_paint_set_epoch))
            cnt.item = g_item_serial, cnt.epoch = g_paint_set_epoch, cnt.total = paint_list_count(g_item_handle, 0);
        mid.total = mid.ok ? cnt.total : 0;
    }
    if (!mid.ok || mid.epoch != g_paint_set_epoch || g_item_paint_done != mid.total) return;
    for (int i = 0; i < st.rt.ncolor && i < 8; i++) if (paint_tex_is(st.rt.color[i])) return;
    if (renderer_paint_upload_pending()) return;
    rq_ask_mid_serve(seq);
}
static void exec_list(uint64_t handle, int depth) {
    extern uint64_t rq_ask_waiting(void);
    uint64_t p = (uint64_t)(uintptr_t)cmd_list(handle);  // (records live in host memory: runtime/nvn/cmdbuf.c)
    if (!p) return;
    for (int guard = 0; guard < 10000000; guard++) {
        CmdRec *r = (CmdRec *)(uintptr_t)p;
        void *x = r->extra;
        {   // (a paint map ask waiting: paint_ask_poll)
            uint64_t ask = rq_ask_waiting();
            if (ask) paint_ask_poll(ask);
            if (g_item_active && (r->op == CMD_SET_RENDER_TARGETS || r->op == CMD_CLEAR_TEXTURE || r->op == CMD_COPY_BUFFER_TO_TEXTURE ||
                                  r->op == CMD_COPY_TEXTURE_TO_TEXTURE || r->op == CMD_DOWNSAMPLE))
                g_item_paint_done += paint_cmd_writes(r);
        }
        if (r->op < CMD_COUNT) op_counts[r->op]++;
        if (g_debug_frame) {  // CTOAD_DEBUG_CMDS=2: every command executed
            static int every = -1;
            if (every < 0) { const char *e = getenv("CTOAD_DEBUG_CMDS"); every = e && atoi(e) >= 2; }
            if (every) LOG("[cmd]   list %llx op %u x %llx %llx %llx\n", (unsigned long long)handle, r->op, (unsigned long long)r->x[0],
                           (unsigned long long)r->x[1], (unsigned long long)r->x[2]);
        }
        switch (r->op) {
        case CMD_END: return;
        case CMD_JUMP: p = r->x[0]; continue;
        case CMD_CALL: {
            const uint64_t *h = x;
            static int logcalls = -1;
            if (logcalls < 0) logcalls = getenv("CTOAD_DEBUG_CMDS") != NULL;
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) {
                if (g_debug_frame && logcalls) LOG("[cmd] call list %llx (depth %d)\n", (unsigned long long)h[i], depth + 1);
                exec_list(h[i], depth + 1);
                if (g_debug_frame && logcalls) LOG("[cmd] return from %llx\n", (unsigned long long)h[i]);
            }
            break;
        }
        case CMD_BIND_PROGRAM: st.program = (NvnProgram *)(uintptr_t)r->x[0]; break;
        case CMD_UI_MARK: ui_mark = r->x[0] != 0; ui_anchored = r->x[1]; break;
        case CMD_BIND_BLEND: { uint8_t *b = x; memcpy(st.blend[b[0] & 7], b, 8); break; }
        case CMD_BIND_CHANNEL_MASK: memcpy(&st.channel_mask, x, 4); break;
        case CMD_BIND_COLOR: memcpy(st.color_state, x, 4); break;
        case CMD_BIND_DEPTH_STENCIL: memcpy(st.ds, x, 8); break;
        case CMD_BIND_MULTISAMPLE: memcpy(st.ms, x, 0x18); break;
        case CMD_BIND_POLYGON: memcpy(st.poly, x, 4); break;
        case CMD_BIND_VERTEX_ATTRIB:
            st.nattrib = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            memcpy(st.attrib, x, st.nattrib * 4);
            break;
        case CMD_BIND_VERTEX_STREAM:
            st.nstream = (int)r->x[0] > 16 ? 16 : (int)r->x[0];
            memcpy(st.stream, x, st.nstream * 8);
            break;
        case CMD_BIND_VERTEX_BUFFERS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(&st.vbuf[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            if (g_debug_frame && getenv("CTOAD_DEBUG_CMDS"))
                LOG("[cmd] bind vertex buffers %llu+%llu: %llx\n", (unsigned long long)r->x[0], (unsigned long long)r->x[1],
                    (unsigned long long)*(const uint64_t *)x);
            break;
        case CMD_BIND_UNIFORM_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 18 && r->x[0] < 6; i++)
                memcpy(&st.ubuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_STORAGE_BUFFERS:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 16 && r->x[0] < 6; i++)
                memcpy(&st.sbuf[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_BIND_TEXTURES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 32 && r->x[0] < 6; i++)
                memcpy(&st.tex[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_BIND_IMAGES:
            for (uint64_t i = 0; i < r->x[2] && r->x[1] + i < 8 && r->x[0] < 6; i++)
                memcpy(&st.img[r->x[0]][r->x[1] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_TEXTURE_POOL: st.tpool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_SET_SAMPLER_POOL: st.spool = (NvnDescPool *)(uintptr_t)r->x[0]; break;
        case CMD_BARRIER: snapshots_settle("barrier"); break;
        case CMD_SET_RENDER_TARGETS: {
            snapshots_settle("render targets");
            const struct { uint64_t tex[8]; NvnTextureView views[8]; uint8_t has_view[8]; uint64_t depth;
                           NvnTextureView dview; uint8_t has_dview; } *rt = x;
            RtState prev = st.rt;  // the same targets again: keep the pass (a restart = full barrier + reload)
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = (int)r->x[0] > 8 ? 8 : (int)r->x[0];
            for (int i = 0; i < st.rt.ncolor; i++) {
                st.rt.color[i] = (NvnTexture *)(uintptr_t)rt->tex[i];
                st.rt.cview[i] = rt->views[i];
                st.rt.has_cview[i] = rt->has_view[i];
            }
            st.rt.depth = (NvnTexture *)(uintptr_t)rt->depth;
            st.rt.dview = rt->dview;
            st.rt.has_dview = rt->has_dview;
            static int always = -1;
            if (always < 0) always = getenv("CTOAD_VK_PASS_RESTART") != NULL;
            if (always || memcmp(&prev, &st.rt, sizeof prev)) st.rt_dirty = true;
            break;
        }
        case CMD_SET_VIEWPORTS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.viewport[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_SCISSORS:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.scissor[r->x[0] + i], (uint8_t *)x + i * 16, 16);
            break;
        case CMD_SET_DEPTH_RANGES:
            for (uint64_t i = 0; i < r->x[1] && r->x[0] + i < 16; i++) memcpy(st.depth_range[r->x[0] + i], (uint8_t *)x + i * 8, 8);
            break;
        case CMD_SET_BLEND_COLOR: memcpy(st.blend_color, x, 16); break;
        case CMD_SET_ALPHA_REF: st.alpha_ref = r->f[0]; break;
        case CMD_SET_STENCIL: {
            int face = (int)r->x[0];
            for (int f = 0; f < 2; f++) {
                if (!(face & (1 << f))) continue;
                if (r->x[6] == 0) st.stencil_ref[f] = (uint32_t)r->x[1];
                else if (r->x[6] == 1) st.stencil_mask[f] = (uint32_t)r->x[1];
                else st.stencil_vmask[f] = (uint32_t)r->x[1];
            }
            break;
        }
        case CMD_SET_POLYGON_OFFSET: memcpy(st.poly_offset, r->f, sizeof st.poly_offset); break;
        case CMD_SET_PRIMITIVE_RESTART: st.prim_restart = r->x[0] != 0; st.restart_index = (uint32_t)r->x[1]; break;
        case CMD_SET_DEPTH_CLAMP: {
            static int n;
            if (r->x[0] && n++ < 3) LOG("[vk] depth clamp on (the game's nvnCommandBufferSetDepthClamp)\n");
            st.depth_clamp = r->x[0] != 0;
            break;
        }
        case CMD_SET_COPY_STRIDES: st.copy_row_stride = r->x[0]; st.copy_image_stride = r->x[1]; break;
        case CMD_CLEAR_COLOR: { g_write_gen++;
            snap_reason = "clear-color"; snapshots_invalidate(NULL);
            int index = (int)r->x[0];
            if (getenv("CTOAD_LOG_CLEARS") && index < st.rt.ncolor && st.rt.color[index])
                LOG("[cclear] frame %llu idx %d %ux%u f%#x mask %#x\n", (unsigned long long)renderer_present_count(), index,
                    st.rt.color[index]->width, st.rt.color[index]->height, st.rt.color[index]->format, (uint32_t)r->x[2]);
            if (ct_on() && index < st.rt.ncolor && st.rt.color[index])
                LOG("[ct] clear-color %p mask %#x sc %d %d %d %d\n", (void *)st.rt.color[index], (uint32_t)r->x[2], st.scissor[0][0], st.scissor[0][1],
                    st.scissor[0][2], st.scissor[0][3]);
            if (index < st.rt.ncolor && st.rt.color[index]) alias_before_write(st.rt.color[index], 0, "clear");
            if (index < st.rt.ncolor && st.rt.color[index]) clear(index, (int)r->x[5], x, (uint32_t)r->x[2], false, 0, false, 0, 0);
            debug_tex_trace("clear");
            break;
        }
        case CMD_CLEAR_TEXTURE: { g_write_gen++;
            // ClearTexture(cmd, texture, view, region, color, mask): a render-target clear of the texture alone (renderer.m)
            const struct { uint64_t tex; NvnTextureView view; uint8_t has_view; int32_t region[6]; float color[4]; } *ct = x;
            NvnTexture *t = (NvnTexture *)(uintptr_t)ct->tex;
            if (!t) break;
            snap_reason = "clear-texture"; snapshots_invalidate(NULL);
            alias_before_write(t, 0, "clear");
            RtState saved = st.rt;
            int32_t sc[4];
            memcpy(sc, st.scissor[0], sizeof sc);
            vk_end_pass();
            memset(&st.rt, 0, sizeof st.rt);
            st.rt.ncolor = 1;
            st.rt.color[0] = t;
            if (ct->has_view) { st.rt.cview[0] = ct->view; st.rt.has_cview[0] = 1; }
            st.rt_dirty = true;
            const int32_t *rg = ct->region;
            if (rg[3] > 0 && rg[4] > 0) { st.scissor[0][0] = rg[0]; st.scissor[0][1] = rg[1]; st.scissor[0][2] = rg[3]; st.scissor[0][3] = rg[4]; }
            else { st.scissor[0][0] = st.scissor[0][1] = 0; st.scissor[0][2] = st.scissor[0][3] = 16384; }
            clear(0, (int)r->x[6], ct->color, (uint32_t)r->x[4] ? (uint32_t)r->x[4] : 0xF, false, 0, false, 0, 0);
            vk_end_pass();
            st.rt = saved;
            memcpy(st.scissor[0], sc, sizeof sc);
            st.rt_dirty = true;
            break;
        }
        case CMD_CLEAR_DEPTH_STENCIL: g_write_gen++;
            snap_reason = "clear-depth"; snapshots_invalidate(NULL);
            if (ct_on() && st.rt.depth)
                LOG("[ct] clear-depth %p d%d s%d sc %d %d %d %d\n", (void *)st.rt.depth, r->x[0] != 0, r->x[2] != 0, st.scissor[0][0],
                    st.scissor[0][1], st.scissor[0][2], st.scissor[0][3]);
            if (st.rt.depth && naliases) {  // (copy aliases: which aspects of the depth target this clear replaces whole)
                NvnTexture *d = st.rt.depth;
                bool whole = st.scissor[0][0] <= 0 && st.scissor[0][1] <= 0 && (int64_t)st.scissor[0][0] + st.scissor[0][2] >= (int64_t)d->width &&
                             (int64_t)st.scissor[0][1] + st.scissor[0][3] >= (int64_t)d->height &&
                             !(st.rt.has_dview && (((st.rt.dview.setmask & 1) && st.rt.dview.base_level) ||
                                                   ((st.rt.dview.setmask & 2) && st.rt.dview.min_layer)));
                for (int i = 0; i < st.rt.ncolor; i++)  // (the clear covers the smallest attachment only)
                    if (st.rt.color[i] && (st.rt.color[i]->width < d->width || st.rt.color[i]->height < d->height)) whole = false;
                VkImageAspectFlags full = 0;
                if (whole && r->x[0] != 0) full |= VK_IMAGE_ASPECT_DEPTH_BIT;
                if (whole && renderer_format_has_stencil(d->format) && (r->x[2] & 0xFF) == 0xFF) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (!renderer_format_has_stencil(d->format)) full |= VK_IMAGE_ASPECT_STENCIL_BIT;
                if (ct_on())
                    LOG("[ct] alias clear %p full %#x (whole %d, x0 %llu x1 %#llx x2 %#llx, dview %d/%#x, ncolor %d)\n", (void *)d, full, whole,
                        (unsigned long long)r->x[0], (unsigned long long)r->x[1], (unsigned long long)r->x[2], st.rt.has_dview,
                        st.rt.dview.setmask, st.rt.ncolor);
                alias_before_write(d, full, "clear");
            }
            if (st.rt.depth) {
                bool has_stencil = renderer_format_has_stencil(st.rt.depth->format);
                if (g_debug_frame)
                    LOG("[draw] clear depth %p f%#x to %g (depth %d, stencil %u mask %#x)\n", (void *)st.rt.depth, st.rt.depth->format,
                        r->f[0], r->x[0] != 0, (uint32_t)r->x[1], (uint32_t)r->x[2]);
                clear(-1, 0, NULL, 0, r->x[0] != 0, r->f[0], has_stencil && r->x[2] != 0, (uint32_t)r->x[1], (uint32_t)r->x[2]);
            }
            break;
        case CMD_DISPATCH: g_write_gen++;
            if (g_interp_replaying) break;  // (frame interpolation: the frame's compute results are there already)
            if (g_interp_log) for (int i = 0; i < 16; i++) if (st.sbuf[5][i].addr) interp_dispatch_output(st.sbuf[5][i].addr, st.sbuf[5][i].size);
            dispatch_compute((uint32_t)r->x[0], (uint32_t)r->x[1], (uint32_t)r->x[2]); debug_tex_trace("dispatch"); break;
        case CMD_DRAW_ARRAYS: draw(r, false); break;
        case CMD_DRAW_ELEMENTS: draw(r, true); break;
        case CMD_UPDATE_UNIFORM_BUFFER:
            if (g_interp_replaying) break;  // (a replay's draws read their logged / blended uniforms)
            memcpy((void *)(uintptr_t)(r->x[0] + r->x[2]), x, r->x[3]);
            guest_copy_flush();  // (cbuf copies shared within the submission are stale now)
            break;
        case CMD_FENCE_SYNC: {
            if (g_interp_replaying) break;  // (replays leave the game's fences, counters and memory alone)
            static int fence_flush = -1;
            if (fence_flush < 0) fence_flush = getenv("CTOAD_FENCE_FLUSH") ? 1 : 0;
            if (fence_flush) renderer_flush();
            extern void nvn_sync_set_seq(uint64_t guest, uint64_t seq);
            if (r->x[1]) nvn_sync_set_seq(r->x[1], renderer_fence_seq());
            break;
        }
        case CMD_REPORT_COUNTER: {
            if (g_interp_replaying) break;
            // The game times its GPU work with these (two per frame) and drops to 30 fps when that looks slow: the
            // host clock now, replaced by the GPU's time at this point once the submission is done (cq_resolve).
            uint64_t *out = (uint64_t *)(uintptr_t)r->x[1];
            uint32_t type = (uint32_t)r->x[0];
            static uint32_t seen;
            if (type < 32 && !(seen & (1u << type))) { seen |= 1u << type; LOG("[nvn] ReportCounter type %u\n", type); }
            int mode = vk_counter_mode();
            static uint64_t frame_seen = ~0ull, frame_ts;
            extern uint64_t vk_frame_counter(void);
            if (mode == 1 && vk_frame_counter() != frame_seen) { frame_seen = vk_frame_counter(); frame_ts = ns_to_gpu_ticks(plat_now_ns()); }
            if (!out) break;
            // Counter value. SAMPLES_PASSED (1) is Odyssey's occlusion culling (agl::cull::OcclusionQuery::getZPassCount:
            // a model shows if its query box passed any sample): 0 hid models with a query box - parts of the fog sea
            // and more came and went with the camera. No real query here: every box counts as seen (no culling).
            out[0] = type == 1 ? 0x10000 : 0;
            out[1] = mode == 1 ? frame_ts : mode == 3 ? SDL_GetTicksNS() : ns_to_gpu_ticks(plat_now_ns());  // (3 legacy: ns, the old bug)
            static uint64_t *prev_out;  // (frame pacing: the pair's start)
            if (mode == 2) {  // (a pair's end: its start's provisional value + the last GPU time, cq_pair_ticks)
                pthread_mutex_lock(&cq_lock);
                const CqRecent *st0 = cq_start_of(cq_tr_recent, out);
                if (st0 && cq_pair_ticks) out[1] = st0->v + cq_pair_ticks;
                cq_remember(cq_tr_recent, out, out[1]);
                pthread_mutex_unlock(&cq_lock);
            }
            if (mode == 0 || mode == 2) out[1] = pace_end_counter(prev_out, out, out[1]);
            prev_out = out;
            {   // (test) CTOAD_TEST_COUNTER_DELAY_MS=<ms>: stall the host after a frame's first counter - a slow CPU
                static double delay = -1;
                static uint64_t delayed_frame = ~0ull;
                if (delay < 0) delay = getenv("CTOAD_TEST_COUNTER_DELAY_MS") ? atof(getenv("CTOAD_TEST_COUNTER_DELAY_MS")) : 0;
                if (delay > 0 && vk_frame_counter() != delayed_frame) {
                    delayed_frame = vk_frame_counter();
                    SDL_DelayPrecise((Uint64)(delay * 1e6));
                }
            }
            if (mode == 2 && type == 0) {  // (type 0: timestamp)
                VkCommandBuffer cb = vk_cmd();  // (first: may begin the buffer, which resets the slot's queries)
                CounterQ *q = &cq[cur_sub];
                pthread_mutex_lock(&cq_lock);
                if (q->pool && q->n < CQ_MAX) {
                    vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, q->pool, q->n);
                    q->out[q->n++] = out;
                }
                pthread_mutex_unlock(&cq_lock);
            }
            break;
        }
        case CMD_COPY_TEXTURE_TO_TEXTURE: { g_write_gen++; const TexRefRec *t = x; copy_texture(&t[0], &t[1], r->x[6]); debug_tex_trace("copy"); break; }
        case CMD_DOWNSAMPLE: { g_write_gen++; const TexRefRec *t = x; copy_texture(&t[0], &t[1], 1); break; }
        case CMD_COPY_BUFFER_TO_TEXTURE: g_write_gen++;
            if (g_interp_replaying) break;  // (the frame's upload is in the game's image: what the replay reads)
            copy_buffer_to_texture(r->x[0], x); debug_tex_trace("upload copy"); break;
        case CMD_COPY_TEXTURE_TO_BUFFER: if (!g_interp_replaying) copy_texture_to_buffer(x, r->x[3]); break;
        case CMD_COPY_BUFFER_TO_BUFFER:
            if (g_interp_replaying) break;
            wait_why = "buffer -> buffer copy";
            renderer_flush();
            memmove((void *)(uintptr_t)r->x[1], (void *)(uintptr_t)r->x[0], r->x[2]);
            break;
        default: break;
        }
        p += r->size;
    }
}

// Before a submission runs, the programs it binds start building, side by side on the workers: a scene's first frames,
// whose draws wait for every new program (sync_shaders), wait for the slowest instead of the sum of them, and in play a
// new program's build starts before the draws of the frame get to it. Each program object once (NvnProgram.backend,
// cleared when the game sets its shaders again); the keys as a draw would most likely use them.
static void prefetch_programs(uint64_t handle, int depth) {
    uint64_t p = (uint64_t)(uintptr_t)cmd_list(handle);
    for (int guard = 0; p && guard < 10000000; guard++) {
        CmdRec *r = (CmdRec *)(uintptr_t)p;
        switch (r->op) {
        case CMD_END: return;
        case CMD_JUMP: p = r->x[0]; continue;
        case CMD_CALL: {
            const uint64_t *h = (const uint64_t *)(void *)r->extra;
            for (uint64_t i = 0; i < r->x[0] && depth < 8; i++) prefetch_programs(h[i], depth + 1);
            break;
        }
        case CMD_BIND_PROGRAM: {
            NvnProgram *np = (NvnProgram *)(uintptr_t)r->x[0];
            if (!np || np->backend || (np->stage_mask & 3) != 3) break;
            np->backend = (void *)(uintptr_t)1;
            ShaderKey vkey, fkey;
            base_keys(&vkey, &fkey);
            Prog *pr = program_for(np, &vkey, &fkey, PF_PREFETCH);
            if (pr && atomic_load(&pr->state) == 0) prog_urge(pr);
            break;
        }
        default: break;
        }
        p += r->size;
    }
}

// Frame interpolation (runtime/nvn/interp.c): a replay of the frame's lists with the logged (blended) uniforms, from the
// executor's state at the frame's first list (saved with the frame: the interpolation thread replays frame N while the
// game logs N + 1) - the game's own state is restored after it.
void renderer_interp_replay(void) {
    const uint64_t *h;
    uint32_t n = interp_handles(&h);
    size_t sn;
    const void *s0 = interp_frame_state(&sn);
    if (!s0 || sn != sizeof st) return;
    vk_render_lock();
    __typeof__(st) st_end = st;
    bool log = g_interp_log;
    memcpy(&st, s0, sizeof st);
    st.rt_dirty = true;
    g_interp_log = true;
    interp_replay_begin();
    extern __thread bool g_twin_redirect;  // (textures.c: the replay draws into twins of the game's images)
    extern void vk_twins_begin(uint32_t epoch);
    extern uint32_t g_interp_replay_epoch;
    static int twins = -1;  // CTOAD_INTERP_TWINS=0: into the game's images (before)
    if (twins < 0) twins = !getenv("CTOAD_INTERP_TWINS") || atoi(getenv("CTOAD_INTERP_TWINS")) != 0;
    vk_twins_begin(g_interp_replay_epoch);
    g_twin_redirect = twins;
    for (uint32_t i = 0; i < n; i++) exec_list(h[i], 0);
    vk_end_pass();
    g_twin_redirect = false;
    renderer_submit();
    interp_replay_end();
    g_interp_log = log;
    st = st_end;
    st.rt_dirty = true;
    vk_render_unlock();
}

void backend_execute(uint64_t handle) {
    extern void interp_wait_replay(void);
    interp_wait_replay();  // (device.c: the previous frame's replay first - its draws must not interleave with these)
    vk_render_lock();
    plat_sample_this_thread(SDL_GetTicks());  // (CTOAD_SAMPLE: profiling, stamped as the [vk] stats lines)
    if (interp_list_submitted(handle)) interp_frame_state_save(&st, sizeof st);
    PROF_T0();
    static int prefetch = -1;  // CTOAD_PREFETCH=0: off
    if (prefetch < 0) { const char *e = getenv("CTOAD_PREFETCH"); prefetch = !e || atoi(e) != 0; }
    // The walk over the whole list only finds programs it hasn't seen: none once a scene's programs were all bound
    // (it walked every command of every list each frame for nothing - 3% of a handheld PC's CPU samples). So only
    // while the game sets up programs, and 600 frames after its last.
    static uint64_t seen_setups, quiet_since;
    uint64_t setups = atomic_load(&prog_setups), frame = renderer_present_count();
    if (setups != seen_setups) seen_setups = setups, quiet_since = frame;
    (void)prefetch, (void)frame, (void)quiet_since;
    g_item_handle = handle, g_item_serial++, g_item_paint_done = 0, g_item_active = true;
    exec_list(handle, 0);
    g_item_active = false;
    if (dq_on) dq_publish();  // (the frame's last packets: nothing waits unpublished between frames)
    PROF_ADD(prof_exec);
    if (prof) cum_exec += SDL_GetTicksNS() - prof_t0_;
    static int sync_submit = -1;
    if (sync_submit < 0) sync_submit = getenv("CTOAD_SYNC_SUBMIT") ? 1 : 0;
    renderer_submit();
    vk_render_unlock();
    if (sync_submit) renderer_flush();  // (the wait outside the lock)
}
