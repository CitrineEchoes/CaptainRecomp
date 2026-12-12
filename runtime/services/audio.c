// audren:u (audio renderer) and audout:u.
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <time.h>
#include <stdatomic.h>

#include <SDL3/SDL.h>

#include "../hle.h"
#include "../platform.h"
#include "../settings.h"
#include "../ipc.h"

// ------------------------------------------------------------------ audren: a CPU mixer modelled on
// Ryujinx's AudioRenderer (VoiceState / DataSourceHelper / StateUpdater, copies in notes/ryujinx_audio).
// Voices decode PCM16 / ADPCM wave buffers, resample to 48 kHz, and mix into their destination mix's
// buffers; sub mixes route into their destination; the final mix feeds the device sink, which we
// downmix to stereo and push to an SDL audio stream. Effects: aux, delay, reverb; splitters are not implemented.
#define WB_COUNT 4
#define MIXBUF_MAX 24
#define HIST 4

typedef struct {
    uint64_t addr, size, ctx;
    uint32_t start, end, loop_start, loop_end;
    int32_t loop_count;
    uint8_t loop, eos, sent;  // sent = IsSendToAudioProcessor
} WaveBuf;

typedef struct {  // per channel resource, "VoiceUpdateState"
    uint8_t valid[WB_COUNT];
    uint32_t wb_index, consumed;
    uint64_t played;
    int32_t offset, loop_count;
    float fraction;
    int16_t hist[HIST];
    int16_t pred_scale, h0, h1;
    float bq[2][2];  // biquad filter state per voice filter
} ChanState;

typedef struct {
    float mix[MIXBUF_MAX], prev[MIXBUF_MAX];
    uint8_t used;
} ChanRes;

typedef struct {
    uint8_t in_use, is_new, play_state;  // play_state: 0 started, 1 stopped, 2 stopping, 3 paused
    uint8_t fmt, chans, drop;
    uint32_t rate, wb_count, flush;
    float pitch, volume, prev_volume;
    int32_t mix_id;
    uint32_t splitter_id;
    uint32_t chan_ids[6];
    uint64_t ds_addr;
    uint16_t behaviour;
    uint8_t bq_on[2], bq_reset[2];
    float bq[2][5];  // a0 a1 a2 b1 b2
    WaveBuf wb[WB_COUNT];
    uint64_t pad_lo, pad_hi;  // the wave it plays for the DualSense's speaker (render_frame; 0: none)
    uint8_t pad_checked;      // (its wave looked up: once, when it starts)
} Voice;

typedef struct {
    uint8_t used;
    float volume;
    uint32_t bufs;
    int32_t dest;
    uint32_t dest_splitter;
    float vol[MIXBUF_MAX * MIXBUF_MAX];
    float *buf;  // bufs * sample_count
    float *sbuf; // the same for the DualSense speaker's mix (render_frame)
} Mix;

typedef struct Effect Effect;

typedef struct {
    uint32_t sample_rate, sample_count, mix_buffers, submixes, voices, sinks, effects, perf_frames;
    uint32_t splitters, revision;
    uint64_t elapsed_frames;
    uint32_t event_r, event_w;
    KEvent *event;
    uint32_t state;  // 0 started, 1 stopped
    pthread_mutex_t lock;
    Voice *voice;
    ChanRes *chres;
    ChanState *chst;
    Mix *mix;
    uint32_t nmix;
    uint8_t sink_used, sink_inputs, sink_input[6];
    int nch;  // output channels: 2 or 6 (audio_channels)
    Effect *fx;
    SDL_AudioStream *stream;
    FILE *wav;
    uint32_t wav_bytes;
    pthread_t thread;
    volatile bool quit;  // reboot (audio_stop_threads)
    bool joined;         // (its thread was quit and joined: audio_stop_threads, then audio_reset frees)
    // The game's updates answered (RequestUpdate) and the frames it was signalled for (renderer_tick): the renderer
    // gives the game's audio thread its turn between two frames, as the DSP's fixed cadence does on the console
    _Atomic uint64_t updates;
    uint64_t signals;
} Renderer;

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

// 5.1 (#35): the channels the game is told its TV output has (IAudioDevice GetActiveChannelCount) and the renderer's
// output: 6 (FL FR FC LFE BL BR - the device sink's order and SDL's) with Audio output 5.1, or Auto on a device that
// has 6 or more channels; else 2 (the game's 5.1 mix, if any, folded down to stereo). Fixed at the first ask (the game
// reads it once). CTOAD_AUDIO_CHANNELS=2/6 overrides.
static int audio_channels(void) {
    static int n;
    if (n) return n;
    const char *e = getenv("CTOAD_AUDIO_CHANNELS");
    if (e && *e) n = atoi(e) == 6 ? 6 : 2;
    else if (g_settings.audio_output == AUDIO_OUT_SURROUND) n = 6;
    else if (g_settings.audio_output == AUDIO_OUT_STEREO) n = 2;
    else {
        SDL_AudioSpec dev;
        n = SDL_WasInit(SDL_INIT_AUDIO) && SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &dev, NULL) &&
            dev.channels >= 6 ? 6 : 2;
    }
    LOG("[audio] output: %d channels (%s)\n", n, n == 6 ? "5.1" : "stereo");
    return n;
}

// One sample of DSP ADPCM at absolute sample index s (frames of 8 bytes: header + 14 nibbles).
static int16_t adpcm_next(const uint8_t *data, uint64_t size, uint32_t s, const int16_t *coefs, ChanState *cs) {
    uint32_t frame = s / 14, n = s % 14;
    uint64_t hdr = (uint64_t)frame * 8;
    if (hdr + 1 + n / 2 >= size) return 0;
    uint8_t ps = data[hdr];
    int scale = ps & 15, ci = (ps >> 4) & 7;
    uint8_t b = data[hdr + 1 + n / 2];
    int nib = (n & 1) ? (int8_t)(b << 4) >> 4 : (int8_t)b >> 4;
    int pred = coefs[ci * 2] * cs->h0 + coefs[ci * 2 + 1] * cs->h1;
    int v = ((nib * (2048 << scale)) + pred + 1024) >> 11;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    cs->h1 = cs->h0;
    cs->h0 = (int16_t)v;
    return (int16_t)v;
}

static void mark_end(ChanState *cs, WaveBuf *wb, uint32_t *idx) {
    cs->valid[*idx] = 0;
    *idx = (*idx + 1) % WB_COUNT;
    cs->loop_count = 0;
    cs->consumed++;
    if (wb->eos) cs->played = 0;
}

// Decode up to `need` samples of channel `ch` into out; returns how many were produced.
static int decode_voice(Voice *v, int ch, ChanState *cs, int16_t *out, int need) {
    int y = 0;
    uint32_t idx = cs->wb_index;
    const int16_t *coefs = (const int16_t *)(uintptr_t)v->ds_addr;
    while (y < need) {
        if (!cs->valid[idx]) break;  // starving
        WaveBuf *wb = &v->wb[idx];
        if (cs->offset == 0 && v->fmt == 6 && wb->ctx) {
            const int16_t *c = (const int16_t *)(uintptr_t)wb->ctx;
            cs->pred_scale = c[0]; cs->h0 = c[1]; cs->h1 = c[2];
        }
        uint32_t start = wb->start, end = wb->end;
        if (cs->loop_count > 0 && wb->loop_start && wb->loop_end && wb->loop_start <= wb->loop_end) {
            start = wb->loop_start;
            end = wb->loop_end;
        }
        int total = (int)end - (int)start, n = 0;
        int avail = total - cs->offset;
        if (avail < 0) avail = 0;
        int want = need - y < avail ? need - y : avail;
        const uint8_t *data = (const uint8_t *)(uintptr_t)wb->addr;
        if (data && wb->size) {
            if (v->fmt == 2) {  // PCM16 interleaved
                const int16_t *pcm = (const int16_t *)data;
                uint64_t nsamp = wb->size / 2 / v->chans;
                for (; n < want; n++) {
                    uint64_t s = (uint64_t)start + cs->offset + n;
                    if (s >= nsamp) break;
                    out[y + n] = pcm[s * v->chans + ch];
                }
            } else if (v->fmt == 6 && coefs) {
                for (; n < want; n++) out[y + n] = adpcm_next(data, wb->size, start + cs->offset + n, coefs, cs);
            } else if (v->fmt == 3) {  // PCM float
                const float *pcm = (const float *)data;
                uint64_t nsamp = wb->size / 4 / v->chans;
                for (; n < want; n++) {
                    uint64_t s = (uint64_t)start + cs->offset + n;
                    if (s >= nsamp) break;
                    out[y + n] = (int16_t)clampf(pcm[s * v->chans + ch] * 32767.f, -32768.f, 32767.f);
                }
            }
        }
        y += n;
        cs->offset += n;
        cs->played += n;
        if (cs->offset >= total || n == 0) {
            cs->offset = 0;
            if (wb->loop) {
                cs->loop_count++;
                if (wb->loop_count >= 0 && (n == 0 || cs->loop_count > wb->loop_count)) mark_end(cs, wb, &idx);
                if (n == 0) break;
                if (v->behaviour & 1) cs->played = 0;  // PlayedSampleCountResetWhenLooping
            } else {
                mark_end(cs, wb, &idx);
            }
        }
    }
    cs->wb_index = idx;
    return y;
}

// UpdateParametersForCommandGeneration: returns whether the voice should be played this frame.
static int voice_prepare(Renderer *r, Voice *v) {
    int nch = v->chans > 6 ? 6 : v->chans;
    if (v->is_new) {
        for (int c = 0; c < nch; c++) memset(&r->chst[v->chan_ids[c] % r->voices], 0, sizeof(ChanState));
        // A new voice starts at its own mix volumes (the console: VoiceInfo::ResetResources -> the channel resource's
        // previous mix = its mix). Its first 5 ms ramped from whatever the last voice on that channel resource left -
        // a far NPC's footstep began at a near sound's volume: a tick at each one (#97). CTOAD_AUDIO_STALE_MIX=1: as before.
        static int stale = -1;
        if (stale < 0) stale = getenv("CTOAD_AUDIO_STALE_MIX") != NULL;
        for (int c = 0; c < nch; c++) {
            ChanRes *cr = &r->chres[v->chan_ids[c] % r->voices];
            if (getenv("CTOAD_AUDIO_CLICKS")) {
                float worst = 0, pm = 0, mm = 0;
                for (unsigned k = 0; k < sizeof cr->mix / sizeof cr->mix[0]; k++) {
                    if (fabsf(cr->prev[k] - cr->mix[k]) > worst) worst = fabsf(cr->prev[k] - cr->mix[k]);
                    if (fabsf(cr->prev[k]) > pm) pm = fabsf(cr->prev[k]);
                    if (fabsf(cr->mix[k]) > mm) mm = fabsf(cr->mix[k]);
                }
                if (worst > 0.05f) LOG("[clk] f%llu v%ld NEW stale mix: was %.3f now %.3f (diff %.3f) vol %.3f\n", (unsigned long long)r->elapsed_frames, (long)(v - r->voice), pm, mm, worst, v->volume);
            }
            if (!stale) memcpy(cr->prev, cr->mix, sizeof cr->prev);
        }
        v->prev_volume = v->volume;
        v->is_new = 0;
        v->pad_lo = v->pad_hi = 0, v->pad_checked = 0;
    }
    if (v->flush) {
        uint32_t wi = 0;
        for (uint32_t i = 0; i < v->flush; i++) {
            for (int c = 0; c < nch; c++) {
                ChanState *cs = &r->chst[v->chan_ids[c] % r->voices];
                if (i == 0) wi = cs->wb_index;
                cs->valid[(wi + i) % WB_COUNT] = 0;
                cs->wb_index = (cs->wb_index + 1) % WB_COUNT;
                cs->consumed++;
            }
            v->wb[(wi + i) % WB_COUNT].sent = 1;
        }
        v->flush = 0;
    }
    if (v->play_state == 0) {
        for (int i = 0; i < WB_COUNT; i++) {
            if (v->wb[i].sent) continue;
            for (int c = 0; c < nch; c++) r->chst[v->chan_ids[c] % r->voices].valid[i] = 1;
            v->wb[i].sent = 1;
        }
        ChanState *p = &r->chst[v->chan_ids[0] % r->voices];
        for (int i = 0; i < WB_COUNT; i++) if (p->valid[i]) return 1;
        return 0;
    }
    if (v->play_state == 2) {  // stopping: drop everything queued
        for (int i = 0; i < WB_COUNT; i++) {
            v->wb[i].sent = 1;
            for (int c = 0; c < nch; c++) {
                ChanState *cs = &r->chst[v->chan_ids[c] % r->voices];
                if (cs->valid[i]) { cs->wb_index = (cs->wb_index + 1) % WB_COUNT; cs->consumed++; }
                cs->valid[i] = 0;
            }
        }
        for (int c = 0; c < nch; c++) {
            ChanState *cs = &r->chst[v->chan_ids[c] % r->voices];
            cs->offset = 0; cs->played = 0; cs->fraction = 0; cs->loop_count = 0;
            memset(cs->hist, 0, sizeof cs->hist);
            cs->pred_scale = cs->h0 = cs->h1 = 0;
        }
        v->play_state = 1;
    }
    return 0;
}

static Mix *find_mix(Renderer *r, int32_t id) { return id >= 0 && (uint32_t)id < r->nmix && r->mix[id].used ? &r->mix[id] : NULL; }

// ------------------------------------------------------------------ reverb (port of Ryujinx ReverbState/Command)
typedef struct { float *buf; uint32_t sr, cur, last, count, max; } DelayLine;

static void dl_set(DelayLine *d, float ms) {
    uint32_t n = (uint32_t)roundf(d->sr * ms);
    d->count = n < d->max ? n : d->max;
    d->cur = 0;
    d->last = d->count ? d->count - 1 : 0;
}
static void dl_init(DelayLine *d, uint32_t sr, float ms_max) {
    d->sr = sr;
    d->max = (uint32_t)roundf(sr * ms_max);
    free(d->buf);
    d->buf = calloc(d->max + 1, sizeof(float));
    dl_set(d, ms_max);
}
static float dl_read(DelayLine *d) { return d->buf[d->cur]; }
static float dl_update(DelayLine *d, float v) {
    float o = d->buf[d->cur];
    d->buf[d->cur++] = v;
    if (d->cur >= d->last) d->cur = 0;
    return o;
}
static float dl_tap_unsafe(DelayLine *d, uint32_t idx, int off) {
    int t = (int)d->cur - ((int)idx + off);
    if (t < 0) t += (int)d->count;
    if (t < 0 || (uint32_t)t > d->max) return 0;
    return d->buf[t];
}
static float dl_tap(DelayLine *d, uint32_t idx) {
    if (idx >= d->count) idx = d->count ? d->count - 1 : 0;
    return dl_tap_unsafe(d, idx, -1);
}

typedef struct { DelayLine dl; float rate; } DecayDelay;
static float dd_update(DecayDelay *d, float v) {
    float p = v - d->rate * dl_read(&d->dl);
    return dl_update(&d->dl, p) + p * d->rate;
}

typedef struct {
    uint8_t input[6], output[6];
    uint16_t ch_max, ch;
    int32_t sample_rate, early_mode, early_gain, pre_delay, late_mode, late_gain, decay_time, hf_decay_ratio,
        coloration, reverb_gain, out_gain, dry_gain;
} ReverbParam;

typedef struct {
    int ready;
    uint8_t raw[0x44];  // last parameter bytes seen
    ReverbParam p;
    DelayLine fdn[4], pre, fc;
    DecayDelay decay[4];
    uint32_t early_time[10], pre_time;
    float early_gain[10], hf_direct[4], hf_prev[4], prev_fb[4];
} Reverb;

static const float rv_fdn_times[20] = {53.953247f, 79.192566f, 116.238770f, 130.615295f, 53.953247f, 79.192566f,
    116.238770f, 170.615295f, 5, 10, 5, 10, 47.03f, 71, 103, 170, 53.953247f, 79.192566f, 116.238770f, 170.615295f};
static const float rv_decay_times[20] = {7, 9, 13, 17, 7, 9, 13, 17, 1, 1, 1, 1, 7, 7, 13, 9, 7, 9, 13, 17};
static const float rv_early_times[50] = {0.0f, 3.5f, 2.8f, 3.9f, 2.7f, 13.4f, 7.9f, 8.4f, 9.9f, 12.0f,
    0.0f, 11.8f, 5.5f, 11.2f, 10.4f, 38.1f, 22.2f, 29.6f, 21.2f, 24.8f,
    0.0f, 41.5f, 20.5f, 41.3f, 0.0f, 29.5f, 33.8f, 45.2f, 46.8f, 0.0f,
    33.1f, 43.3f, 22.8f, 37.9f, 14.9f, 35.3f, 17.9f, 34.2f, 0.0f, 43.3f, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static const float rv_early_gain[50] = {0.70f, 0.68f, 0.70f, 0.68f, 0.70f, 0.68f, 0.70f, 0.68f, 0.68f, 0.68f,
    0.70f, 0.68f, 0.70f, 0.68f, 0.70f, 0.68f, 0.68f, 0.68f, 0.68f, 0.68f,
    0.50f, 0.70f, 0.70f, 0.68f, 0.50f, 0.68f, 0.68f, 0.70f, 0.68f, 0.00f,
    0.93f, 0.92f, 0.87f, 0.86f, 0.94f, 0.81f, 0.80f, 0.77f, 0.76f, 0.65f, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
static const float rv_pre_times[5] = {12.5f, 40.0f, 50.0f, 50.0f, 0.0f};

static float q14(int32_t v) { return v / 16384.0f; }
static uint32_t rv_rate(const ReverbParam *p) {
    uint32_t sr = (uint32_t)q14(p->sample_rate);  // samples per millisecond
    return sr && sr <= 192 ? sr : 48;
}

static void reverb_update(Reverb *rv) {
    ReverbParam *p = &rv->p;
    uint32_t sr = rv_rate(p);
    float pre_ms = q14(p->pre_delay), early_gain = q14(p->early_gain), coloration = q14(p->coloration);
    float decay_time = q14(p->decay_time);
    int em = p->early_mode >= 0 && p->early_mode < 5 ? p->early_mode : 4;
    int lm = p->late_mode >= 0 && p->late_mode < 5 ? p->late_mode : 0;
    for (int i = 0; i < 10; i++) {
        uint32_t t = (uint32_t)roundf(sr * (rv_early_times[i] + pre_ms));
        rv->early_time[i] = (t < rv->pre.max ? t : rv->pre.max) + 1;
        rv->early_gain[i] = rv_early_gain[i] * early_gain;
    }
    if (p->ch == 2) { rv->early_gain[4] *= 0.5f; rv->early_gain[5] *= 0.5f; }
    uint32_t pt = (uint32_t)roundf(sr * (rv_pre_times[em] + pre_ms));
    rv->pre_time = pt < rv->pre.max ? pt : rv->pre.max;
    float hf_ratio = q14(p->hf_decay_ratio), hf_cos = cosf(1280.0f / sr);
    for (int i = 0; i < 4; i++) {
        dl_set(&rv->fdn[i], rv_fdn_times[lm * 4 + i]);
        dl_set(&rv->decay[i].dl, rv_decay_times[lm * 4 + i]);
        float a = -3.0f * (rv->decay[i].dl.count + rv->fdn[i].count);
        float b = decay_time > 0 ? a / (decay_time * sr) : -1000.0f;
        float c, d;
        if (hf_ratio < 0.995f && hf_ratio > 0) {
            float e = powf(10.0f, (((1.0f / hf_ratio) - 1.0f) * 2) / 100 * (b / 10));
            float f = 1.0f - e, g = 2.0f - (e * 2 * hf_cos);
            float h = sqrtf(fmaxf(0, g * g - f * f * 4));
            c = f != 0 ? (g - h) / (f * 2) : 0;
            d = 1.0f - c;
        } else {
            c = 0;
            d = 1;
        }
        rv->hf_direct[i] = powf(10.0f, b / 1000) * d * 0.7071f;
        rv->hf_prev[i] = c;
        rv->prev_fb[i] = 0;
        rv->decay[i].rate = 0.6f * (1.0f - coloration);
    }
}

static void reverb_init(Reverb *rv) {
    uint32_t sr = rv_rate(&rv->p);
    for (int i = 0; i < 4; i++) {
        dl_init(&rv->fdn[i], sr, rv_fdn_times[16 + i]);
        dl_init(&rv->decay[i].dl, sr, rv_decay_times[16 + i]);
    }
    dl_init(&rv->pre, sr, 150.0f);  // long pre-delay needs REV3+... 350 ms
    dl_init(&rv->fc, sr, 5.0f);
    reverb_update(rv);
    rv->ready = 1;
}

static void reverb_process(Reverb *rv, float *const *in, float *const *out, uint32_t n) {
    static const int8_t oe1[10] = {0}, te[10] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    static const int8_t o1[4] = {0}, tf1[4] = {0, 1, 2, 3};
    static const int8_t oe2[10] = {0, 0, 1, 1, 0, 1, 0, 0, 1, 1}, o2[4] = {0, 0, 1, 1}, tf2[4] = {2, 0, 3, 1};
    static const int8_t oe4[10] = {0, 0, 1, 1, 0, 1, 2, 2, 3, 3}, o4[4] = {0, 1, 2, 3}, tf4[4] = {0, 1, 2, 3};
    static const int8_t oe6[20] = {0, 5, 0, 5, 1, 5, 1, 5, 4, 5, 4, 5, 2, 5, 2, 5, 3, 5, 3, 5};
    static const int8_t te6[20] = {0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9};
    static const int8_t o6[6] = {0, 1, 2, 3, 4, 5}, tf6[6] = {0, 1, 2, 3, -1, 3};
    int ch = rv->p.ch;
    const int8_t *oe, *tel, *o, *tf;
    int ne, nf;
    switch (ch) {
    case 1: oe = oe1; tel = te; o = o1; tf = tf1; ne = 10; nf = 4; break;
    case 2: oe = oe2; tel = te; o = o2; tf = tf2; ne = 10; nf = 4; break;
    case 4: oe = oe4; tel = te; o = o4; tf = tf4; ne = 10; nf = 4; break;
    case 6: oe = oe6; tel = te6; o = o6; tf = tf6; ne = 20; nf = 6; break;
    default: return;
    }
    float reverb_gain = q14(rv->p.reverb_gain), late_gain = q14(rv->p.late_gain);
    float out_gain = q14(rv->p.out_gain), dry_gain = q14(rv->p.dry_gain);
    for (uint32_t s = 0; s < n; s++) {
        float ov[6] = {0}, fb[4], fo[4], cin[6];
        for (int i = 0; i < ne; i++) ov[oe[i]] += dl_tap_unsafe(&rv->pre, rv->early_time[tel[i]], 0) * rv->early_gain[tel[i]];
        if (ch == 6) ov[5] *= 0.2f;
        float pre = 0;
        for (int c = 0; c < ch; c++) { cin[c] = in[c][s] * 64; pre += cin[c] * reverb_gain; }
        dl_update(&rv->pre, pre);
        float late = dl_tap(&rv->pre, rv->pre_time) * late_gain;
        for (int i = 0; i < 4; i++) {
            fo[i] = dl_read(&rv->fdn[i]) * rv->hf_direct[i] + rv->prev_fb[i] * rv->hf_prev[i];
            rv->prev_fb[i] = fo[i];
        }
        fb[0] = fo[2] + fo[1];
        fb[1] = -fo[0] - fo[3];
        fb[2] = fo[0] - fo[3];
        fb[3] = fo[1] - fo[2];
        for (int i = 0; i < 4; i++) {
            fo[i] = dd_update(&rv->decay[i], fb[i] + late);
            dl_update(&rv->fdn[i], fo[i]);
        }
        for (int i = 0; i < nf; i++) if (tf[i] >= 0) ov[o[i]] += fo[tf[i]];
        if (ch == 6) ov[4] += dl_update(&rv->fc, (fo[2] - fo[3]) * 0.5f);
        for (int c = 0; c < ch; c++) out[c][s] = (ov[c] * out_gain + cin[c] * dry_gain) / 64;
    }
}

struct Effect {
    uint8_t type, enabled;
    int32_t mix_id;
    uint32_t order;
    Reverb rv;
    // Aux (type 2): the mix's channels go to the game (send ring buffer) and come back processed (return ring
    // buffer); Odyssey's sound library runs its own reverb / delay on them. AuxiliaryBufferParameter: input[24],
    // output[24], channels @0x30, ring size in samples @0x38, send info @0x40, return info @0x50. Each buffer: CPU
    // info (0x40), DSP info (read offset, write offset, ...: 0x40), then the int32 samples.
    uint8_t aux_in[24], aux_out[24];
    uint32_t aux_ch, aux_count;
    uint64_t aux_send, aux_ret;
    // Delay (type 3, Ryujinx DelayCommand / DelayState). DelayParameter: input[6], output[6], channels max / used
    // @0xC/0xE, delay time max / delay time in ms @0x10/0x14, sample rate @0x18, then in, feedback, out, dry gain,
    // channel spread, low pass amount @0x1C..0x30 (all Q14), status @0x34. The delay lines live on the host.
    uint8_t dl_raw[0x34], dl_in[6], dl_out[6];
    int dl_ch;
    bool dl_ready;
    DelayLine dl[6];
    float dl_z[6];  // the low pass filters' last outputs
    float dl_in_gain, dl_fb, dl_fb_raw, dl_base, dl_cross, dl_out_gain, dl_dry, dl_lp_fb, dl_lp_base;
};

// The delay's gains from its parameters (DelayState.UpdateParameter).
static void delay_gains(Effect *fx) {
    uint32_t q[6];  // in, feedback, out, dry, channel spread, low pass (Q14)
    memcpy(q, fx->dl_raw + 0x1C, sizeof q);
    float spread = q[4] / 16384.0f;
    fx->dl_in_gain = q[0] / 16384.0f;
    fx->dl_fb_raw = q[1] / 16384.0f;
    fx->dl_fb = fx->dl_fb_raw * 0.98f;
    fx->dl_out_gain = q[2] / 16384.0f;
    fx->dl_dry = q[3] / 16384.0f;
    fx->dl_base = (1.0f - spread) * fx->dl_fb;
    fx->dl_cross = (fx->dl_ch == 4 || fx->dl_ch == 6 ? spread * 0.5f : spread) * fx->dl_fb;
    fx->dl_lp_fb = 0.95f * (q[5] / 16384.0f);
    fx->dl_lp_base = 1.0f - fx->dl_lp_fb;
}

static void delay_update(Effect *fx, const uint8_t *e) {
    const uint8_t *d = e + 0x20;
    uint16_t ch_max, ch;
    memcpy(&ch_max, d + 0xC, 2);
    memcpy(&ch, d + 0xE, 2);
    bool valid = (ch_max == 1 || ch_max == 2 || ch_max == 4 || ch_max == 6) && (ch == 1 || ch == 2 || ch == 4 || ch == 6) &&
                 ch <= ch_max;
    if (!valid) { fx->dl_ready = false; return; }
    bool changed = memcmp(fx->dl_raw, d, sizeof fx->dl_raw) != 0;  // (the status byte after it: not a parameter)
    memcpy(fx->dl_raw, d, sizeof fx->dl_raw);
    memcpy(fx->dl_in, d, 6);
    memcpy(fx->dl_out, d + 6, 6);
    if (e[1] || !fx->dl_ready || ch != fx->dl_ch) {  // new: delay lines as long as the maximum, then the delay
        uint32_t tmax, t, rate;
        memcpy(&tmax, d + 0x10, 4);
        memcpy(&t, d + 0x14, 4);
        memcpy(&rate, d + 0x18, 4);
        uint32_t sr = (rate >> 14) / 1000;  // (samples per ms)
        if (!sr || sr > 192 || tmax > 10000) { fx->dl_ready = false; return; }
        fx->dl_ch = ch;
        for (int c = 0; c < ch; c++) {
            dl_init(&fx->dl[c], sr, (float)tmax);
            dl_set(&fx->dl[c], (float)t);
            fx->dl_z[c] = 0;
        }
        delay_gains(fx);
        fx->dl_ready = true;
        if (getenv("CTOAD_AUDIO_LOG"))
            LOG("[audren] delay init: ch %u, %u of max %u ms at %u kHz, gains in %.3f feedback %.3f out %.3f dry %.3f, spread "
                "%.3f, low pass %.3f\n", ch, t, tmax, sr, fx->dl_in_gain, fx->dl_fb_raw, fx->dl_out_gain, fx->dl_dry,
                1.0f - fx->dl_base / (fx->dl_fb ? fx->dl_fb : 1), fx->dl_lp_fb / 0.95f);
    } else if (changed) {
        delay_gains(fx);
    }
}

// Effect slot update from EffectInParameterVersion1 (0xC0 bytes: type, is_new, enabled, mix, buffers, order, data).
static void effect_update(Effect *fx, const uint8_t *e) {
    if (fx->type != e[0]) memset(&fx->rv.p, 0, sizeof fx->rv.p), fx->rv.ready = 0, fx->dl_ready = false;
    fx->type = e[0];
    fx->enabled = e[2];
    memcpy(&fx->mix_id, e + 4, 4);
    memcpy(&fx->order, e + 0x18, 4);
    if (fx->type == 3) { delay_update(fx, e); return; }
    if (fx->type == 2) {
        const uint8_t *d = e + 0x20;
        memcpy(fx->aux_in, d, 24);
        memcpy(fx->aux_out, d + 0x18, 24);
        memcpy(&fx->aux_ch, d + 0x30, 4);
        memcpy(&fx->aux_count, d + 0x38, 4);
        memcpy(&fx->aux_send, d + 0x40, 8);
        memcpy(&fx->aux_ret, d + 0x50, 8);
        if (fx->aux_ch > 24) fx->aux_ch = 0;
        return;
    }
    if (fx->type != 4) return;
    const uint8_t *d = e + 0x20;
    uint16_t ch_max, ch;
    memcpy(&ch_max, d + 12, 2);
    memcpy(&ch, d + 14, 2);
    if (ch_max != 1 && ch_max != 2 && ch_max != 4 && ch_max != 6) return;
    if (ch != 1 && ch != 2 && ch != 4 && ch != 6) return;
    if (e[1] || !fx->rv.ready) {
        memcpy(fx->rv.raw, d, sizeof fx->rv.raw);
        memcpy(&fx->rv.p, d, sizeof fx->rv.p);
        if (getenv("CTOAD_AUDIO_LOG"))
            LOG("[audren] reverb init: ch %u rate %d early %d/%d pre %d late %d/%d decay %d hf %d col %d gains %d/%d/%d\n",
                ch, fx->rv.p.sample_rate, fx->rv.p.early_mode, fx->rv.p.early_gain, fx->rv.p.pre_delay,
                fx->rv.p.late_mode, fx->rv.p.late_gain, fx->rv.p.decay_time, fx->rv.p.hf_decay_ratio,
                fx->rv.p.coloration, fx->rv.p.reverb_gain, fx->rv.p.out_gain, fx->rv.p.dry_gain);
        reverb_init(&fx->rv);
    } else if (memcmp(fx->rv.raw, d, 0x40)) {  // parameters changed (status byte at 0x40 ignored)
        memcpy(fx->rv.raw, d, sizeof fx->rv.raw);
        memcpy(&fx->rv.p, d, sizeof fx->rv.p);
        reverb_update(&fx->rv);
    }
}

static bool aux_range_ok(uint64_t a, uint64_t size) { return a >= GUEST_LO && size <= GUEST_HI - a; }
static double aux_si, aux_so;  // (CTOAD_AUDIO_LOG: levels sent / returned)

// An aux effect as the DSP runs it (Ryujinx AuxiliaryBufferCommand): per channel the frame's samples (int32, the
// mix buffers' 16-bit scale) go to the send ring at its DSP write offset + channel * N, and the processed ones come
// back from the return ring at its DSP read offset + channel * N; then both offsets move on by channels * N.
// CTOAD_NO_AUX=1: passed through instead (as before).
static void aux_process(Effect *fx, Mix *m, uint32_t N) {
    uint32_t cnt = fx->aux_count, ch = fx->aux_ch;
    uint64_t bytes = 0x80 + (uint64_t)cnt * 4;
    static int off = -1;
    if (off < 0) off = getenv("CTOAD_NO_AUX") != NULL;
    bool ok = !off && fx->enabled && cnt && ch && aux_range_ok(fx->aux_send, bytes) && aux_range_ok(fx->aux_ret, bytes);
    uint32_t *sinfo = ok ? (uint32_t *)(uintptr_t)(fx->aux_send + 0x40) : NULL, *rinfo = ok ? (uint32_t *)(uintptr_t)(fx->aux_ret + 0x40) : NULL;
    int32_t *sdata = ok ? (int32_t *)(uintptr_t)(fx->aux_send + 0x80) : NULL, *rdata = ok ? (int32_t *)(uintptr_t)(fx->aux_ret + 0x80) : NULL;
    uint32_t w0 = ok ? sinfo[1] % cnt : 0, r0 = ok ? rinfo[0] % cnt : 0;
    // The game's audio thread processes what it reads from the send ring and writes the result to the return ring
    // (its CPU write offset @ return + 4). When that thread runs late - a hitch while shaders compile, a slower PC -
    // this frame's return isn't there yet, and reading it anyway plays samples from one ring lap ago: the knocking
    // and crackling of #15 (gone with CTOAD_NO_AUX=1). Then the frame passes the dry signal through and the read
    // offset waits, so the return stays in step once the game catches up (as the DSP side's protocol allows: the
    // game's writes stop at the DSP read offset).
    static uint64_t late, frames;
    bool waiting = false;
    if (ok) {
        uint32_t cpu_w = ((const uint32_t *)(uintptr_t)fx->aux_ret)[1] % cnt;
        uint32_t avail = (cpu_w + cnt - r0) % cnt, need = (uint32_t)((uint64_t)ch * N % cnt);
        frames++;
        if (need && avail < need) { waiting = true; late++; }
        static int log = -1;
        if (log < 0) log = getenv("CTOAD_AUDIO_LOG") != NULL;
        if (log && waiting && (late <= 8 || late % 100 == 0))
            LOG("[audren] aux: return not written yet (%u of %u samples), dry for this frame (%llu of %llu frames)\n",
                avail, need, (unsigned long long)late, (unsigned long long)frames);
    }
    for (uint32_t c = 0; c < ch && c < 24; c++) {
        if (fx->aux_in[c] >= m->bufs || fx->aux_out[c] >= m->bufs) continue;
        float *in = m->buf + (fx->aux_in[c] % MIXBUF_MAX) * N, *out = m->buf + (fx->aux_out[c] % MIXBUF_MAX) * N;
        if (!ok) {
            if (in != out) memcpy(out, in, N * sizeof(float));
            continue;
        }
        uint32_t w = (w0 + c * N) % cnt, rd = (r0 + c * N) % cnt;
        for (uint32_t s = 0; s < N; s++) {
            aux_si += (double)in[s] * in[s];
            sdata[w] = (int32_t)in[s];
            if (++w == cnt) w = 0;
        }
        if (waiting) {  // (the game hasn't written this frame's return: the dry signal, not the last lap's)
            if (in != out) memcpy(out, in, N * sizeof(float));
            continue;
        }
        for (uint32_t s = 0; s < N; s++) {
            out[s] = (float)rdata[rd];
            aux_so += (double)out[s] * out[s];
            if (++rd == cnt) rd = 0;
        }
    }
    if (ok) {
        sinfo[1] = (uint32_t)((w0 + (uint64_t)ch * N) % cnt);
        if (!waiting) rinfo[0] = (uint32_t)((r0 + (uint64_t)ch * N) % cnt);
        static int log = -1;
        static uint32_t n;
        if (log < 0) log = getenv("CTOAD_AUDIO_LOG") != NULL;
        if (log && ++n % 50 == 0) {  // (levels sent and returned over 50 frames, both sides' offsets: CPU @0, DSP @0x40)
            const uint32_t *scpu = (const uint32_t *)(uintptr_t)fx->aux_send, *rcpu = (const uint32_t *)(uintptr_t)fx->aux_ret;
            LOG("[audren] aux: ch %u ring %u, sent rms %.1f returned rms %.1f; send cpu r/w %u/%u dsp r/w %u/%u; return cpu "
                "r/w %u/%u dsp r/w %u/%u\n", ch, cnt, sqrt(aux_si / (50.0 * ch * N)), sqrt(aux_so / (50.0 * ch * N)), scpu[0],
                scpu[1], sinfo[0], sinfo[1], rcpu[0], rcpu[1], rinfo[0], rinfo[1]);
            aux_si = aux_so = 0;
        }
    }
}

// A delay as Ryujinx' DelayCommand runs it: each channel's delay line is fed with the input (in gain) plus the
// delayed signal through a feedback matrix (base gain on the channel itself, cross gain to its neighbours; mono:
// feedback only), through a one-pole low pass; out = input * dry + delayed * out gain. (Ryujinx scales by 64 and
// back: linear, left out.) Disabled or CTOAD_NO_DELAY=1: input to output.
static void delay_process(Effect *fx, Mix *m, uint32_t N) {
    int ch = fx->dl_ch;
    float *in[6], *out[6];
    for (int c = 0; c < ch; c++) {
        if (fx->dl_in[c] >= m->bufs || fx->dl_out[c] >= m->bufs) return;
        in[c] = m->buf + (fx->dl_in[c] % MIXBUF_MAX) * N;
        out[c] = m->buf + (fx->dl_out[c] % MIXBUF_MAX) * N;
    }
    static int off = -1;
    if (off < 0) off = getenv("CTOAD_NO_DELAY") != NULL;
    if (!fx->enabled || off) {
        for (int c = 0; c < ch; c++) if (in[c] != out[c]) memcpy(out[c], in[c], N * sizeof(float));
        return;
    }
    float b = fx->dl_base, x = fx->dl_cross, f[6][6] = {{0}};
    if (ch == 2) {
        f[0][0] = f[1][1] = b, f[0][1] = f[1][0] = x;
    } else if (ch == 4) {  // (front left, front right, rear left, rear right: each channel with its two neighbours)
        static const int8_t q[4][4] = {{0, 1, 1, -1}, {1, 0, -1, 1}, {1, -1, 0, 1}, {-1, 1, 1, 0}};
        for (int i = 0; i < 4; i++) for (int k = 0; k < 4; k++) f[i][k] = q[i][k] == 0 ? b : q[i][k] > 0 ? x : 0;
    } else if (ch == 6) {  // (a ring 0-2-3-1-4-0, channel 5 only with itself)
        static const int8_t q[6][6] = {{0, -1, 1, -1, 1, -1}, {-1, 0, -1, 1, 1, -1}, {1, -1, 0, 1, -1, -1},
                                       {-1, 1, 1, 0, -1, -1}, {1, 1, -1, -1, 0, -1}, {-1, -1, -1, -1, -1, 0}};
        for (int i = 0; i < 6; i++) for (int k = 0; k < 6; k++) f[i][k] = q[i][k] == 0 ? b : q[i][k] > 0 ? x : 0;
    }
    for (uint32_t s = 0; s < N; s++) {
        float cin[6], dv[6];
        for (int c = 0; c < ch; c++) cin[c] = in[c][s], dv[c] = dl_read(&fx->dl[c]);
        if (ch == 1) {
            float lp = (cin[0] * fx->dl_in_gain + dv[0] * fx->dl_fb_raw) * fx->dl_lp_base + fx->dl_z[0] * fx->dl_lp_fb;
            fx->dl_z[0] = lp;
            dl_update(&fx->dl[0], lp);
        } else {
            for (int c = 0; c < ch; c++) {
                float t = cin[c] * fx->dl_in_gain;
                for (int k = 0; k < ch; k++) t += f[c][k] * dv[k];
                float lp = fx->dl_lp_fb * fx->dl_z[c] + t * fx->dl_lp_base;
                fx->dl_z[c] = lp;
                dl_update(&fx->dl[c], lp);
            }
        }
        for (int c = 0; c < ch; c++) out[c][s] = cin[c] * fx->dl_dry + dv[c] * fx->dl_out_gain;
    }
}

static void apply_effects(Renderer *r, int32_t mix_id, Mix *m) {
    uint32_t N = r->sample_count;
    for (uint32_t order = 0; order < r->effects; order++) {
        for (uint32_t i = 0; i < r->effects; i++) {
            Effect *fx = &r->fx[i];
            if (fx->type == 2 && fx->mix_id == mix_id && fx->order == order) { aux_process(fx, m, N); continue; }
            if (fx->type == 3 && fx->mix_id == mix_id && fx->order == order) {
                if (fx->dl_ready) delay_process(fx, m, N);
                continue;
            }
            if (fx->type != 4 || fx->mix_id != mix_id || fx->order != order || !fx->rv.ready) continue;
            int ch = fx->rv.p.ch;
            float *in[6], *out[6];
            int ok = 1;
            for (int c = 0; c < ch; c++) {
                if (fx->rv.p.input[c] >= m->bufs || fx->rv.p.output[c] >= m->bufs) ok = 0;
                in[c] = m->buf + (fx->rv.p.input[c] % MIXBUF_MAX) * N;
                out[c] = m->buf + (fx->rv.p.output[c] % MIXBUF_MAX) * N;
            }
            if (!ok) continue;
            static int no_reverb = -1;
            if (no_reverb < 0) no_reverb = getenv("CTOAD_NO_REVERB") ? 1 : 0;
            static int toggle = -1;
            if (toggle < 0) toggle = getenv("CTOAD_REVERB_TOGGLE") ? atoi(getenv("CTOAD_REVERB_TOGGLE")) : 0;
            int off = no_reverb || !g_settings.reverb || (toggle && (r->elapsed_frames / toggle) % 2);
            if (fx->enabled && !off) reverb_process(&fx->rv, in, out, N);
            else
                for (int c = 0; c < ch; c++) if (in[c] != out[c]) memcpy(out[c], in[c], N * sizeof(float));
        }
    }
}

// The speaker's mix (sbuf) through the mixes' effects: the game's own effects on an aux bus run as copies
// (ct_sounds.c); the renderer's own reverb and delay (not used by Captain Toad) pass it dry.
int ct_speaker_fx(float *const *in, float *const *out, int ch, uint32_t n);
static void speaker_effects(Renderer *r, int32_t mix_id, Mix *m) {
    uint32_t N = r->sample_count;
    for (uint32_t order = 0; order < r->effects; order++)
        for (uint32_t i = 0; i < r->effects; i++) {
            Effect *fx = &r->fx[i];
            if (fx->mix_id != mix_id || fx->order != order || fx->type != 2 || !fx->enabled) continue;
            float *in[24], *out[24];
            uint32_t ch = fx->aux_ch < 24 ? fx->aux_ch : 24;
            int ok = ch > 0;
            for (uint32_t c = 0; c < ch; c++) {
                if (fx->aux_in[c] >= m->bufs || fx->aux_out[c] >= m->bufs) ok = 0;
                in[c] = m->sbuf + (fx->aux_in[c] % MIXBUF_MAX) * N, out[c] = m->sbuf + (fx->aux_out[c] % MIXBUF_MAX) * N;
            }
            if (ok && ct_speaker_fx(in, out, (int)ch, N)) continue;
            for (uint32_t c = 0; c < ch; c++)
                if (in[c] != out[c]) memcpy(out[c], in[c], N * sizeof(float));
        }
}

static int hf_log = -1;
static double hf[1024];

// The DualSense's speaker (owner 2026-12-11): the voices of the sounds the owner chose (hle/ct_sounds.c finds their
// waves when they start) are mixed to mono - each channel at the voice's volume and its loudest send - and pushed to
// the controller (hle/renhdrum.c) instead of the game's mixes. A voice is looked up once, when it starts (its first
// frame with a wave buffer: a voice already playing the same shared wave doesn't take a chosen note's), and keeps its
// wave's range while it reads from it.
bool ct_speaker_wave(uint64_t addr, uint64_t *lo, uint64_t *hi);
bool renhdrum_speaker_wanted(void);
bool ct_speaker_test(void);
bool renhdrum_speaker_push(uint32_t voice, const float *pcm, size_t frames, int rate);
enum { SPEAKER_VOICE = 0x7fff };  // (the speaker's mix, to the library as one voice)
#define SPEAKER_GAIN 2.0f  // (the game's own level: peaks ~0.4 in the menus - the owner found it quiet)
static bool voice_to_speaker(Renderer *r, Voice *v) {
    ChanState *cs = &r->chst[v->chan_ids[0] % r->voices];
    uint64_t a = v->wb[cs->wb_index % WB_COUNT].addr;
    if (a && a >= v->pad_lo && a < v->pad_hi) return true;
    if (!a || v->pad_checked) { v->pad_lo = v->pad_hi = 0; return false; }
    v->pad_checked = 1;
    if (ct_speaker_wave(a, &v->pad_lo, &v->pad_hi)) {
        if (ct_speaker_test()) LOG("[speaker] voice %ld: wave %llx (%llu bytes)\n", (long)(v - r->voice),
                                   (unsigned long long)v->pad_lo, (unsigned long long)(v->pad_hi - v->pad_lo));
        return true;
    }
    v->pad_lo = v->pad_hi = 0;
    return false;
}

static void render_frame(Renderer *r, float *stereo, int nch) {
    if (hf_log < 0) hf_log = getenv("CTOAD_AUDIO_HF") ? 1 : 0;
    uint32_t N = r->sample_count;
    for (uint32_t m = 0; m < r->nmix; m++)
        if (r->mix[m].buf) memset(r->mix[m].buf, 0, sizeof(float) * MIXBUF_MAX * N);
    int16_t tmp[HIST + 4096];
    float smp[4096];
    static int clk = -1;
    static uint64_t clk_frame[1024];
    static float clk_last[1024];
    static uint8_t clk_seen[1024];
    if (clk < 0) clk = getenv("CTOAD_AUDIO_CLICKS") != NULL;
    // The DualSense's speaker: the chosen sounds' voices (voice_to_speaker) leave the PC's mix for a mix of their own
    // (each mix's sbuf), through the same mixes, volumes and effects - the game's balance and reverb, owner
    // 2026-12-11: sent as each voice alone they sounded dry, missing effects -, its final mix in mono to the speaker.
    // Kept running 3 s after the last of them, for the reverb's tail.
    bool speaker = renhdrum_speaker_wanted() || ct_speaker_test();
    static uint32_t spk_tail;  // (frames left of the speaker's mix)
    bool spk_mix = speaker && spk_tail > 0;
    for (uint32_t m = 0; speaker && m < r->nmix; m++)
        if (r->mix[m].sbuf) memset(r->mix[m].sbuf, 0, sizeof(float) * MIXBUF_MAX * N);
    for (uint32_t vi = 0; vi < r->voices; vi++) {
        Voice *v = &r->voice[vi];
        if (!v->in_use) continue;
        int play = voice_prepare(r, v);
        if (!play || v->wb_count == 0 || v->drop) continue;
        Mix *dst = find_mix(r, v->mix_id);
        bool to_pad = speaker && voice_to_speaker(r, v);
        if (to_pad) spk_mix = true, spk_tail = r->sample_rate * 3 / (N ? N : 1);
        float ratio = (float)v->rate / r->sample_rate * v->pitch;
        if (!(ratio > 0) || ratio > 8) ratio = 1;
        int nch = v->chans > 6 ? 6 : v->chans;
        for (int c = 0; c < nch; c++) {
            uint32_t rid = v->chan_ids[c] % r->voices;
            ChanState *cs = &r->chst[rid];
            ChanRes *cr = &r->chres[rid];
            int need = (int)(cs->fraction + ratio * N);
            if (need > 4096) need = 4096;
            memcpy(tmp, cs->hist, sizeof cs->hist);
            uint32_t clk_cons = cs->consumed;
            int got = decode_voice(v, c, cs, tmp + HIST, need);
            if (got < need) memset(tmp + HIST + got, 0, (need - got) * 2);
            float pos = cs->fraction;
            for (uint32_t i = 0; i < N; i++, pos += ratio) {
                int k = (int)pos;
                float f = pos - k;
                if (k + 3 > need + HIST - 1) k = need + HIST - 4;
                float y0 = tmp[k], y1 = tmp[k + 1], y2 = tmp[k + 2], y3 = tmp[k + 3];
                if (ratio == 1.0f && f == 0) { smp[i] = y1; continue; }
                // 4-point Hermite between y1 and y2
                float c1 = 0.5f * (y2 - y0), c2 = y0 - 2.5f * y1 + 2 * y2 - 0.5f * y3;
                float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
                smp[i] = ((c3 * f + c2) * f + c1) * f + y1;
            }
            for (int fi = 0; fi < 2; fi++) {
                if (!v->bq_on[fi]) continue;
                float *st = cs->bq[fi], *k = v->bq[fi];
                if (v->bq_reset[fi]) st[0] = st[1] = 0;
                for (uint32_t i = 0; i < N; i++) {
                    float in = smp[i], o = in * k[0] + st[0];
                    st[0] = in * k[1] + o * k[3] + st[1];
                    st[1] = in * k[2] + o * k[4];
                    smp[i] = o;
                }
            }
            cs->fraction = cs->fraction + ratio * N - need;
            if (cs->fraction < 0 || cs->fraction >= 1) cs->fraction = 0;
            memcpy(cs->hist, tmp + need, sizeof cs->hist);
            if (hf_log) {
                // Goertzel power around 19.6 kHz (scaled by volume)
                double w = 2 * M_PI * 19582.0 / r->sample_rate, cw = 2 * cos(w), q1 = 0, q2 = 0;
                for (uint32_t i = 0; i < N; i++) { double q0 = cw * q1 - q2 + smp[i]; q2 = q1; q1 = q0; }
                double e = (q1 * q1 + q2 * q2 - q1 * q2 * cw) * v->volume * v->volume / N;
                hf[vi] += e;
            }
            if (clk && c == 0 && dst) {  // CTOAD_AUDIO_CLICKS=1: where a voice's own signal jumps (tests)
                float g = 0;
                for (uint32_t b = 0; b < dst->bufs && b < MIXBUF_MAX; b++) if (fabsf(v->volume * cr->mix[b]) > g) g = fabsf(v->volume * cr->mix[b]);
                float g0 = 0;
                for (uint32_t b = 0; b < dst->bufs && b < MIXBUF_MAX; b++) if (fabsf(v->prev_volume * cr->prev[b]) > g0) g0 = fabsf(v->prev_volume * cr->prev[b]);
                if (clk_frame[vi] + 1 != r->elapsed_frames && fabsf(smp[0] * g0) > 1500)
                    LOG("[clk] f%llu v%u START at %.0f (gain0 %.2f gain %.2f) fmt %u rate %u pitch %.3f\n", (unsigned long long)r->elapsed_frames, vi, smp[0] * g0, g0, g, v->fmt, v->rate, v->pitch);
                if (clk_frame[vi] + 1 == r->elapsed_frames && fabsf(smp[0] * g0 - clk_last[vi]) > 3000)
                    LOG("[clk] f%llu v%u BLOCK jump %.0f -> %.0f (gain0 %.2f gain %.2f)\n", (unsigned long long)r->elapsed_frames, vi, clk_last[vi], smp[0] * g0, g0, g);
                for (uint32_t i = 2; i + 1 < N; i++) {
                    float d = (smp[i] - smp[i - 1]) * g, dn = fmaxf(fabsf(smp[i - 1] - smp[i - 2]), fabsf(smp[i + 1] - smp[i])) * g;
                    if (fabsf(d) > 3000 && fabsf(d) > 4 * dn) {
                        LOG("[clk] f%llu v%u INSIDE at %u jump %.0f (nb %.0f) got %d/%d consumed %u->%u fmt %u rate %u pitch %.3f ratio %.3f\n", (unsigned long long)r->elapsed_frames, vi, i, d, dn,
                            got, need, clk_cons, cs->consumed, v->fmt, v->rate, v->pitch, ratio);
                        break;
                    }
                }
                clk_frame[vi] = r->elapsed_frames, clk_last[vi] = smp[N - 1] * g, clk_seen[vi] = 1;
            }
            if (!dst) continue;
            float *mixbuf = to_pad ? dst->sbuf : dst->buf;
            if (!mixbuf) continue;
            static int solo = -2;
            if (solo == -2) solo = getenv("CTOAD_AUDIO_SOLO") ? atoi(getenv("CTOAD_AUDIO_SOLO")) : -1;
            if (solo >= 0 && (int)vi != solo) continue;
            for (uint32_t b = 0; b < dst->bufs && b < MIXBUF_MAX; b++) {
                float g0 = v->prev_volume * cr->prev[b], g1 = v->volume * cr->mix[b];
                if (g0 == 0 && g1 == 0) continue;
                float *o = mixbuf + b * N, dg = (g1 - g0) / N;
                for (uint32_t i = 0; i < N; i++) o[i] += smp[i] * (g0 + dg * i);
            }
        }
        for (int c = 0; c < nch; c++) {
            ChanRes *cr = &r->chres[v->chan_ids[c] % r->voices];
            memcpy(cr->prev, cr->mix, sizeof cr->prev);
        }
        v->bq_reset[0] = v->bq_reset[1] = 0;
        v->prev_volume = v->volume;
    }
    if (clk)
        for (uint32_t vi = 0; vi < r->voices && vi < 1024; vi++)
            if (clk_seen[vi] && clk_frame[vi] != r->elapsed_frames) {
                clk_seen[vi] = 0;
                if (fabsf(clk_last[vi]) > 1500)
                    LOG("[clk] f%llu v%u STOP at %.0f (state %u in_use %u drop %u wb_count %u)\n", (unsigned long long)r->elapsed_frames, vi, clk_last[vi],
                        r->voice[vi].play_state, r->voice[vi].in_use, r->voice[vi].drop, r->voice[vi].wb_count);
            }
    if (hf_log && r->elapsed_frames % 200 == 0) {
        LOG("[audren] hf f%llu:", (unsigned long long)r->elapsed_frames);
        for (uint32_t k = 0; k < r->voices; k++)
            if (hf[k] > 1e6)
                LOG(" v%u=%.0f(%llx bq %d%d %.3f/%.3f fmt %u rate %u pitch %.3f)", k, hf[k] / 1e6,
                    (unsigned long long)r->voice[k].wb[0].addr, r->voice[k].bq_on[0], r->voice[k].bq_on[1],
                    r->voice[k].bq[1][0], r->voice[k].bq[1][3], r->voice[k].fmt, r->voice[k].rate, r->voice[k].pitch);
        LOG("\n");
        memset(hf, 0, sizeof hf);
    }
    // sub mixes, deepest first
    int depth[64] = {0};
    int maxd = 0;
    for (uint32_t m = 1; m < r->nmix && m < 64; m++) {
        if (!r->mix[m].used) continue;
        int d = 0;
        for (Mix *x = &r->mix[m]; x && d < 64; x = find_mix(r, x->dest)) { if (x == &r->mix[0]) break; d++; }
        depth[m] = d;
        if (d > maxd) maxd = d;
    }
    for (int d = maxd; d >= 1; d--) {
        for (uint32_t m = 1; m < r->nmix && m < 64; m++) {
            Mix *s = &r->mix[m];
            if (!s->used || depth[m] != d) continue;
            apply_effects(r, (int32_t)m, s);
            if (spk_mix && s->sbuf) speaker_effects(r, (int32_t)m, s);
            Mix *t = find_mix(r, s->dest);
            if (!t || t == s) continue;
            for (uint32_t i = 0; i < s->bufs; i++)
                for (uint32_t j = 0; j < t->bufs; j++) {
                    float g = s->volume * s->vol[i * MIXBUF_MAX + j];
                    if (g == 0) continue;
                    float *src = s->buf + i * N, *o = t->buf + j * N;
                    for (uint32_t k = 0; k < N; k++) o[k] += src[k] * g;
                    if (!spk_mix || !s->sbuf || !t->sbuf) continue;
                    src = s->sbuf + i * N, o = t->sbuf + j * N;
                    for (uint32_t k = 0; k < N; k++) o[k] += src[k] * g;
                }
        }
    }
    // final mix -> device sink (FL FR FC LFE BL BR) -> stereo
    Mix *f = find_mix(r, 0);
    if (f) apply_effects(r, 0, f);
    if (spk_mix && f && f->sbuf && r->sink_used && N <= 4096) {  // (the speaker's final mix: mono, as the PC's stereo)
        speaker_effects(r, 0, f);
        static float pad[4096];
        for (uint32_t i = 0; i < N; i++) {
            float ch[6] = {0};
            for (int c = 0; c < r->sink_inputs && c < 6; c++)
                if (r->sink_input[c] < f->bufs) ch[c] = f->sbuf[r->sink_input[c] * N + i] * f->volume;
            float L = ch[0], R = ch[1];
            if (r->sink_inputs >= 6) L += 0.707f * ch[2] + 0.707f * ch[4], R += 0.707f * ch[2] + 0.707f * ch[5];
            pad[i] = (L + R) * SPEAKER_GAIN / 2 / 32768.f;
        }
        if (ct_speaker_test()) {  // (the level sent, for tests)
            static float pk;
            static uint32_t n;
            for (uint32_t i = 0; i < N; i++) pk = fmaxf(pk, fabsf(pad[i]));
            if (++n % 200 == 0 && pk > 0.001f) LOG("[speaker] mix peak %.3f\n", pk), pk = 0;
        }
        renhdrum_speaker_push(SPEAKER_VOICE, pad, N, (int)r->sample_rate);
        spk_tail--;
        {   // CTOAD_SPEAKER_WAV=<file>: what the speaker is sent (its mix, before the speaker volume), mono 16-bit,
            // every frame it plays - to listen to on the PC
            static FILE *wf;
            static int wf_on = -1;
            static uint32_t wf_bytes;
            if (wf_on < 0) {
                const char *pth = getenv("CTOAD_SPEAKER_WAV");
                wf_on = pth && *pth && (wf = fopen(pth, "wb")) != NULL;
                if (wf_on) { uint8_t h[44] = {0}; fwrite(h, 1, 44, wf); }
            }
            if (wf_on) {
                int16_t o[4096];
                for (uint32_t i = 0; i < N; i++) o[i] = (int16_t)clampf(pad[i] * 32767.f, -32768.f, 32767.f);
                fwrite(o, 2, N, wf);
                wf_bytes += N * 2;
                uint32_t sr = r->sample_rate, br = sr * 2, riff = 36 + wf_bytes;
                uint8_t h[44] = {'R','I','F','F', riff, riff >> 8, riff >> 16, riff >> 24, 'W','A','V','E','f','m','t',' ', 16,0,0,0, 1,0, 1,0,
                                 sr, sr >> 8, sr >> 16, sr >> 24, br, br >> 8, br >> 16, br >> 24, 2,0, 16,0, 'd','a','t','a',
                                 wf_bytes, wf_bytes >> 8, wf_bytes >> 16, wf_bytes >> 24};
                long pos = ftell(wf);
                fseek(wf, 0, SEEK_SET), fwrite(h, 1, 44, wf), fseek(wf, pos, SEEK_SET);
                fflush(wf);
            }
        }
    }
    for (uint32_t i = 0; i < N; i++) {
        float ch[6] = {0};
        if (f && r->sink_used)
            for (int c = 0; c < r->sink_inputs && c < 6; c++)
                if (r->sink_input[c] < f->bufs) ch[c] = f->buf[r->sink_input[c] * N + i] * f->volume;
        if (nch == 6) {  // (5.1: each channel as the game mixed it; a stereo mix keeps the other four silent)
            static float peak[6];
            static uint32_t frames;
            static int lv = -1;  // CTOAD_AUDIO_LEVELS=1: each channel's peak every ~2 s
            if (lv < 0) lv = getenv("CTOAD_AUDIO_LEVELS") != NULL;
            for (int c = 0; c < 6; c++) {
                stereo[i * 6 + c] = clampf(ch[c] / 32768.f, -1, 1);
                if (lv && fabsf(stereo[i * 6 + c]) > peak[c]) peak[c] = fabsf(stereo[i * 6 + c]);
            }
            if (lv && i == 0 && ++frames % 400 == 0) {
                LOG("[audio] 5.1 peaks FL %.3f FR %.3f FC %.3f LFE %.3f BL %.3f BR %.3f\n", peak[0], peak[1], peak[2],
                    peak[3], peak[4], peak[5]);
                memset(peak, 0, sizeof peak);
            }
            continue;
        }
        float L = ch[0], R = ch[1];
        if (r->sink_inputs >= 6) {
            L += 0.707f * ch[2] + 0.251f * ch[3] + 0.707f * ch[4];
            R += 0.707f * ch[2] + 0.251f * ch[3] + 0.707f * ch[5];
        }
        stereo[i * 2] = clampf(L / 32768.f, -1, 1);
        stereo[i * 2 + 1] = clampf(R / 32768.f, -1, 1);
    }
}

// Output gain: menu volume times CTOAD_AUDIO_GAIN (applied live).
static void apply_gain(SDL_AudioStream *st) {
    static double env = -1;
    if (env < 0) env = getenv("CTOAD_AUDIO_GAIN") ? atof(getenv("CTOAD_AUDIO_GAIN")) : 1.0;
    float g = g_settings.mute_unfocused && g_app_unfocused ? 0.0f : (float)(env * g_settings.volume);
    if (st && SDL_GetAudioStreamGain(st) != g) SDL_SetAudioStreamGain(st, g);
}

static int g_wav_ch = 2;  // (the mixer's dump follows the output: 2, or 6 with a 5.1 device)
static void wav_header(FILE *f, uint32_t bytes) {
    uint32_t ch = (uint32_t)g_wav_ch;
    uint32_t h[11] = {0x46464952, 36 + bytes, 0x45564157, 0x20746d66, 16, 0x00000003 | ch << 16, 48000, 48000 * 4 * ch,
                      0x00200000 | 4 * ch, 0x61746164, bytes};
    fseek(f, 0, SEEK_SET);
    fwrite(h, 4, 11, f);
    fseek(f, 0, SEEK_END);
}

// (the sound device's thread) each pull of the mixer's stream: additional_amount > 0 is what it wanted and the stream
// didn't have - SDL plays silence there, an audible gap (#83 / #84 crackling). Counted for the log (renderer_tick).
static _Atomic uint64_t g_device_short;
static _Atomic uint64_t g_update_hold_max;  // (the game's RequestUpdate: its longest hold of the mixer's lock in the window, ns)
static void SDLCALL device_pull(void *userdata, SDL_AudioStream *stream, int additional_amount, int total_amount) {
    (void)userdata, (void)stream, (void)total_amount;
    if (additional_amount > 0) atomic_fetch_add(&g_device_short, 1);
}

static void *renderer_tick(void *arg) {
    Renderer *r = arg;
    float out[6 * 4096];
    uint32_t N = r->sample_count > 4096 ? 4096 : r->sample_count;
    int nch = r->nch == 6 ? 6 : 2;
    int frame_bytes = (int)(N * nch * sizeof(float));
    uint64_t next = 0;
    struct timespec now;
    int target = 4 * frame_bytes;  // queued audio to keep ahead of the device: >= 2 device periods
    // (#83 / #84 crackling) CTOAD_AUDIO_QUEUE=<device periods> ahead (default 2: Windows 25 ms); CTOAD_AUDIO_PRIO=1:
    // this thread at the vsync timer's priority. Measured 2026-11-17 (1.0.0, Match display, title + a load, 3 runs each,
    // gaps counted by the device: device_pull): 2 periods 0 / 6 / 5, 3 periods 9 / 4 / 2, 3 + catch-up 7 / 0 / 0 - no
    // clear gain; the gaps come at loads whatever the depth (a long stall, not a short queue).
    int periods = getenv("CTOAD_AUDIO_QUEUE") ? atoi(getenv("CTOAD_AUDIO_QUEUE")) : 2;
    if (periods < 1 || periods > 8) periods = 2;
    // The mixer at the vsync timer's priority (it sleeps most of the time): during a heavy load the thread itself
    // went unscheduled for 17 - 49 ms now and then. With the clock-bounded wait below, three runs each: gaps 0 / 0 / 0
    // at this priority, 2 / 1 without (2026-11-17). CTOAD_AUDIO_PRIO=0: the normal priority.
    if (!getenv("CTOAD_AUDIO_PRIO") || atoi(getenv("CTOAD_AUDIO_PRIO"))) plat_thread_realtime((uint64_t)N * 1000000000ull / r->sample_rate);
    uint64_t dry = 0, dry_total = 0, dry_t0 = 0, blocks = 0;
    uint64_t w_sync = 0, w_lock = 0, w_mix = 0, w_gap = 0, last_put = 0, w_klock = 0;  // (the window's longest waits, ns)
    int period_bytes = 0;  // (one device period, as the game's samples: the queue grows by it - below)
    if (r->stream) {
        SDL_AudioSpec dev;
        int dev_frames = 0;
        if (SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(r->stream), &dev, &dev_frames) && dev_frames > 0) {
            period_bytes = dev_frames * (int)r->sample_rate / (dev.freq ? dev.freq : 48000) * nch * (int)sizeof(float);
            int t = (periods * dev_frames * (int)r->sample_rate / (dev.freq ? dev.freq : 48000) + (int)N) * nch * (int)sizeof(float);
            if (t > target) target = t;
            LOG("[audren] device %d Hz (%s), %d frames/period; queue target %d samples\n", dev.freq,
                SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "?", dev_frames, target / (nch * (int)sizeof(float)));
        }
    }
    while (!r->quit) {
        if (r->stream) {
            while (SDL_GetAudioStreamQueued(r->stream) >= target && !r->quit) {
                struct timespec ts = {0, 1000000};
                nanosleep(&ts, NULL);
            }
        } else {
            clock_gettime(CLOCK_MONOTONIC, &now);
            uint64_t t = now.tv_sec * 1000000000ull + now.tv_nsec;
            if (!next) next = t;
            if (next > t) { struct timespec ts = {0, (long)(next - t)}; nanosleep(&ts, NULL); }
            next += (uint64_t)N * 1000000000ull / r->sample_rate;
        }
        // The game's audio thread answers each frame's signal (its aux processing, then RequestUpdate) before the next
        // frame is mixed - a few ms at most; a frame mixed sooner, as when the device queue is being topped up, had its
        // aux return played from the previous ring lap (#15). If the game stays away longer (a hitch), the frame goes
        // ahead without it (aux_process then passes the dry signal through). CTOAD_AUDIO_NO_SYNC=1: as before.
        static int nosync = -1;
        if (nosync < 0) nosync = getenv("CTOAD_AUDIO_NO_SYNC") != NULL;
        // Catching up: with the device's queue under half its target, this block is mixed at once. Waiting up to 4 ms
        // for a game that answers late (a load, #83 / #84) made each 5 ms block cost ~5 ms, so a drained queue never
        // refilled and the next hiccup was a gap. CTOAD_AUDIO_CATCHUP=1 (tests; off: measured no clear gain).
        static int catchup = -1;
        if (catchup < 0) catchup = getenv("CTOAD_AUDIO_CATCHUP") && atoi(getenv("CTOAD_AUDIO_CATCHUP")) != 0;  // (tests: no clear gain)
        bool low = catchup && r->stream && SDL_GetAudioStreamQueued(r->stream) < target / 2;
        uint64_t t_sync = plat_now_ns();
        // The wait is bounded by the clock: at most 4 ms, and it ends as soon as the device's queue is down to one
        // period's worth. It was 16 sleeps of 0.25 ms - 4 ms on Linux, but Windows sleeps 1-2 ms at the least and much
        // longer while the PC is busy, so with the game's audio thread away (a load) the mixer waited 17 / 29 / 90 ms
        // (measured 2026-11-17, game 1.0.0, the title's start and the Continue load) and the 25 ms queue ran dry: the
        // crackling of #83 / #84. CTOAD_AUDIO_SYNC_OLD=1: the 16 sleeps, as before (tests).
        static int sync_old = -1;
        if (sync_old < 0) sync_old = getenv("CTOAD_AUDIO_SYNC_OLD") != NULL;
        if (sync_old) {
            for (int i = 0; !nosync && !low && i < 16 && r->state == 0 && atomic_load(&r->updates) < r->signals && !r->quit; i++) {
                struct timespec ts = {0, 250000};
                nanosleep(&ts, NULL);
            }
        } else {
            uint64_t until = t_sync + 4000000ull;
            int floor_bytes = target - 2 * frame_bytes > frame_bytes ? target - 2 * frame_bytes : frame_bytes;  // (queue kept above this)
            while (!nosync && !low && r->state == 0 && atomic_load(&r->updates) < r->signals && !r->quit && plat_now_ns() < until &&
                   (!r->stream || SDL_GetAudioStreamQueued(r->stream) > floor_bytes))
                SDL_DelayPrecise(200000);  // (0.2 ms, exact: SDL sleeps the bulk and spins the last part)
        }
        uint64_t t_lock = plat_now_ns();
        pthread_mutex_lock(&r->lock);
        uint64_t t_mix = plat_now_ns();
        if (r->state == 0) {
            render_frame(r, out, nch);
            r->elapsed_frames++;
        } else {
            memset(out, 0, frame_bytes);
        }
        pthread_mutex_unlock(&r->lock);
        if (r->stream) {
            // (the device's short pulls since the last block - after the first second, the start's fill)
            uint64_t s = atomic_exchange(&g_device_short, 0);
            if (++blocks > 200 && s) dry += s, dry_total += s;
            uint64_t tnow = plat_now_ns();
            // (where this block's time went: the wait for the game's answer, for the renderer lock, the mix; and the time
            // since the last block - a gap needs one longer than the queue)
            if (t_lock - t_sync > w_sync) w_sync = t_lock - t_sync;
            if (t_mix - t_lock > w_lock) w_lock = t_mix - t_lock;
            if (tnow - t_mix > w_mix) w_mix = tnow - t_mix;
            if (last_put && tnow - last_put > w_gap) w_gap = tnow - last_put;
            last_put = tnow;
            if (!dry_t0) dry_t0 = tnow;
            if (tnow - dry_t0 >= 10000000000ull) {
                uint64_t hold = atomic_exchange(&g_update_hold_max, 0);
                if (dry) LOG("[audren] the sound device ran dry %llu times in 10 s (%llu in all); longest: between blocks %.1f ms, "
                             "waiting for the game %.1f, for the lock %.1f (the game's update held it %.1f), mixing %.1f, signalling %.1f\n",
                             (unsigned long long)dry, (unsigned long long)dry_total, w_gap / 1e6, w_sync / 1e6, w_lock / 1e6, hold / 1e6,
                             w_mix / 1e6, w_klock / 1e6);
                // The queue grows by a device period after 10 s that ran dry 3 times or more, up to 6 periods (~75 ms
                // on Windows): a slow CPU loading the next kingdom kept the game's audio thread away longer than the
                // 25 ms queue lasts, and the travel cutscenes stuttered throughout (#209, Ryzen 5 4500U). A PC that
                // never runs dry keeps the short queue. CTOAD_AUDIO_GROW=0: fixed, as before.
                static int grow = -1;
                if (grow < 0) grow = !getenv("CTOAD_AUDIO_GROW") || atoi(getenv("CTOAD_AUDIO_GROW"));
                if (grow && dry >= 3 && period_bytes > 0 && periods < 6) {
                    periods++;
                    target += period_bytes;
                    LOG("[audren] the sound ran dry %llu times: queue now %d device periods (%d samples)\n", (unsigned long long)dry,
                        periods, target / (nch * (int)sizeof(float)));
                }
                dry = 0, dry_t0 = tnow, w_sync = w_lock = w_mix = w_gap = w_klock = 0;
            }
            apply_gain(r->stream);
            SDL_PutAudioStreamData(r->stream, out, frame_bytes);
        }
        if (r->wav && r->state == 0) {
            g_wav_ch = nch;
            fwrite(out, 1, frame_bytes, r->wav);
            r->wav_bytes += frame_bytes;
            if ((r->elapsed_frames & 255) == 0) { wav_header(r->wav, r->wav_bytes); fflush(r->wav); }
        }
        uint64_t k0 = plat_now_ns();
        pthread_mutex_lock(&g_klock);
        kernel_signal(r->event);
        pthread_mutex_unlock(&g_klock);
        uint64_t k1 = plat_now_ns();
        if (k1 - k0 > w_klock) w_klock = k1 - k0;  // (the kernel lock and the signal: the log's "signalling")
        if (r->state == 0) r->signals = atomic_load(&r->updates) + 1;  // (the game answers this signal next)
    }
    return NULL;
}

static void update_voice(Renderer *r, Voice *v, const uint8_t *p, uint8_t *out) {
    uint8_t is_new = p[8];
    if (is_new) {
        memset(v, 0, sizeof *v);
        v->play_state = 1;
        v->mix_id = -1;
        v->splitter_id = 0xFFFFFFFF;
        for (int i = 0; i < WB_COUNT; i++) v->wb[i].sent = 1;
        v->is_new = 1;
    }
    v->in_use = 1;
    uint8_t ps = p[10];
    if (ps == 0) v->play_state = 0;
    else if (ps == 1) { if (v->play_state != 1) v->play_state = 2; }
    else if (ps == 2) v->play_state = 3;
    v->fmt = p[11];
    memcpy(&v->rate, p + 12, 4);
    uint32_t ch;
    memcpy(&ch, p + 24, 4);
    v->chans = ch > 6 ? 6 : (uint8_t)ch;
    memcpy(&v->pitch, p + 28, 4);
    memcpy(&v->volume, p + 32, 4);
    memcpy(&v->wb_count, p + 60, 4);
    memcpy(&v->ds_addr, p + 72, 8);
    memcpy(&v->mix_id, p + 88, 4);
    memcpy(&v->splitter_id, p + 92, 4);
    memcpy(v->chan_ids, p + 320, 24);
    v->flush += p[345];
    memcpy(&v->behaviour, p + 348, 2);
    if (p[344]) v->drop = 0;
    for (int f = 0; f < 2; f++) {  // BiquadFilterParameter: enable, reserved, s16 numerator[3], denominator[2] (Q14)
        const uint8_t *b = p + 36 + f * 12;
        if (b[0] && !v->bq_on[f]) {
            v->bq_reset[f] = 1;
            if (getenv("CTOAD_AUDIO_LOG")) {
                int16_t k[5];
                memcpy(k, b + 2, 10);
                LOG("[audren] v%ld biquad%d on: %d %d %d / %d %d\n", (long)(v - r->voice), f, k[0], k[1], k[2], k[3], k[4]);
            }
        }
        v->bq_on[f] = b[0];
        int16_t c[5];
        memcpy(c, b + 2, 10);
        for (int k = 0; k < 5; k++) v->bq[f][k] = c[k] / 16384.0f;
    }
    if (v->splitter_id != 0xFFFFFFFF && v->mix_id < 0) {
        static int warned;
        if (!warned++) LOG("[audren] splitter destinations not implemented\n");
    }
    ChanState *cs0 = &r->chst[v->chan_ids[0] % r->voices];
    if (is_new)
        for (int c = 0; c < v->chans; c++) memset(r->chst[v->chan_ids[c] % r->voices].valid, 0, WB_COUNT);
    for (int i = 0; i < WB_COUNT; i++) {
        const uint8_t *w = p + 96 + i * 0x38;
        WaveBuf *wb = &v->wb[i];
        if (!cs0->valid[i] && wb->sent) wb->addr = 0;
        if (!w[26]) {  // !SentToServer: a new buffer for the DSP
            memcpy(&wb->addr, w, 8);
            memcpy(&wb->size, w + 8, 8);
            memcpy(&wb->start, w + 16, 4);
            memcpy(&wb->end, w + 20, 4);
            wb->loop = w[24];
            wb->eos = w[25];
            memcpy(&wb->loop_count, w + 28, 4);
            memcpy(&wb->ctx, w + 32, 8);
            memcpy(&wb->loop_start, w + 48, 4);
            memcpy(&wb->loop_end, w + 52, 4);
            if ((r->revision >> 24) - '0' < 8) {  // WaveBuffer version 1: loop forever over [start, end)
                wb->loop_count = -1;
                wb->loop_start = wb->loop_end = 0;
            }
            wb->sent = 0;
            static int dumped;
            if (getenv("CTOAD_AUDIO_DUMPWB") && !dumped && wb->size > 0x100000 && v->fmt == 6 && v->ds_addr) {
                dumped = 1;
                FILE *f = fopen("build/wb_dump.bin", "wb");
                if (f) {
                    uint32_t hdr[4] = {(uint32_t)wb->size, wb->start, wb->end, (uint32_t)(wb->ctx != 0)};
                    fwrite(hdr, 4, 4, f);
                    fwrite((const void *)(uintptr_t)v->ds_addr, 1, 32, f);
                    int16_t ctx[3] = {0};
                    if (wb->ctx) memcpy(ctx, (const void *)(uintptr_t)wb->ctx, 6);
                    fwrite(ctx, 2, 3, f);
                    fwrite((const void *)(uintptr_t)wb->addr, 1, wb->size, f);
                    fclose(f);
                    LOG("[audren] dumped wave buffer %llx (%llx bytes) ds %llx ctx %d %d %d\n", (unsigned long long)wb->addr,
                        (unsigned long long)wb->size, (unsigned long long)v->ds_addr, ctx[0], ctx[1], ctx[2]);
                }
            }
            static int vlog = -1;
            if (vlog < 0) vlog = getenv("CTOAD_AUDIO_LOG") ? 1 : 0;
            if (vlog)
                LOG("[audren] f%llu v%ld wb%d fmt %u rate %u ch %u pitch %.3f vol %.3f mix %d res %u addr %llx size %llx "
                    "[%u,%u) loop %u/%d eos %u ctx %llx ds %llx\n", (unsigned long long)r->elapsed_frames,
                    (long)(v - r->voice), i, v->fmt, v->rate, v->chans, v->pitch, v->volume, v->mix_id, v->chan_ids[0],
                    (unsigned long long)wb->addr, (unsigned long long)wb->size, wb->start, wb->end, wb->loop,
                    wb->loop_count, wb->eos, (unsigned long long)wb->ctx, (unsigned long long)v->ds_addr);
            if (vlog && v->ds_addr) {
                const int16_t *k = (const int16_t *)(uintptr_t)v->ds_addr;
                LOG("[audren]   coefs v%ld:", (long)(v - r->voice));
                for (int j = 0; j < 19; j++) LOG(" %d", k[j]);
                LOG("\n");
            }
        }
    }
    // VoiceOutStatus
    if (is_new || v->is_new) {
        memset(out, 0, 0x10);
    } else {
        memcpy(out, &cs0->played, 8);
        memcpy(out + 8, &cs0->consumed, 4);
        out[12] = v->drop;
    }
}

static void update_mix(Renderer *r, const uint8_t *p, int id) {
    if (id < 0 || (uint32_t)id >= r->nmix) return;
    Mix *m = &r->mix[id];
    Mix was = *m;
    memcpy(&m->volume, p, 4);
    memcpy(&m->bufs, p + 8, 4);
    if (m->bufs > MIXBUF_MAX) m->bufs = MIXBUF_MAX;
    m->used = p[12];
    memcpy(&m->dest, p + 0x924, 4);
    memcpy(&m->dest_splitter, p + 0x928, 4);
    memcpy(m->vol, p + 0x24, sizeof m->vol);
    if (!m->buf) m->buf = calloc(MIXBUF_MAX * r->sample_count, sizeof(float));
    if (!m->sbuf) m->sbuf = calloc(MIXBUF_MAX * r->sample_count, sizeof(float));
    // (logged when it changes: some games send every mix with every update)
    if (was.buf && was.volume == m->volume && was.bufs == m->bufs && was.used == m->used && was.dest == m->dest &&
        !memcmp(was.vol, m->vol, sizeof m->vol))
        return;
    LOG("[audren] mix %d used %u vol %.3f bufs %u dest %d:", id, m->used, m->volume, m->bufs, m->dest);
    for (int i = 0; i < MIXBUF_MAX * MIXBUF_MAX; i++)
        if (m->vol[i] != 0) LOG(" %d>%d=%.3f", i / MIXBUF_MAX, i % MIXBUF_MAX, m->vol[i]);
    LOG("\n");
}

// RequestUpdate: input is an UpdateDataHeader + sections; write a matching output.
static void request_update(Renderer *r, IpcReq *req, IpcResp *resp) {
    atomic_fetch_add(&r->updates, 1);
    IpcBuf *in = in_buf(req, 0), *out = out_buf(req, 0);
    if (!in || !out || !in->size || !out->size) return;
    const uint8_t *ip = (const uint8_t *)(uintptr_t)in->addr;
    uint8_t *op = (uint8_t *)(uintptr_t)out->addr;
    const uint32_t *h = (const uint32_t *)ip;
    uint32_t behavior_sz = h[1], pools_sz = h[2], voices_sz = h[3], chans_sz = h[4], effects_sz = h[5];
    uint32_t mixes_sz = h[6], sinks_sz = h[7], perf_sz = h[8];
    {
        static int dump_n = -1;
        static long count;
        if (dump_n < 0) dump_n = getenv("CTOAD_AUDIO_DUMP") ? 1 : 0;
        count++;
        if (dump_n && (count == 300 || count == 2000 || count == 6000 || count == 12000)) {
            char path[64];
            snprintf(path, sizeof path, "build/audren_in_%ld.bin", count);
            FILE *f = fopen(path, "wb");
            if (f) { fwrite(ip, 1, in->size, f); fclose(f); }
            LOG("[audren] dumped %s (%llu bytes, rev %08x)\n", path, (unsigned long long)in->size, r->revision);
        }
    }
    uint32_t npools = pools_sz / 0x20, nvoices = voices_sz / 0x170, neffects = effects_sz / 0xC0;
    uint32_t nchans = chans_sz / 0x70, nsinks = sinks_sz / 0x140;
    if (nvoices > r->voices) nvoices = r->voices;
    if (nchans > r->voices) nchans = r->voices;
    memset(op, 0, out->size);
    uint32_t *oh = (uint32_t *)op;
    oh[0] = h[0];
    uint32_t o = 0x40;
    // (#209: the mixer - a realtime thread - waits on this lock, and the game's thread holding it, at its own normal
    // priority, was switched out by a busy CPU in the middle: held 188 ms on two cores while a kingdom loaded, the sound
    // ran dry throughout the travel cutscene. The game's thread now runs this short section at the mixer's priority.
    // CTOAD_AUDIO_BOOST=0: as before.)
    static int boost_on = -1;
    if (boost_on < 0) boost_on = !getenv("CTOAD_AUDIO_BOOST") || atoi(getenv("CTOAD_AUDIO_BOOST"));
    int boost_old = boost_on ? plat_thread_boost_begin() : 0;
    pthread_mutex_lock(&r->lock);
    uint64_t t_held = plat_now_ns();  // (how long the game's update holds the mixer's lock: g_update_hold_max)
    // memory pools: acknowledge attach/detach requests
    const uint8_t *pin = ip + 0x40 + behavior_sz;
    oh[2] = npools * 0x10;
    for (uint32_t i = 0; i < npools && o + 0x10 <= out->size; i++, o += 0x10) {
        uint32_t st = *(const uint32_t *)(pin + i * 0x20 + 0x10);
        *(uint32_t *)(op + o) = st == 4 ? 5 : st == 2 ? 3 : st;
    }
    // voice channel resources
    const uint8_t *cin = pin + pools_sz;
    for (uint32_t i = 0; i < nchans; i++) {
        const uint8_t *c = cin + i * 0x70;
        uint32_t id;
        memcpy(&id, c, 4);
        if (id >= r->voices) continue;
        r->chres[id].used = c[0x64];
        if (c[0x64]) memcpy(r->chres[id].mix, c + 4, sizeof r->chres[id].mix);
    }
    // voices
    const uint8_t *vin = cin + chans_sz;
    oh[3] = r->voices * 0x10;
    for (uint32_t i = 0; i < r->voices; i++) r->voice[i].in_use = 0;
    for (uint32_t i = 0; i < nvoices && o + 0x10 <= out->size; i++, o += 0x10) {
        const uint8_t *v = vin + i * 0x170;
        if (v[9]) update_voice(r, &r->voice[i], v, op + o);
    }
    // effects: report them as enabled/disabled per request (aux, delay and reverb run in apply_effects)
    const uint8_t *ein = vin + voices_sz;
    oh[5] = neffects * 0x10;
    for (uint32_t i = 0; i < neffects && o + 0x10 <= out->size; i++, o += 0x10) {
        const uint8_t *e = ein + i * 0xC0;
        op[o] = e[2] ? 3 : 4;  // EffectState Enabled / Disabled
        if (i < r->effects) effect_update(&r->fx[i], e);
        static uint32_t seen_types;
        if (e[0] && e[0] < 32 && !(seen_types & (1u << e[0]))) {
            seen_types |= 1u << e[0];
            LOG("[audren] effect type %u used%s: slot %u mix %d enabled %u\n", e[0], e[0] >= 2 && e[0] <= 4 ? "" : " (not implemented)", i,
                *(const int32_t *)(e + 4), e[2]);
        }
        if (e[0] && getenv("CTOAD_AUDIO_LOG")) {
            static uint8_t last[16][0xC0];
            if (i < 16 && memcmp(last[i], e, 0xC0)) {
                memcpy(last[i], e, 0xC0);
                LOG("[audren] f%llu effect %u:", (unsigned long long)r->elapsed_frames, i);
                for (int k = 0; k < 0x70; k += 4) LOG(" %08x", *(const uint32_t *)(e + k));
                LOG("\n");
            }
        }
    }
    const uint8_t *min = ein + effects_sz;
    if (r->splitters && *(const uint32_t *)min == 0x48444E53) {
        static int warned;
        if (!warned++) LOG("[audren] splitter section present (ignored)\n");
    }
    // mixes: the section ends right before the sinks
    const uint8_t *sin = ip + h[15] - perf_sz - sinks_sz;
    min = sin - mixes_sz;
    if ((r->revision >> 24) - '0' >= 7 && *(const uint32_t *)min == 0xCAFEBABE) {
        uint32_t n = *(const uint32_t *)(min + 4);
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t *m = min + 0x20 + i * 0x930;
            int32_t id;
            memcpy(&id, m + 16, 4);
            update_mix(r, m, id);
        }
    } else {
        for (uint32_t i = 0; i < mixes_sz / 0x930; i++) update_mix(r, min + i * 0x930, i);
    }
    // sinks
    oh[7] = nsinks * 0x20;
    for (uint32_t i = 0; i < nsinks; i++, o += 0x20) {
        const uint8_t *s = sin + i * 0x140;
        if (s[0] == 1) {  // device sink
            r->sink_used = s[1];
            uint32_t n;
            memcpy(&n, s + 0x20 + 0x100, 4);
            uint8_t was = r->sink_inputs;
            r->sink_inputs = n > 6 ? 6 : n;
            memcpy(r->sink_input, s + 0x124, 6);
            if (r->sink_inputs != was)
                LOG("[audren] device sink: %u channels from the game (output %d)\n", r->sink_inputs, r->nch ? r->nch : 2);
        }
    }
    uint64_t elapsed = r->elapsed_frames;
    {
        uint64_t held = plat_now_ns() - t_held, m = atomic_load(&g_update_hold_max);
        while (held > m && !atomic_compare_exchange_weak(&g_update_hold_max, &m, held)) {}
    }
    pthread_mutex_unlock(&r->lock);
    if (boost_on) plat_thread_boost_end(boost_old);
    oh[8] = perf_sz ? 0x10 : 0;
    o += oh[8];
    oh[1] = 0xB0;  // behavior / error info
    o += 0xB0;
    if ((r->revision >> 24) - '0' >= 5) {  // render info: elapsed frame count (REV5+; Odyssey's REV4 has none and
        oh[10] = 0x10;                     // checks the total size)
        if (o + 0x10 <= out->size) *(uint64_t *)(op + o) = elapsed;
        o += 0x10;
    }
    oh[15] = o;
    (void)resp;
}

static void renderer_open_output(Renderer *r) {
    if (getenv("CTOAD_AUDIO_WAV")) {
        r->wav = fopen(getenv("CTOAD_AUDIO_WAV"), "wb");
        if (r->wav) wav_header(r->wav, 0);
    }
    if (!SDL_WasInit(SDL_INIT_AUDIO)) return;
    r->nch = audio_channels();
    SDL_AudioSpec spec = {SDL_AUDIO_F32, r->nch, (int)r->sample_rate};
    r->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    if (!r->stream) { LOG("[audren] SDL audio open failed: %s\n", SDL_GetError()); return; }
    SDL_SetAudioStreamGetCallback(r->stream, device_pull, NULL);  // (counts the device's pulls it found short: gaps)
    if (getenv("CTOAD_AUDIO_GAIN")) SDL_SetAudioStreamGain(r->stream, (float)atof(getenv("CTOAD_AUDIO_GAIN")));
    SDL_ResumeAudioStreamDevice(r->stream);
}

static void audio_renderer(Service *s, IpcReq *req, IpcResp *resp) {
    Renderer *r = s->state;
    switch (req->cmd) {
    case 0: OUT(uint32_t, 0) = r->sample_rate; resp_size(resp, 4); break;
    case 1: OUT(uint32_t, 0) = r->sample_count; resp_size(resp, 4); break;
    case 2: OUT(uint32_t, 0) = r->mix_buffers; resp_size(resp, 4); break;
    case 3: OUT(uint32_t, 0) = r->state; resp_size(resp, 4); break;
    case 4: case 10: request_update(r, req, resp); break;
    case 5: r->state = 0; break;
    case 6: r->state = 1; break;
    case 7: resp->copy_handles[resp->ncopy++] = r->event_r; break;
    case 8: break;
    case 9: OUT(uint32_t, 0) = 100; resp_size(resp, 4); break;
    default: LOG("[audren] IAudioRenderer cmd %u (ok)\n", req->cmd);
    }
}

static uint32_t new_event_handle(void) {
    uint32_t w, r;
    kernel_create_event_pair(&w, &r);
    return r;
}

static void audio_device(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: case 6: {  // ListAudioDeviceName(Auto)
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size >= 0x100) strcpy((char *)(uintptr_t)b->addr, "AudioTvOutput");
        OUT(uint32_t, 0) = 1;
        resp_size(resp, 4);
        break;
    }
    case 3: case 10: {  // GetActiveAudioDeviceName(Auto)
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size) strncpy((char *)(uintptr_t)b->addr, "AudioTvOutput", b->size);
        break;
    }
    case 4: case 11: case 12: resp->copy_handles[resp->ncopy++] = new_event_handle(); break;
    case 5: OUT(uint32_t, 0) = (uint32_t)audio_channels(); resp_size(resp, 4); break;  // GetActiveChannelCount
    case 8: OUT(float, 0) = 1.0f; resp_size(resp, 4); break;
    default: break;
    }
}

typedef struct AudioOut AudioOut;
static void audio_track(Renderer *r, AudioOut *a);

SERVICE("audren:u", audren_u) {
    (void)s;
    switch (req->cmd) {
    case 0: {  // OpenAudioRenderer(params, work size, aruid, pid, transfer mem, process)
        Renderer *r = calloc(1, sizeof *r);
        const uint32_t *p = (const uint32_t *)req->data;
        r->sample_rate = p[0]; r->sample_count = p[1]; r->mix_buffers = p[2]; r->submixes = p[3];
        r->voices = p[4]; r->sinks = p[5]; r->effects = p[6]; r->perf_frames = p[7];
        r->splitters = p[9];
        r->revision = p[12];
        r->state = 1;
        if (r->voices > 1024) r->voices = 1024;
        r->nmix = r->submixes + 1;
        pthread_mutex_init(&r->lock, NULL);
        r->voice = calloc(r->voices, sizeof(Voice));
        r->chres = calloc(r->voices, sizeof(ChanRes));
        r->chst = calloc(r->voices, sizeof(ChanState));
        r->mix = calloc(r->nmix, sizeof(Mix));
        r->fx = calloc(r->effects ? r->effects : 1, sizeof(Effect));
        renderer_open_output(r);
        r->event = kernel_create_event_pair(&r->event_w, &r->event_r);
        pthread_create(&r->thread, NULL, renderer_tick, r);
        audio_track(r, NULL);
        LOG("[audren] renderer REV%d: %u Hz, %u samples/frame, %u voices, %u mixes, %u mix buffers, %u splitters, %u effects\n",
            (int)(r->revision >> 24) - '0', r->sample_rate, r->sample_count, r->voices, r->nmix, r->mix_buffers,
            r->splitters, r->effects);
        ipc_return_object(resp, service_new("IAudioRenderer", audio_renderer, r));
        break;
    }
    // GetWorkBufferSize: the DSP's work memory, which this renderer never touches (its state is the host's). It comes
    // out of the game's audio heap: Odyssey's is 20 MB, and the 16 MB asked here before left too little for its sound
    // archives. 2 MB is about what the real service asks for such a renderer.
    case 1: OUT(uint64_t, 0) = 0x200000; resp_size(resp, 8); break;
    case 2: case 4: ipc_return_object(resp, service_new("IAudioDevice", audio_device, NULL)); break;
    default: LOG("[audren] cmd %u (ok)\n", req->cmd);
    }
}

// ------------------------------------------------------------------ audout (buffers released in real time)
typedef struct AudioOut {
    uint32_t rate, channels, state;
    uint64_t tags[64], sizes[64], datas[64];
    SDL_AudioStream *stream;
    FILE *wav;
    uint32_t wav_bytes;
    int queued, released_n;
    uint64_t released[64];
    uint32_t ev_r, ev_w;
    KEvent *event;
    uint64_t played;
    pthread_mutex_t lock;
    pthread_t thread;
    volatile bool quit;  // reboot (audio_stop_threads)
    bool joined;         // (its thread was quit and joined: audio_stop_threads, then audio_reset frees)
} AudioOut;

// Every renderer / audio out of this boot: a reboot stops their threads (they read guest memory and signal this
// boot's kernel events) and closes their output streams.
static Renderer *g_rens[8];
static AudioOut *g_outs[8];
static pthread_mutex_t g_track_lock = PTHREAD_MUTEX_INITIALIZER;
static void audio_track(Renderer *r, AudioOut *a) {
    pthread_mutex_lock(&g_track_lock);
    for (int i = 0; i < 8; i++) {
        if (r && !g_rens[i]) { g_rens[i] = r; r = NULL; }
        if (a && !g_outs[i]) { g_outs[i] = a; a = NULL; }
    }
    pthread_mutex_unlock(&g_track_lock);
}

// Quit and join one thread once (audio_stop_threads, audio_reset, audout_close). The mixer and audout threads check
// quit at least once a millisecond and between mixing blocks: a join never waits out a long sleep.
static void renderer_stop(Renderer *r) {
    r->quit = true;
    if (!r->joined) { pthread_join(r->thread, NULL); r->joined = true; }
}
static void audout_stop(AudioOut *a) {
    a->quit = true;
    if (!a->joined) { pthread_join(a->thread, NULL); a->joined = true; }
}

// Reboot, before the renderer lets go of the guest heap (runtime/main.c teardown: backend_reset unmaps the placed heap
// on Linux): the mixer reads the game's wave data and the audout thread its output buffers, both in guest memory. Stop
// them first; audio_reset (an RT_ON_RESET hook, after backend_reset) then only frees them. Idempotent. A renderer / audio
// out opened later on (none can after the guest threads stopped) is not touched here.
void audio_stop_threads(void) {
    Renderer *rens[8];
    AudioOut *outs[8];
    pthread_mutex_lock(&g_track_lock);
    memcpy(rens, g_rens, sizeof rens);
    memcpy(outs, g_outs, sizeof outs);
    pthread_mutex_unlock(&g_track_lock);
    int n = 0;
    for (int i = 0; i < 8; i++) {
        if (rens[i]) renderer_stop(rens[i]), n++;
        if (outs[i]) audout_stop(outs[i]), n++;
    }
    if (n) LOG("[audio] reboot: %d threads stopped before the guest heap goes\n", n);
}

static void audout_free(AudioOut *a) {
    audout_stop(a);
    if (a->stream) SDL_DestroyAudioStream(a->stream);
    if (a->wav) fclose(a->wav);
    free(a);
}

// The game closes its IAudioOut after every movie (the title's attract loop opens one per showing): stop the
// thread and the output stream then, or each showing leaves both running and fills g_outs.
static void audout_close(Service *s) {
    AudioOut *a = s->state;
    bool mine = false;
    pthread_mutex_lock(&g_track_lock);
    for (int i = 0; i < 8; i++) if (g_outs[i] == a) { g_outs[i] = NULL; mine = true; }
    pthread_mutex_unlock(&g_track_lock);
    if (!mine) return;  // (a reboot already closed it)
    s->state = NULL;
    audout_free(a);
    LOG("[audout] closed\n");
}

RT_ON_RESET(audio_reset) {
    int n = 0;
    for (int i = 0; i < 8; i++) {
        Renderer *r = g_rens[i];
        if (r) {
            renderer_stop(r);  // (the reboot's quiesce already did: runtime/main.c)
            if (r->stream) SDL_DestroyAudioStream(r->stream);
            if (r->wav) { wav_header(r->wav, r->wav_bytes); fclose(r->wav); }
            for (uint32_t m = 0; m < r->nmix; m++) free(r->mix[m].buf), free(r->mix[m].sbuf);
            free(r->voice), free(r->chres), free(r->chst), free(r->mix), free(r->fx);  // (reverb delay lines leak)
            free(r);
            g_rens[i] = NULL;
            n++;
        }
        if (g_outs[i]) { audout_free(g_outs[i]); g_outs[i] = NULL; n++; }
    }
    LOG("[audio] reboot: %d outputs closed\n", n);
}

// Buffers are copied into an SDL stream and released once the stream has drained below its target, so the
// stream plays the role of the hardware queue. Without a device, buffers are released in real time.
static void *audout_thread(void *arg) {
    AudioOut *a = arg;
    uint32_t ch = a->channels ? a->channels : 2;
    int target = 0;
    if (a->stream) {
        SDL_AudioSpec dev;
        int dev_frames = 0;
        if (!SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(a->stream), &dev, &dev_frames) || dev_frames <= 0)
            dev_frames = 1024;
        target = 2 * dev_frames * 2 * (int)ch;  // bytes of s16 at the source rate (close enough at 48 kHz)
    }
    while (!a->quit) {
        pthread_mutex_lock(&a->lock);
        uint64_t size = 0, tag = 0, data = 0;
        if (a->state == 0 && a->queued) { size = a->sizes[0]; tag = a->tags[0]; data = a->datas[0]; }
        pthread_mutex_unlock(&a->lock);
        if (!size) { struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL); continue; }
        uint64_t frames = size / (2 * ch);
        if (a->stream) {
            apply_gain(a->stream);
            if (data) SDL_PutAudioStreamData(a->stream, (const void *)(uintptr_t)data, (int)size);
            while (SDL_GetAudioStreamQueued(a->stream) > target && !a->quit) { struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL); }
        } else {
            uint64_t ns = frames * 1000000000ull / (a->rate ? a->rate : 48000);
            struct timespec ts = {(time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull)};
            nanosleep(&ts, NULL);
        }
        if (a->wav && data) { fwrite((const void *)(uintptr_t)data, 1, size, a->wav); a->wav_bytes += (uint32_t)size; }
        pthread_mutex_lock(&a->lock);
        if (a->queued && a->tags[0] == tag) {
            if (a->released_n < 64) a->released[a->released_n++] = a->tags[0];
            memmove(a->tags, a->tags + 1, (a->queued - 1) * 8);
            memmove(a->sizes, a->sizes + 1, (a->queued - 1) * 8);
            memmove(a->datas, a->datas + 1, (a->queued - 1) * 8);
            a->queued--;
            a->played += frames;
        }
        pthread_mutex_unlock(&a->lock);
        pthread_mutex_lock(&g_klock);
        kernel_signal(a->event);
        pthread_mutex_unlock(&g_klock);
    }
    return NULL;
}

static void audio_out(Service *s, IpcReq *req, IpcResp *resp) {
    AudioOut *a = s->state;
    if (getenv("CTOAD_AUDIO_LOG") && req->cmd != 3 && req->cmd != 7) {
        IpcBuf *ob = out_buf(req, 0);
        LOG("[audout] cmd %u out %llx/%llx\n", req->cmd, ob ? (unsigned long long)ob->addr : 0ull,
            ob ? (unsigned long long)ob->size : 0ull);
    }
    switch (req->cmd) {
    case 0: OUT(uint32_t, 0) = a->state; resp_size(resp, 4); break;   // GetAudioOutState
    case 1: a->state = 0; break;                                      // Start
    case 2: a->state = 1; break;                                      // Stop
    case 3: case 7: {  // AppendAudioOutBuffer(tag) <- AudioOutBuffer {next, samples, capacity, size, offset}
        IpcBuf *b = in_buf(req, 0);
        uint64_t tag = IN(uint64_t, 0);
        uint64_t size = b && b->size >= 0x28 ? ((uint64_t *)(uintptr_t)b->addr)[3] : 0;
        if (getenv("CTOAD_AUDIO_LOG") && b)
            LOG("[audout] append tag %llx buf %llx size %llx: %llx %llx %llx %llx %llx\n", (unsigned long long)tag,
                (unsigned long long)b->addr, (unsigned long long)b->size, ((unsigned long long *)(uintptr_t)b->addr)[0],
                ((unsigned long long *)(uintptr_t)b->addr)[1], ((unsigned long long *)(uintptr_t)b->addr)[2],
                ((unsigned long long *)(uintptr_t)b->addr)[3], ((unsigned long long *)(uintptr_t)b->addr)[4]);
        pthread_mutex_lock(&a->lock);
        // AudioOutBuffer {next, samples, capacity, size, offset}
        uint64_t data = b && b->size >= 0x28 ? ((uint64_t *)(uintptr_t)b->addr)[1] + ((uint64_t *)(uintptr_t)b->addr)[4] : 0;
        if (a->queued < 64) {
            a->tags[a->queued] = tag;
            a->sizes[a->queued] = size ? size : 4096;
            a->datas[a->queued] = size ? data : 0;
            a->queued++;
        }
        pthread_mutex_unlock(&a->lock);
        break;
    }
    case 4: resp->copy_handles[resp->ncopy++] = a->ev_r; break;  // RegisterBufferEvent
    case 5: case 8: {  // GetReleasedAudioOutBuffers -> tags
        IpcBuf *b = out_buf(req, 0);
        pthread_mutex_lock(&a->lock);
        int n = a->released_n;
        int max = b ? (int)(b->size / 8) : 0;
        if (n > max) n = max;
        if (b && b->size) memset((void *)(uintptr_t)b->addr, 0, b->size);  // SDK reads entry 0 even when n == 0
        for (int i = 0; i < n; i++) ((uint64_t *)(uintptr_t)b->addr)[i] = a->released[i];
        if (getenv("CTOAD_AUDIO_LOG") && n) LOG("[audout] released %d (first %llx)\n", n, (unsigned long long)a->released[0]);
        memmove(a->released, a->released + n, (a->released_n - n) * 8);
        a->released_n -= n;
        pthread_mutex_unlock(&a->lock);
        OUT(uint32_t, 0) = (uint32_t)n;
        resp_size(resp, 4);
        break;
    }
    case 6: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;
    case 9: OUT(uint32_t, 0) = (uint32_t)a->queued; resp_size(resp, 4); break;
    case 10: OUT(uint64_t, 0) = a->played; resp_size(resp, 8); break;
    case 11: OUT(uint8_t, 0) = 1; resp_size(resp, 1); break;
    case 12: break;
    case 13: OUT(float, 0) = 1.0f; resp_size(resp, 4); break;
    default: LOG("[audout] IAudioOut cmd %u (ok)\n", req->cmd);
    }
}

SERVICE("audout:u", audout_u) {
    (void)s;
    switch (req->cmd) {
    case 0: case 2: {  // ListAudioOuts
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size >= 0x100) strcpy((char *)(uintptr_t)b->addr, "DeviceOut");
        OUT(uint32_t, 0) = 1;
        resp_size(resp, 4);
        break;
    }
    case 1: case 3: {  // OpenAudioOut(rate, channels, aruid, name) -> rate, channels, format, state + IAudioOut
        AudioOut *a = calloc(1, sizeof *a);
        a->rate = IN(uint32_t, 0) ? IN(uint32_t, 0) : 48000;
        a->channels = IN(uint16_t, 4) ? IN(uint16_t, 4) : 2;
        if (a->channels != 1 && a->channels != 2 && a->channels != 6) a->channels = 2;
        a->state = 1;
        pthread_mutex_init(&a->lock, NULL);
        a->event = kernel_create_event_pair(&a->ev_w, &a->ev_r);
        if (getenv("CTOAD_AUDOUT_WAV")) a->wav = fopen(getenv("CTOAD_AUDOUT_WAV"), "wb");
        if (SDL_WasInit(SDL_INIT_AUDIO)) {
            SDL_AudioSpec spec = {SDL_AUDIO_S16, (int)a->channels, (int)a->rate};
            a->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
            if (a->stream) {
                if (getenv("CTOAD_AUDIO_GAIN")) SDL_SetAudioStreamGain(a->stream, (float)atof(getenv("CTOAD_AUDIO_GAIN")));
                SDL_ResumeAudioStreamDevice(a->stream);
            }
        }
        pthread_create(&a->thread, NULL, audout_thread, a);
        audio_track(NULL, a);
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size) strncpy((char *)(uintptr_t)b->addr, "DeviceOut", b->size);
        OUT(uint32_t, 0) = a->rate;
        OUT(uint32_t, 4) = a->channels;
        OUT(uint32_t, 8) = 2;  // PCM16
        OUT(uint32_t, 12) = 1; // stopped
        resp_size(resp, 16);
        Service *svc = service_new("IAudioOut", audio_out, a);
        svc->on_close = audout_close;
        ipc_return_object(resp, svc);
        LOG("[audout] opened %u Hz, %u ch\n", a->rate, a->channels);
        break;
    }
    default: LOG("[audout] cmd %u (ok)\n", req->cmd);
    }
}
