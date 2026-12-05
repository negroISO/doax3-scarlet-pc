/* libSceNgs2 + libSceAudiodec for DOAX3 Fortune.
 *
 * The game mixes with FMOD but decodes through libSceAudiodec (ATRAC9) and drives
 * streaming voices through libSceNgs2. Until now every import hit runtime.c's generic
 * return-0 stub, so no out-parameter was written, system/rack/voice handles stayed NULL,
 * and nothing ever reached sceAudioOutOutput. This file gives those functions their real
 * contracts:
 *   - every created system/rack/voice gets a distinct, non-NULL handle,
 *   - sceNgs2SystemRender fills the caller's render buffers with silence (so the game
 *     reaches sceAudioOutOutput, which already works), and, with statemode on, mixes the
 *     sampler voices' PCM into the first buffer,
 *   - sampler voices "play" the blocks queued by sceNgs2VoiceControl (AddWaveformBlocks):
 *     PCM blocks pass through and ATRAC9 blocks (waveform type 0x40) decode via LibAtrac9,
 *   - sceNgs2VoiceGetState reports the playing block's address and decoded-sample count so
 *     the game retires consumed blocks and queues more,
 *   - sceAudiodecCreateDecoder/Decode decode ATRAC9 superframes into interleaved s16 PCM.
 *
 * Functions are matched by NID (verified by recomputing the PS4 NID hash: sha1(name+key),
 * first 8 bytes reversed, base64). Reference: the community "Experimental Audio Fix" patch,
 * reworked against current main. Env config: THEORDER_NGS2=0 disables (old stub behavior);
 * THEORDER_NGS2_LOG=<n> caps per-function logging (default 24); THEORDER_NGS2_STATEMODE=0
 * disables the mixer (silence only); THEORDER_NGS2_STATE=<hex> overrides the first
 * GetState/GetStateFlags word. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <stdarg.h>
#include <math.h>
#include "third_party/LibAtrac9/C/src/libatrac9.h"

#define OBJ_MAGIC 0x3253474eu /* "NGS2" */
#define MAX_VOICES 1024
#define BUFFER_INFO_SIZE 64
#define FAKE_HOST_BUFFER 0x4000
#define ERR_INVALID_VOICE_INDEX ((int32_t)0x804A0004)
#define ERR_INVALID_HANDLE ((int32_t)0x804A0001)

enum { K_SYSTEM = 1, K_RACK, K_VOICE };

/* Sampler voice state. Blocks queued by AddWaveformBlocks are "played" in real time (one
 * grain per SystemRender) without being re-mixed elsewhere; GetState reports progress. */
typedef struct {
    uint64_t data, user;
    uint32_t size, samples, left, skip, in_off, frames_done;
    int super_remain;
    uint32_t repeats;      /* SceNgs2WaveformBlock.numRepeats: 0xffffffff loops the block forever */
    uint8_t exit_loop;     /* ExitLoop param: finish the current pass, then stop */
    uint32_t skip0;       /* numSkipSamples as queued: applied again at every loop pass */
} Blk;
typedef struct {
    Blk q[16];
    unsigned head, count;
    uint64_t decoded, bytes;
    uint32_t wtype, wch, wrate;
    int playing;
    float peak;
    int16_t prev[8];
    void *dec;
    Atrac9CodecInfo info;
    unsigned carry_n, carry_pos;
    int16_t carry[2048];
    /* Output routing: one entry per output port. A port has a volume (param 0x2), a matrix
     * (param 0x3 binds one of the voice's matrices; none = channels copied), and a patch
     * destination (param 0x5; none = the system output). Matrices (param 0x1) are level tables
     * per id: rows = input channels, columns = destination channels. */
    float pvol[8];
    float pvol_cur[8];   /* smoothed toward pvol to avoid clicks when the game changes a port volume */
    int8_t pmatrix[8];
    uint8_t any_bound;     /* the game bound at least one port to a matrix */
    uint64_t pdest[8];
    uint32_t pdest_in[8];
    uint32_t mtx_n[8];
    float mtx[8][64];
    /* Bus voice (receives patched ports): the grain's accumulated input, 8 channels. */
    float *acc;
    uint32_t bus_channels;
    uint8_t is_bus;
    uint8_t acc_dirty;    /* bus received input since it was last routed */
} Samp;
typedef struct {
    uint32_t magic, kind, id, index;
    void *parent;
    uint32_t last_state_size;
    Samp *samp;
} Obj;
typedef struct { Obj base; Obj *voices[MAX_VOICES]; uint32_t max_ports; } RackObj;

enum { F_SYS_QUERY, F_SYS_CREATE, F_SYS_DESTROY, F_SYS_RENDER, F_SYS_LOCK, F_SYS_UNLOCK,
       F_RACK_QUERY, F_RACK_CREATE, F_RACK_DESTROY, F_RACK_VOICE,
       F_VOICE_CONTROL, F_VOICE_STATE, F_VOICE_FLAGS, F_VOICE_MATRIX, F_VOICE_PORT,
       F_DEC_INIT, F_DEC_TERM, F_DEC_CREATE, F_DEC_DELETE, F_DEC_DECODE, F_DEC_CLEAR, F_COUNT };
static const char *const fname[F_COUNT] = {
    "sceNgs2SystemQueryBufferSize", "sceNgs2SystemCreate", "sceNgs2SystemDestroy", "sceNgs2SystemRender",
    "sceNgs2SystemLock", "sceNgs2SystemUnlock", "sceNgs2RackQueryBufferSize", "sceNgs2RackCreate",
    "sceNgs2RackDestroy", "sceNgs2RackGetVoiceHandle", "sceNgs2VoiceControl", "sceNgs2VoiceGetState",
    "sceNgs2VoiceGetStateFlags", "sceNgs2VoiceGetMatrixInfo", "sceNgs2VoiceGetPortInfo",
    "sceAudiodecInitLibrary", "sceAudiodecTermLibrary", "sceAudiodecCreateDecoder", "sceAudiodecDeleteDecoder",
    "sceAudiodecDecode", "sceAudiodecClearContext" };

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;     /* counters and handle tables */
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER; /* keeps one call's log lines together */
static unsigned long calls[F_COUNT];
static unsigned long systems, racks, voices_made, renders, rendered_bytes, controls, control_params;
static unsigned long log_limit = 24;
static int configured;
static int ngs2_enabled = 1;      /* off only when THEORDER_NGS2=0 */
static unsigned long render_grains;
static uint32_t state_flags_override;
static int state_mode = 1;         /* mix sampler voices into the render buffer */
static int clock_enabled = 1;
static uint32_t grain_samples = 256;
static float pcm_gain = 1.25f, at9_gain = 1.25f;  /* +1.9 dB makeup on the game's own gain structure */
static int params_log;   /* THEORDER_NGS2_PARAMS=1: change log of volume/matrix/block/stream state (issue #7) */
static RackObj *rack_list[32];
static int rack_count;
static uint64_t first_render_ns, last_render_ns, last_control_ns;

static uint64_t now_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec; }
static void configure(void) {
    if (configured) return;
    const char *v = getenv("THEORDER_NGS2_LOG");
    if (v) log_limit = strtoul(v, NULL, 0);
    v = getenv("THEORDER_NGS2_STATE");
    if (v) state_flags_override = (uint32_t)strtoul(v, NULL, 0);
    v = getenv("THEORDER_NGS2");
    if (v) ngs2_enabled = atoi(v) != 0;
    v = getenv("THEORDER_NGS2_STATEMODE");
    if (v) state_mode = atoi(v) != 0;
    v = getenv("THEORDER_NGS2_CLOCK");
    if (v) clock_enabled = atoi(v) != 0;
    v = getenv("THEORDER_NGS2_PCM_GAIN");
    if (v) pcm_gain = (float)strtod(v, NULL);
    v = getenv("THEORDER_NGS2_AT9_GAIN");
    if (v) at9_gain = (float)strtod(v, NULL);
    v = getenv("THEORDER_NGS2_PARAMS");
    if (v) params_log = atoi(v);   /* 1: parameter/stream changes; 2: + per-grain level and routing lines, unbounded block log */
    configured = 1;
}
static int begin(int f) {
    pthread_mutex_lock(&lock);
    configure();
    unsigned long n = ++calls[f];
    pthread_mutex_unlock(&lock);
    return n <= log_limit;
}

static int plausible(const void *p) { uintptr_t a = (uintptr_t)p; return a >= 0x10000 && a < 0x800000000000ull; }
/* Guest memory may not be readable; a fault resumes here instead of killing the game. */
static int safe_copy(void *dst, const void *src, size_t n) {
    if (!plausible(src)) return 0;
    sigjmp_buf jump; sigjmp_buf *volatile saved = runtime_fault_recover;
    if (sigsetjmp(jump, 0)) { runtime_fault_recover = saved; return 0; }
    runtime_fault_recover = &jump;
    memcpy(dst, src, n);
    runtime_fault_recover = saved;
    return 1;
}
static int safe_zero(void *dst, size_t n) {
    if (!plausible(dst)) return 0;
    sigjmp_buf jump; sigjmp_buf *volatile saved = runtime_fault_recover;
    if (sigsetjmp(jump, 0)) { runtime_fault_recover = saved; return 0; }
    runtime_fault_recover = &jump;
    memset(dst, 0, n);
    runtime_fault_recover = saved;
    return 1;
}
static int safe_store64(void *dst, uint64_t value) {
    if (!plausible(dst)) return 0;
    sigjmp_buf jump; sigjmp_buf *volatile saved = runtime_fault_recover;
    if (sigsetjmp(jump, 0)) { runtime_fault_recover = saved; return 0; }
    runtime_fault_recover = &jump;
    memcpy(dst, &value, 8);
    runtime_fault_recover = saved;
    return 1;
}
static void safe_copy_out(void *dst, const void *src, size_t n) {
    if (!plausible(dst)) return;
    sigjmp_buf jump; sigjmp_buf *volatile saved = runtime_fault_recover;
    if (sigsetjmp(jump, 0)) { runtime_fault_recover = saved; return; }
    runtime_fault_recover = &jump;
    memcpy(dst, src, n);
    runtime_fault_recover = saved;
}
static void log_hex(const char *label, const void *p, size_t n) {
    unsigned char buf[1536];
    if (n > sizeof buf) n = sizeof buf;
    if (!p) { printf("Ngs2:   %s = NULL\n", label); return; }
    if (!safe_copy(buf, p, n)) { printf("Ngs2:   %s = %p (unreadable)\n", label, p); return; }
    printf("Ngs2:   %s @%p:", label, p);
    for (size_t i = 0; i < n; ++i) printf("%s%02x", (i & 15) ? " " : "\nNgs2:     ", buf[i]);
    putchar('\n');
}
static void log_call(int f, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e) {
    pthread_mutex_lock(&log_lock);
    printf("Ngs2: #%lu %s(0x%llx, 0x%llx, 0x%llx, 0x%llx, 0x%llx)\n", __atomic_load_n(&calls[f], __ATOMIC_RELAXED), fname[f],
           (unsigned long long)a, (unsigned long long)b, (unsigned long long)c, (unsigned long long)d, (unsigned long long)e);
}
static void log_end(void) { fflush(stdout); pthread_mutex_unlock(&log_lock); }

static Obj *new_obj(uint32_t kind, uint32_t id, uint32_t index, void *parent) {
    Obj *o = calloc(1, kind == K_RACK ? sizeof(RackObj) : 256);
    if (!o) return NULL;
    o->magic = OBJ_MAGIC; o->kind = kind; o->id = id; o->index = index; o->parent = parent;
    return o;
}
/* A handle the game passes back must be one of ours; the header is read fault-safe because
 * a wrong argument layout (or a handle from a call we do not implement) would crash here. */
static Obj *as_obj(uint64_t handle, uint32_t kind) {
    uint32_t header[2];
    if (!safe_copy(header, (const void *)(uintptr_t)handle, 8)) return NULL;
    return (header[0] == OBJ_MAGIC && header[1] == kind) ? (Obj *)(uintptr_t)handle : NULL;
}
static void fill_buffer_info(void *out, uint64_t size) {
    if (!safe_zero(out, BUFFER_INFO_SIZE)) return;
    safe_store64((char *)out + 8, size);
}
static Samp *samp_get(Obj *v) {
    if (!v->samp) {
        Samp *s = v->samp = calloc(1, sizeof(Samp));
        if (s) {
            for (int p = 0; p < 8; ++p) { s->pvol[p] = s->pvol_cur[p] = 1.0f; s->pmatrix[p] = -1; }
        }
    }
    return v->samp;
}
/* A voice that receives patched ports (or a mastering setup) keeps a per-grain input buffer. */
static float *samp_acc(Samp *s) {
    if (!s->acc) s->acc = calloc(1024u * 8u, sizeof(float));
    return s->acc;
}
/* THEORDER_NGS2_PARAMS=1: compact change log of volume/matrix/port params, queued blocks and stream
 * progress, for issue #7 (voice volume, music mute, ambience fading). */
static const char *voice_id(Obj *v) {
    static char text[32];
    if (!v) return "?";
    snprintf(text, sizeof text, "%x:%u", v->parent ? ((Obj *)v->parent)->id : 0u, v->index);
    return text;
}

/* ATRAC9 voice: up to `want` samples of the block, decoded frame by frame (the block is a run of superframes). */
static uint32_t at9_pull(Samp *s, Blk *b, int16_t *out, uint32_t want) {
    const unsigned ch = (unsigned)s->info.channels;
    const uint32_t fs = (uint32_t)s->info.frameSamples;
    uint32_t got = 0;
    while (got < want) {
        if (s->carry_pos >= s->carry_n) {
            s->carry_pos = s->carry_n = 0;
            if (b->in_off >= b->size || !ch || ch > 8 || fs * ch > sizeof s->carry / sizeof *s->carry) break;
            unsigned char in[4096];
            const uint32_t avail = b->size - b->in_off, n = avail < sizeof in ? avail : (uint32_t)sizeof in;
            if (!safe_copy(in, (const char *)(uintptr_t)(b->data + b->in_off), n)) { b->in_off = b->size; break; }
            int used = 0;
            if (Atrac9Decode(s->dec, in, s->carry, &used) != 0 || used <= 0) { b->in_off = b->size; break; }
            b->in_off += (uint32_t)used; b->super_remain -= used;
            if (++b->frames_done >= (uint32_t)s->info.framesInSuperframe) {
                if (b->super_remain > 0) b->in_off += (uint32_t)b->super_remain;
                b->super_remain = s->info.superframeSize; b->frames_done = 0;
            }
            s->carry_n = fs;
            if (b->skip) { const uint32_t k = b->skip < fs ? b->skip : fs; b->skip -= k; s->carry_pos = k; }
            continue;
        }
        uint32_t k = s->carry_n - s->carry_pos;
        if (k > want - got) k = want - got;
        memcpy(out + (size_t)got * ch, s->carry + (size_t)s->carry_pos * ch, (size_t)k * ch * sizeof(int16_t));
        s->carry_pos += k; got += k;
    }
    return got;
}
/* One grain (SystemRender) of a sampler voice: consumes `frames` samples from its queued blocks
 * into the interleaved channel buffer `vbuf` (PCM blocks: bytes/sample = 2*channels, channels
 * 1/2/6/8; ATRAC9 voices: type 0x40). Returns the channel count, 0 when nothing was rendered.
 * Called with `lock` held. */
static float last_mix_peak;
static unsigned last_mix_channels;
static float vbuf[1024 * 8];
static int samp_render(Obj *v, uint32_t frames) {
    Samp *s = v->samp;
    if (!s) return 0;
    static int16_t tmp[1024 * 8];
    uint32_t done = 0; int mixed = 0; unsigned channels = 0;
    while (done < frames && s->count) {
        Blk *b = &s->q[s->head % 16];
        const uint32_t k = (s->dec && (s->wrate == 24000 || s->wrate == 12000)) ? 48000u / s->wrate : 1u;
        uint32_t take = (frames - done) < b->left ? (frames - done) : b->left;
        if (k > 1) { take = (frames - done) / k; if (take > b->left) take = b->left; if (!take) break; }
        const uint32_t out_take = take * k;
        unsigned ch = 0, bps = 0; uint32_t got = 0;
        if (out_take > 1024) break;
        if (s->dec) {
            ch = (unsigned)s->info.channels;
            if (k > 1 && ch >= 1 && ch <= 8) {
                static int16_t in[1024 * 8];
                const uint32_t gi = at9_pull(s, b, in, take);
                for (uint32_t j = 0; j < gi; ++j)
                    for (uint32_t r = 0; r < k; ++r)
                        for (unsigned c = 0; c < ch; ++c) {
                            const int cur = in[(size_t)j * ch + c], pv = s->prev[c];
                            tmp[((size_t)j * k + r) * ch + c] = (int16_t)(pv + (cur - pv) * (int)(r + 1) / (int)k);
                        }
                if (gi) for (unsigned c = 0; c < ch; ++c) s->prev[c] = in[(size_t)(gi - 1) * ch + c];
                got = gi * k;
            } else got = at9_pull(s, b, tmp, take);
        } else {
            bps = b->samples ? b->size / b->samples : 0;
            ch = (bps && !(bps & 1)) ? bps / 2 : 0;
            if (ch != 1 && ch != 2 && ch != 6 && ch != 8) ch = 0;
            if (ch) {
                const uint32_t pos = b->samples - b->left;
                if (safe_copy(tmp, (const char *)(uintptr_t)(b->data + (uint64_t)pos * bps), (size_t)take * bps)) got = take;
            }
        }
        if (ch && got) {
            const float g = s->dec ? at9_gain : pcm_gain;
            for (uint32_t i = 0; i < got; ++i) {
                float *o = vbuf + (size_t)(done + i) * ch;
                for (unsigned c = 0; c < ch; ++c) {
                    const float f = tmp[(size_t)i * ch + c] / 32768.0f * g;
                    o[c] = f;
                    const float a = f < 0 ? -f : f;
                    if (a > s->peak) s->peak = a;
                    if (a > last_mix_peak) last_mix_peak = a;
                }
            }
            mixed = 1; channels = ch;
        }
        b->left -= take; done += out_take; s->decoded += take; s->bytes += (uint64_t)take * (bps ? bps : 2u * (ch ? ch : 1u));
        if (!b->left) {
            if (b->repeats && !b->exit_loop) {   /* loop the block: the decoder keeps its overlap, so the join is seamless */
                if (b->repeats != 0xffffffffu) --b->repeats;
                b->left = b->samples; b->in_off = 0; b->frames_done = 0; b->skip = b->skip0; b->super_remain = s->dec ? s->info.superframeSize : 0;
                s->carry_n = s->carry_pos = 0;
            } else { ++s->head; --s->count; s->carry_n = s->carry_pos = 0; }
        }
    }
    return mixed ? (int)channels : 0;
}
/* Applies a voice's output ports to one grain of `ch` interleaved channels: every port scales its
 * input by the port volume, maps input channels to destination channels through the port's matrix
 * (none: channels copied, mono to both fronts) and adds the result to the patched bus voice's
 * input or, unpatched, to the 8-channel system mix. Called with `lock` held. */
static void samp_route(Obj *v, const float *buf, int ch, uint32_t frames, float *mix) {
    Samp *s = v->samp;
    if (!s) return;
    const Obj *rack = v->parent;
    int ports = 8;
    if (rack && rack->kind == K_RACK && (((const RackObj *)rack)->max_ports & 0x100u)) ports = ((const RackObj *)rack)->max_ports & 0xffu ? (int)(((const RackObj *)rack)->max_ports & 0xffu) : 1;
    for (int p = 0; p < ports; ++p) {
        const float target = s->pvol[p];
        const float start = s->pvol_cur[p];
        const float delta = target - start;
        if (start == 0.0f && target == 0.0f) continue;
        float *out = mix;
        Obj *dest = s->pdest[p] ? as_obj(s->pdest[p], K_VOICE) : NULL;
        if (dest && dest != v) {
            Samp *ds = samp_get(dest);
            float *acc = ds ? samp_acc(ds) : NULL;
            if (acc) { ds->is_bus = 1; ds->acc_dirty = 1; out = acc; }
        }
        const int m = s->pmatrix[p];
        uint32_t cols = 0; const float *mtx = NULL;
        if (m >= 0) {
            /* a bound matrix the game has not written yet (or one sized for other channel counts)
             * is silent: the game binds all seven ports at init and writes only the ones in use */
            if (!s->mtx_n[m] || s->mtx_n[m] % (uint32_t)ch || s->mtx_n[m] / (uint32_t)ch > 8) continue;
            cols = s->mtx_n[m] / (uint32_t)ch; mtx = s->mtx[m];
        } else if (s->any_bound) {
            /* the game binds the ports it uses; once any port is bound, an unbound port is silent */
            continue;
        }
        for (uint32_t f = 0; f < frames; ++f) {
            const float *in = buf + (size_t)f * ch;
            float *o = out + (size_t)f * 8;
            const float gain = start + delta * ((float)(f + 1) / (float)frames);
            for (int c = 0; c < ch; ++c) {
                const float sample = in[c] * gain;
                if (mtx) { for (uint32_t k2 = 0; k2 < cols; ++k2) o[k2] += sample * mtx[(size_t)c * cols + k2]; }
                else if (ch == 1) { o[0] += sample; o[1] += sample; }
                else if (c < 8) o[c] += sample;
            }
        }
        s->pvol_cur[p] = target;
    }
}

/* ---- libSceNgs2 ---- */
static ABI int32_t ngs2_system_query(const void *option, void *out) {
    int trace = begin(F_SYS_QUERY);
    if (trace) { log_call(F_SYS_QUERY, (uintptr_t)option, (uintptr_t)out, 0, 0, 0); log_hex("option", option, 64); log_end(); }
    fill_buffer_info(out, FAKE_HOST_BUFFER);
    return 0;
}
static ABI int32_t ngs2_system_create(const void *option, const void *buffer, void *out) {
    int trace = begin(F_SYS_CREATE);
    Obj *o = new_obj(K_SYSTEM, 0, 0, NULL);
    { uint32_t w[10]; if (safe_copy(w, option, sizeof w) && w[8] > 0 && w[8] <= 4096) grain_samples = w[8]; }
    if (trace) { log_call(F_SYS_CREATE, (uintptr_t)option, (uintptr_t)buffer, (uintptr_t)out, 0, 0); log_hex("option", option, 64); log_hex("bufferInfo", buffer, BUFFER_INFO_SIZE); printf("Ngs2:   -> system handle %p\n", (void *)o); log_end(); }
    if (!o) return ERR_INVALID_HANDLE;
    pthread_mutex_lock(&lock); ++systems; pthread_mutex_unlock(&lock);
    if (!safe_store64(out, (uintptr_t)o)) return ERR_INVALID_HANDLE;
    return 0;
}
static ABI int32_t ngs2_system_destroy(uint64_t handle, void *out) {
    int trace = begin(F_SYS_DESTROY);
    if (trace) { log_call(F_SYS_DESTROY, handle, (uintptr_t)out, 0, 0, 0); log_end(); }
    safe_zero(out, BUFFER_INFO_SIZE);
    return 0;
}
/* SceNgs2RenderBufferInfo starts with { void *buffer; size_t bufferSize; ... } (32-byte stride). */
static ABI int32_t ngs2_system_render(uint64_t handle, const void *info, uint32_t count) {
    int trace = begin(F_SYS_RENDER);
    if (trace) { log_call(F_SYS_RENDER, handle, (uintptr_t)info, count, 0, 0); log_hex("renderBufferInfo[]", info, (count && count < 4) ? count * 32u : 128u); log_end(); }
    pthread_mutex_lock(&lock); ++renders; last_render_ns = now_ns(); if (!first_render_ns) first_render_ns = last_render_ns; pthread_mutex_unlock(&lock);
    for (uint32_t i = 0; i < count && i < 16; ++i) {
        uint64_t entry[2];
        if (!safe_copy(entry, (const char *)info + (size_t)i * 32, 16)) break;
        void *buffer = (void *)(uintptr_t)entry[0]; uint64_t size = entry[1];
        if (!plausible(buffer) || !size || size > (1u << 20)) continue;
        if (runtime_memory_is_mapped((uintptr_t)buffer, size) && safe_zero(buffer, (size_t)size)) {
            pthread_mutex_lock(&lock); rendered_bytes += size; pthread_mutex_unlock(&lock);
        }
        /* statemode: the first buffer (8 channels of float, one grain) receives the system mix:
         * pass 1 renders every playing sampler voice and routes its ports into the bus voices
         * (patched destinations) or the mix; pass 2 routes each bus voice's accumulated input
         * through its own ports into the mix. */
        if (i == 0 && state_mode == 1 && grain_samples && grain_samples <= 1024 && size == (uint64_t)grain_samples * 8 * 4) {
            __atomic_add_fetch(&render_grains, 1, __ATOMIC_RELAXED);
            static float mix[1024 * 8];
            int any = 0; int voices_rendered = 0;
            static unsigned stage_tick;   /* grains with audio; the stage lines print once per 375 */
            pthread_mutex_lock(&lock);
            memset(mix, 0, (size_t)size);
            for (int r = 0; r < rack_count; ++r)
                for (int v = 0; v < MAX_VOICES; ++v) {
                    Obj *o = rack_list[r]->voices[v];
                    if (o && o->samp && o->samp->acc) memset(o->samp->acc, 0, (size_t)grain_samples * 8 * sizeof(float));
                }
            for (int r = 0; r < rack_count; ++r)
                for (int v = 0; v < MAX_VOICES; ++v) {
                    Obj *o = rack_list[r]->voices[v];
                    Samp *s = o ? o->samp : NULL;
                    if (!s || !s->count || !s->playing) continue;
                    const int ch = samp_render(o, grain_samples);
                    if (ch) {
                        if (params_log >= 2 && (stage_tick + 1u) % 375u == 0u) {
                            float vp = 0; for (size_t k = 0; k < (size_t)grain_samples * (size_t)ch; ++k) { const float a = vbuf[k] < 0 ? -vbuf[k] : vbuf[k]; if (a > vp) vp = a; }
                            char vid[32]; snprintf(vid, sizeof vid, "%s", voice_id(o));
                            printf("Ngs2:   voice %s ch=%d raw %.3f vols %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f bound %d %d %d %d %d %d %d %d levels %u %u %u %u %u %u %u %u dest0=%s\n", vid, ch, vp,
                                   s->pvol[0], s->pvol[1], s->pvol[2], s->pvol[3], s->pvol[4], s->pvol[5], s->pvol[6], s->pvol[7],
                                   (int)s->pmatrix[0], (int)s->pmatrix[1], (int)s->pmatrix[2], (int)s->pmatrix[3], (int)s->pmatrix[4], (int)s->pmatrix[5], (int)s->pmatrix[6], (int)s->pmatrix[7],
                                   s->mtx_n[0], s->mtx_n[1], s->mtx_n[2], s->mtx_n[3], s->mtx_n[4], s->mtx_n[5], s->mtx_n[6], s->mtx_n[7],
                                   s->pdest[0] ? voice_id(as_obj(s->pdest[0], K_VOICE)) : "-");
                        }
                        samp_route(o, vbuf, ch, grain_samples, mix); any = 1; last_mix_channels = (unsigned)ch; ++voices_rendered;
                    }
                }
            /* Busses feed busses (reverb -> submixer -> mastering): route each one once its input is
             * complete, repeating until no bus received new input after it was routed. */
            if (params_log >= 2 && (stage_tick + 1u) % 375u == 0u) {
                float p1 = 0; for (size_t k = 0; k < (size_t)grain_samples * 8; ++k) { const float a = mix[k] < 0 ? -mix[k] : mix[k]; if (a > p1) p1 = a; }
                printf("Ngs2:   after voices: mix peak %.3f\n", p1);
            }
            for (int sweep = 0; sweep < 8; ++sweep) {
                int routed = 0;
                for (int r = 0; r < rack_count; ++r)
                    for (int v = 0; v < MAX_VOICES; ++v) {
                        Obj *o = rack_list[r]->voices[v];
                        Samp *s = o ? o->samp : NULL;
                        if (s && s->is_bus && s->acc && s->acc_dirty) {
                            if (params_log >= 2 && (stage_tick + 1u) % 375u == 0u) {
                                float ap = 0; for (size_t k = 0; k < (size_t)grain_samples * 8; ++k) { const float a = s->acc[k] < 0 ? -s->acc[k] : s->acc[k]; if (a > ap) ap = a; }
                                printf("Ngs2:   bus %s sweep=%d acc peak %.3f vols %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f matrix0=%d levels=%u\n", voice_id(o), sweep, ap,
                                       s->pvol[0], s->pvol[1], s->pvol[2], s->pvol[3], s->pvol[4], s->pvol[5], s->pvol[6], s->pvol[7], (int)s->pmatrix[0], s->pmatrix[0] >= 0 ? s->mtx_n[s->pmatrix[0]] : 0u);
                            }
                            s->acc_dirty = 0; samp_route(o, s->acc, 8, grain_samples, mix); routed = 1;
                            if (params_log >= 2 && (stage_tick + 1u) % 375u == 0u) {
                                float p2 = 0; for (size_t k = 0; k < (size_t)grain_samples * 8; ++k) { const float a = mix[k] < 0 ? -mix[k] : mix[k]; if (a > p2) p2 = a; }
                                printf("Ngs2:     -> mix peak now %.3f\n", p2);
                            }
                        }
                    }
                if (!routed) break;
            }
            if (any) ++stage_tick;
            const float peak = last_mix_peak;
            pthread_mutex_unlock(&lock);
            if (any) {
                float mix_peak = 0.0f;
                for (size_t k = 0; k < (size_t)grain_samples * 8; ++k) {
                    const float a = mix[k] < 0 ? -mix[k] : mix[k]; if (a > mix_peak) mix_peak = a;
                    mix[k] = mix[k] > 1.0f ? 1.0f : mix[k] < -1.0f ? -1.0f : mix[k];
                }
                safe_copy_out(buffer, mix, (size_t)size);
                static unsigned logged, grains_logged;
                if (logged < 5) { ++logged; printf("Ngs2: mixed PCM into render buffer (%u channel source, peak so far %.3f)\n", last_mix_channels, peak); fflush(stdout); }
                /* THEORDER_NGS2_PARAMS: level check every ~2 s of audio: voice peak before routing, mix
                 * peak before clamping and the RMS of each of the 8 mix channels (after clamping). */
                if (params_log && ++grains_logged % 375 == 0) {
                    printf("Ngs2: grain %u voices=%d raw peak %.3f mix peak %.3f rms", grains_logged, voices_rendered, peak, mix_peak);
                    for (int c = 0; c < 8; ++c) { double e = 0; for (size_t f = 0; f < grain_samples; ++f) e += (double)mix[f * 8 + c] * mix[f * 8 + c]; printf(" %.3f", sqrt(e / grain_samples)); }
                    putchar('\n');
                }
            }
        }
    }
    return 0;
}
static ABI int32_t ngs2_system_lock(uint64_t handle) {
    int trace = begin(F_SYS_LOCK);
    if (trace) { log_call(F_SYS_LOCK, handle, 0, 0, 0, 0); log_end(); }
    return 0;
}
static ABI int32_t ngs2_system_unlock(uint64_t handle) {
    int trace = begin(F_SYS_UNLOCK);
    if (trace) { log_call(F_SYS_UNLOCK, handle, 0, 0, 0, 0); log_end(); }
    return 0;
}
static ABI int32_t ngs2_rack_query(uint32_t rack_id, const void *option, void *out) {
    int trace = begin(F_RACK_QUERY);
    if (trace) { log_call(F_RACK_QUERY, rack_id, (uintptr_t)option, (uintptr_t)out, 0, 0); log_end(); }
    fill_buffer_info(out, FAKE_HOST_BUFFER);
    return 0;
}
static ABI int32_t ngs2_rack_create(uint64_t system, uint32_t rack_id, const void *option, const void *buffer, void *out) {
    int trace = begin(F_RACK_CREATE);
    Obj *parent = as_obj(system, K_SYSTEM);
    Obj *o = new_obj(K_RACK, rack_id, 0, parent);
    if (o) {
        /* SceNgs2RackOption { size, name[16], flags, maxGrainSamples, maxVoices, maxInputDelayBlocks,
         * maxMatrices, maxPorts, ... }: words 8..11 of the option; ports beyond maxPorts do not exist. */
        uint32_t words[12] = { 0 };
        if (safe_copy(words, option, sizeof words)) {
            ((RackObj *)o)->max_ports = 0x100u | (words[11] <= 8 ? words[11] : 8);   /* 0x100: option read; low byte = maxPorts */
            if (params_log) printf("Ngs2: rack 0x%x maxGrain=%u maxVoices=%u maxMatrices=%u maxPorts=%u\n", rack_id, words[7], words[8], words[10], words[11]);
        }
    }
    if (trace) { log_call(F_RACK_CREATE, system, rack_id, (uintptr_t)option, (uintptr_t)buffer, (uintptr_t)out); printf("Ngs2:   -> rack handle %p (rackId 0x%x)%s\n", (void *)o, rack_id, parent ? "" : " [system handle not one of ours]"); log_end(); }
    if (!o) return ERR_INVALID_HANDLE;
    pthread_mutex_lock(&lock); ++racks; if (rack_count < 32) rack_list[rack_count++] = (RackObj *)o; pthread_mutex_unlock(&lock);
    if (!safe_store64(out, (uintptr_t)o)) return ERR_INVALID_HANDLE;
    return 0;
}
static ABI int32_t ngs2_rack_destroy(uint64_t handle, void *out) {
    int trace = begin(F_RACK_DESTROY);
    if (trace) { log_call(F_RACK_DESTROY, handle, (uintptr_t)out, 0, 0, 0); log_end(); }
    safe_zero(out, BUFFER_INFO_SIZE);
    return 0;
}
static ABI int32_t ngs2_rack_voice(uint64_t rack_handle, uint32_t index, void *out) {
    int trace = begin(F_RACK_VOICE);
    RackObj *rack = (RackObj *)as_obj(rack_handle, K_RACK);
    Obj *voice = NULL;
    if (rack && index < MAX_VOICES) {
        pthread_mutex_lock(&lock);
        if (!rack->voices[index]) { rack->voices[index] = new_obj(K_VOICE, rack->base.id, index, rack); if (rack->voices[index]) ++voices_made; }
        voice = rack->voices[index];
        pthread_mutex_unlock(&lock);
    }
    if (trace) { log_call(F_RACK_VOICE, rack_handle, index, (uintptr_t)out, 0, 0); printf("Ngs2:   -> voice handle %p%s\n", (void *)voice, rack ? "" : " [rack handle not one of ours]"); log_end(); }
    if (!rack) return ERR_INVALID_HANDLE;
    if (!voice) return ERR_INVALID_VOICE_INDEX;
    if (!safe_store64(out, (uintptr_t)voice)) return ERR_INVALID_HANDLE;
    return 0;
}
/* SceNgs2VoiceParamHead: { uint16_t size; int16_t next; uint32_t id; }, `next` is the byte offset of
 * the next head (0 ends the list). */
static ABI int32_t ngs2_voice_control(uint64_t handle, const void *list) {
    int trace = begin(F_VOICE_CONTROL);
    if (trace) log_call(F_VOICE_CONTROL, handle, (uintptr_t)list, 0, 0, 0);
    const char *p = (const char *)list;
    unsigned long params = 0;
    static unsigned blocks_shown;   /* bounds the per-block diagnostics */
    Obj *voice = as_obj(handle, K_VOICE);
    for (int i = 0; i < 32 && p; ++i) {
        uint16_t head[4];
        if (!safe_copy(head, p, 8)) break;
        uint16_t size = head[0]; int16_t next = (int16_t)head[1]; uint32_t id = (uint32_t)head[2] | ((uint32_t)head[3] << 16);
        ++params;
        if (voice && (id == 0x40010001u || id == 0x10000001u) && size >= 32) { /* sampler AddWaveformBlocks: { head, data, flags, numBlocks, aBlock } */
            uint64_t ptrs[4];
            if (safe_copy(ptrs, p, 32)) {
                uint32_t fl_nb[2]; memcpy(fl_nb, (const char *)ptrs + 16, 8);
                const uint32_t nb = fl_nb[1] < 8 ? fl_nb[1] : 8;
                for (uint32_t bi = 0; bi < nb; ++bi) {
                    unsigned char blk[32];
                    if (!safe_copy(blk, (const char *)(uintptr_t)ptrs[3] + 32u * bi, 32)) break;
                    uint32_t off, sz, smp; uint64_t user;
                    memcpy(&off, blk, 4); memcpy(&sz, blk + 4, 4); memcpy(&smp, blk + 16, 4); memcpy(&user, blk + 24, 8);
                    if (!smp && sz) smp = sz / 12u;
                    uint32_t skip = 0, word8 = 0; memcpy(&skip, blk + 12, 4); memcpy(&word8, blk + 8, 4);
                    pthread_mutex_lock(&lock);
                    Samp *sp = samp_get(voice);
                    const int queued = sp && sp->count < 16;
                    if (queued) {
                        sp->q[(sp->head + sp->count) % 16] = (Blk){ ptrs[1] + off, user, sz, smp, smp, skip, 0, 0, sp->dec ? sp->info.superframeSize : 0, word8, 0, skip };
                        ++sp->count;
                    }
                    pthread_mutex_unlock(&lock);
                    if (params_log && (!queued || params_log >= 2 || blocks_shown++ < 80))
                        printf("Ngs2: block %s %s off=%u size=%u samples=%u repeats=%u skip=%u flags=%u nb=%u\n", voice_id(voice),
                               queued ? "queued" : "DROPPED(queue full)", off, sz, smp, word8, skip, fl_nb[0], nb);
                }
            }
        }
        if (voice && ((id & 0xffff0000u) == 0x40010000u || (id & 0xffff0000u) == 0x10000000u) &&
            id != 0x40010000u && id != 0x40010001u && id != 0x10000000u && id != 0x10000001u) {
            /* other sampler params: waveform address (02), frame offset (03), exit loop (04: finish the current pass),
               pitch ratio (05: the game writes 1.0 to every voice), envelope, distortion, ... none of which change the
               decoded samples at the values the game uses */
            uint32_t w[2] = { 0, 0 }; safe_copy(w, p + 8, 8);
            if (id == 0x40010004u || id == 0x10000004u) {
                pthread_mutex_lock(&lock);
                Samp *sp = samp_get(voice);
                if (sp && sp->count) sp->q[sp->head % 16].exit_loop = 1;
                pthread_mutex_unlock(&lock);
            }
            if (params_log) {   /* first few occurrences of each distinct id, so a rare exit-loop is still visible */
                static uint32_t seen_id[16]; static unsigned seen_n[16]; unsigned k;
                for (k = 0; k < 16 && seen_id[k] && seen_id[k] != id; ++k) {}
                if (k < 16 && seen_n[k]++ < 4) { seen_id[k] = id; printf("Ngs2: param %s SAMPLER id=%x size=%u words=%08x %08x\n", voice_id(voice), id, size, w[0], w[1]); }
            }
        }
        if (voice && (id == 0x40010000u || id == 0x10000000u) && size >= 24) { /* sampler setup: waveform type, channels, rate, ATRAC9 config (big-endian u32) */
            uint32_t f[4] = { 0, 0, 0, 0 };
            if (safe_copy(f, p + 8, 16)) {
                pthread_mutex_lock(&lock);
                Samp *sp = samp_get(voice);
                if (sp) {
                    if (sp->dec) { Atrac9ReleaseHandle(sp->dec); sp->dec = NULL; }
                    sp->count = 0; sp->head = 0; sp->carry_n = sp->carry_pos = 0; sp->decoded = sp->bytes = 0; sp->playing = 0;
                    sp->wtype = f[0]; sp->wch = f[1]; sp->wrate = f[2]; memset(sp->prev, 0, sizeof sp->prev);
                    /* the routing (port volumes, matrices, patches) stays as the game set it: it binds the
                     * ports once per voice and re-sets the waveform for every new sound */
                    if (f[0] == 0x40) {
                        unsigned char cfg[4] = { (unsigned char)(f[3] >> 24), (unsigned char)(f[3] >> 16), (unsigned char)(f[3] >> 8), (unsigned char)f[3] };
                        void *h = Atrac9GetHandle();
                        if (h && Atrac9InitDecoder(h, cfg) == 0) { sp->dec = h; Atrac9GetCodecInfo(h, &sp->info); }
                        else if (h) Atrac9ReleaseHandle(h);
                    }
                    if (params_log)
                        printf("Ngs2: setup %s type=%x ch=%u rate=%u config=%08x -> %s | bound %d %d %d %d %d %d %d %d dest0=%s\n", voice_id(voice), f[0], f[1], f[2], f[3],
                               sp->dec ? "ATRAC9 decoder" : f[0] == 0x40 ? "ATRAC9 DECODER FAILED (config rejected)" : "PCM",
                               (int)sp->pmatrix[0], (int)sp->pmatrix[1], (int)sp->pmatrix[2], (int)sp->pmatrix[3], (int)sp->pmatrix[4], (int)sp->pmatrix[5], (int)sp->pmatrix[6], (int)sp->pmatrix[7],
                               sp->pdest[0] ? voice_id(as_obj(sp->pdest[0], K_VOICE)) : "-");
                }
                pthread_mutex_unlock(&lock);
            }
        }
        if (voice && id == 0x2u && size >= 16) { /* PortVolume {port, float level}: gain of one output port */
            uint32_t w[2] = { 0, 0 };
            if (safe_copy(w, p + 8, 8) && w[0] < 8) {
                float lv = 1.0f; memcpy(&lv, &w[1], 4);
                pthread_mutex_lock(&lock);
                Samp *sp = samp_get(voice);
                const int changed = sp && sp->pvol[w[0]] != lv;
                if (sp) sp->pvol[w[0]] = lv;
                pthread_mutex_unlock(&lock);
                if (changed && params_log) printf("Ngs2: param %s VOLUME port=%u vol=%.3f\n", voice_id(voice), w[0], (double)lv);
            }
        }
        if (voice && id == 0x1u && size >= 24) { /* MatrixLevels {matrixId, numLevels, float *levels}: rows = input channels */
            uint32_t w[2] = { 0, 0 }; uint64_t lp = 0; float lev[64];
            if (safe_copy(w, p + 8, 8) && safe_copy(&lp, p + 16, 8) && w[0] < 8 && w[1] && w[1] <= 64 && lp > 0x10000 &&
                safe_copy(lev, (const void *)(uintptr_t)lp, (size_t)w[1] * 4)) {
                pthread_mutex_lock(&lock);
                Samp *sp = samp_get(voice);
                const int changed = sp && (sp->mtx_n[w[0]] != w[1] || memcmp(sp->mtx[w[0]], lev, (size_t)w[1] * 4));
                if (sp) { memcpy(sp->mtx[w[0]], lev, (size_t)w[1] * 4); sp->mtx_n[w[0]] = w[1]; }
                pthread_mutex_unlock(&lock);
                if (changed && params_log) {
                    printf("Ngs2: param %s MATRIX id=%u count=%u [", voice_id(voice), w[0], w[1]);
                    for (uint32_t k = 0; k < w[1] && k < 16; ++k) printf("%s%.2f", k ? " " : "", (double)lev[k]);
                    puts("]");
                }
            }
        }
        if (voice && id == 0x3u && size >= 16) { /* PortMatrix {port, matrixId}: which matrix a port uses */
            uint32_t w[2] = { 0, 0 };
            if (safe_copy(w, p + 8, 8) && w[0] < 8) {
                pthread_mutex_lock(&lock);
                Samp *sp = samp_get(voice);
                const int changed = sp && sp->pmatrix[w[0]] != (int8_t)w[1];
                if (sp) { sp->pmatrix[w[0]] = (int8_t)(int32_t)w[1]; sp->any_bound = 1; }
                pthread_mutex_unlock(&lock);
                if (changed && params_log) printf("Ngs2: param %s PORTMATRIX port=%u matrix=%d\n", voice_id(voice), w[0], (int32_t)w[1]);
            }
        }
        if (voice && id == 0x5u && size >= 24) { /* Patch {port, destInputId, destHandle}: where a port's output goes */
            uint32_t w[2] = { 0, 0 }; uint64_t dest = 0;
            if (safe_copy(w, p + 8, 8) && safe_copy(&dest, p + 16, 8) && w[0] < 8) {
                pthread_mutex_lock(&lock);
                Samp *sp = samp_get(voice);
                const int changed = sp && (sp->pdest[w[0]] != dest || sp->pdest_in[w[0]] != w[1]);
                if (sp) { sp->pdest[w[0]] = dest; sp->pdest_in[w[0]] = w[1]; }
                pthread_mutex_unlock(&lock);
                if (changed && params_log) {
                    char source[32]; snprintf(source, sizeof source, "%s", voice_id(voice)); /* voice_id() reuses its buffer */
                    printf("Ngs2: param %s PATCH port=%u input=%u dest=%s\n", source, w[0], w[1],
                           dest ? voice_id(as_obj(dest, K_VOICE)) : "(system output)");
                }
            }
        }
        if (voice && params_log && id == 0x7u && size >= 24) { /* Callback {handler, callbackData, flags}: block notifications */
            uint64_t handler = 0, data = 0; uint32_t fl[2] = { 0, 0 };
            if (safe_copy(&handler, p + 8, 8) && safe_copy(&data, p + 16, 8) && safe_copy(fl, p + 24, 8))
                printf("Ngs2: param %s CALLBACK handler=%llx data=%llx flags=%u\n", voice_id(voice),
                       (unsigned long long)handler, (unsigned long long)data, fl[0]);
        }
        if (voice && id == 0x30000000u && size >= 16) { /* MasteringSetup {numInputChannels, flags}: a bus voice */
            uint32_t w[2] = { 0, 0 };
            if (safe_copy(w, p + 8, 8)) {
                pthread_mutex_lock(&lock);
                Samp *sp = samp_get(voice);
                if (sp) { sp->is_bus = 1; sp->bus_channels = w[0]; samp_acc(sp); }
                pthread_mutex_unlock(&lock);
                if (params_log) printf("Ngs2: param %s MASTERING inputs=%u flags=%u\n", voice_id(voice), w[0], w[1]);
            }
        }
        if (voice && params_log && (id & 0xffffff00u) == 0x30000000u && id != 0x30000000u) { /* other mastering params: gain, limiter, output... */
            uint32_t w[4] = { 0, 0, 0, 0 }; safe_copy(w, p + 8, size >= 24 ? 16 : 8);
            float f0 = 0.0f, f1 = 0.0f;
            memcpy(&f0, &w[0], sizeof f0);
            memcpy(&f1, &w[1], sizeof f1);
            printf("Ngs2: param %s MASTERING id=%x words=%08x %08x %08x %08x (f0=%.3f f1=%.3f)\n", voice_id(voice), id, w[0], w[1], w[2], w[3],
                   (double)f0, (double)f1);
        }
        if (voice && id == 0x6u && size >= 12) { /* voice event: payload 0 starts playing, anything else stops */
            uint32_t ev = 0;
            if (safe_copy(&ev, p + 8, 4)) {
                pthread_mutex_lock(&lock);
                Samp *sp = samp_get(voice);
                if (sp) {
                    if (ev == 0) sp->playing = 1;
                    else { sp->playing = 0; sp->count = 0; sp->head = 0; sp->carry_n = sp->carry_pos = 0; }
                }
                pthread_mutex_unlock(&lock);
            }
        }
        if (trace) { printf("Ngs2:   param[%d] size=%u next=%d id=0x%x\n", i, size, next, id); log_hex("body", p, size < 256 ? size : 256); }
        if (!next) break;
        p += next;
    }
    pthread_mutex_lock(&lock); ++controls; control_params += params; last_control_ns = now_ns(); pthread_mutex_unlock(&lock);
    if (trace) log_end();
    return 0;
}
static uint32_t voice_flag_bits(Obj *v) {
    uint32_t f = state_flags_override;
    /* flagscan found the game keeps an ATRAC9 voice alive when GetStateFlags has bit 2 set. */
    if (v && v->samp && v->samp->playing && v->samp->count && v->samp->wtype == 0x40) f |= 2u;
    return f;
}
static ABI int32_t ngs2_voice_state(uint64_t handle, void *out, uint64_t size) {
    int trace = begin(F_VOICE_STATE);
    if (trace) { log_call(F_VOICE_STATE, handle, (uintptr_t)out, size, 0, 0); log_end(); }
    Obj *voice = as_obj(handle, K_VOICE);
    if (voice) voice->last_state_size = (uint32_t)size;
    if (out && size && size <= 256) safe_zero(out, (size_t)size);
    if (out && size >= 4) { const uint32_t f = voice_flag_bits(voice); if (f) safe_copy_out(out, &f, 4); }
    /* Streaming-voice state is 0x30 or 0x38 bytes; +8 the game copies as decoded progress. statemode reports
     * the sampler's real decoded-sample count so the stream loop advances. */
    if (voice && clock_enabled && out && size >= 48) {
        if (state_mode == 1) {
            uint64_t addr = 0, user = 0, dec = 0, size_bytes = 0; uint32_t queued = 0;
            pthread_mutex_lock(&lock);
            if (voice->samp) {
                Samp *sp = voice->samp;
                dec = sp->decoded; size_bytes = sp->bytes; queued = sp->count;
                if (sp->count) { const Blk *b = &sp->q[sp->head % 16]; addr = b->data; user = b->user; }
            }
            pthread_mutex_unlock(&lock);
            static unsigned state_log;
            if (params_log && ++state_log % (params_log >= 2 ? 10 : 60) == 0)
                printf("Ngs2: state %s count=%u decoded=%llu bytes=%llu head=%llx flags=%x\n", voice_id(voice), queued,
                       (unsigned long long)dec, (unsigned long long)size_bytes, (unsigned long long)addr, voice_flag_bits(voice));
            const uint32_t rack_id = voice->parent ? ((const Obj *)voice->parent)->id : 0u;
            if (rack_id == 0x1000u) {
                /* Standard sampler state: flags, envelope, peak, decoded samples,
                 * decoded bytes, user data, waveform address. */
                float env = 1.0f, peak = 0.0f;
                if (voice->samp) peak = voice->samp->peak;
                safe_copy_out((char *)out + 4, &env, sizeof env);
                safe_copy_out((char *)out + 8, &peak, sizeof peak);
                safe_copy_out((char *)out + 0x10, &dec, 8);
                safe_copy_out((char *)out + 0x18, &size_bytes, 8);
                safe_copy_out((char *)out + 0x20, &user, 8);
                safe_copy_out((char *)out + 0x28, &addr, 8);
            } else {
                safe_copy_out((char *)out + 8, &addr, 8);
                safe_copy_out((char *)out + 0x10, &dec, 8);
                safe_copy_out((char *)out + 0x18, &size_bytes, 8);
                safe_copy_out((char *)out + 0x20, &user, 8);
                safe_copy_out((char *)out + 0x28, &queued, 4);
            }
        } else {
            uint64_t decoded = (uint64_t)render_grains * grain_samples;
            safe_copy_out((char *)out + 8, &decoded, 8);
        }
    }
    return 0;
}
static ABI int32_t ngs2_voice_flags(uint64_t handle, void *out) {
    int trace = begin(F_VOICE_FLAGS);
    if (trace) { log_call(F_VOICE_FLAGS, handle, (uintptr_t)out, 0, 0, 0); log_end(); }
    safe_zero(out, 4);
    if (out) { const uint32_t f = voice_flag_bits(as_obj(handle, K_VOICE)); if (f) safe_copy_out(out, &f, 4); }
    return 0;
}
static ABI int32_t ngs2_voice_matrix(uint64_t handle, uint32_t matrix, void *out, uint64_t size) {
    int trace = begin(F_VOICE_MATRIX);
    if (trace) { log_call(F_VOICE_MATRIX, handle, matrix, (uintptr_t)out, size, 0); log_end(); }
    /* SceNgs2VoiceMatrixInfo { u32 numLevels; float aLevel[64] } (the game asks 0x104 bytes): the levels
     * matrix `matrix` last received with param 0x1, so a read-modify-write sees its own values. */
    Obj *voice = as_obj(handle, K_VOICE);
    if (!out || size < 4 || size > 1024) return 0;
    pthread_mutex_lock(&lock);
    Samp *sp = voice ? voice->samp : NULL;
    const uint32_t id = matrix < 8 ? matrix : 0;
    const uint32_t count = sp ? sp->mtx_n[id] : 0;
    float levels[64];
    if (count) memcpy(levels, sp->mtx[id], (size_t)count * 4);
    pthread_mutex_unlock(&lock);
    safe_zero(out, (size_t)size);
    if (!count) return 0;
    const size_t bytes = (size_t)count * 4 <= (size_t)size - 4 ? (size_t)count * 4 : (size_t)size - 4;
    safe_copy_out(out, &count, 4);
    safe_copy_out((char *)out + 4, levels, bytes);
    return 0;
}
static ABI int32_t ngs2_voice_port(uint64_t handle, uint32_t port, void *out, uint64_t size) {
    int trace = begin(F_VOICE_PORT);
    if (trace) { log_call(F_VOICE_PORT, handle, port, (uintptr_t)out, size, 0); log_end(); }
    /* SceNgs2VoicePortInfo { s32 matrixId; float volume; u32 numDelaySamples; u32 destInputId;
     * SceNgs2Handle destHandle } (24 bytes) as the game last set it. */
    Obj *voice = as_obj(handle, K_VOICE);
    if (!out || size < 24) { if (out && size && size <= 256) safe_zero(out, (size_t)size); return 0; }
    pthread_mutex_lock(&lock);
    Samp *sp = voice ? voice->samp : NULL;
    int32_t matrix_id = -1; float volume = 1.0f; uint32_t input = 0; uint64_t dest = 0;
    if (sp && port < 8) { matrix_id = sp->pmatrix[port]; volume = sp->pvol[port]; input = sp->pdest_in[port]; dest = sp->pdest[port]; }
    pthread_mutex_unlock(&lock);
    uint32_t info[6] = { (uint32_t)matrix_id, 0, 0, input, (uint32_t)dest, (uint32_t)(dest >> 32) };
    memcpy(&info[1], &volume, 4);
    safe_copy_out(out, info, 24);
    return 0;
}

/* ---- libSceAudiodec ---- */
static ABI int32_t audiodec_init(uint64_t a, uint64_t b, uint64_t c) {
    if (begin(F_DEC_INIT)) { log_call(F_DEC_INIT, a, b, c, 0, 0); log_hex("arg0", (const void *)(uintptr_t)a, 32); log_end(); }
    return 0;
}
static ABI int32_t audiodec_term(uint64_t a) {
    if (begin(F_DEC_TERM)) { log_call(F_DEC_TERM, a, 0, 0, 0, 0); log_end(); }
    return 0;
}
static void *dec9[256];
static Atrac9CodecInfo dec9info[256];
static unsigned char dec9cfg[256][4];
static unsigned dec9count[256];
static uint64_t dec_ctrl[256];   /* slot -> ctrl pointer the game passes to every Audiodec call */
static int dec_lookup(uint64_t arg) {
    if (arg < 256 && dec9[arg]) return (int)arg;
    for (int i = 1; i < 256; ++i) if (dec_ctrl[i] == arg && dec9[i]) return i;
    return -1;
}
/* The game invokes Decode/Delete as (0, ctrl, ...): the ctrl pointer CreateDecoder received arrives
 * in the second argument. Accept either position and return the resolved ctrl pointer. */
static int dec_lookup_args(uint64_t a, uint64_t b, uint64_t *ctrl) {
    int h = dec_lookup(a);
    if (h >= 0) { *ctrl = a; return h; }
    h = b ? dec_lookup(b) : -1;
    if (h >= 0) *ctrl = b;
    return h;
}
/* sceAudiodecCreateDecoder(ctrl, type, opt): ctrl = { param*, bsi*, au*, pcm* }. Returns 0 on
 * success (the game passes the same ctrl pointer to every later call); also builds an ATRAC9
 * decoder and fills the BSI info the game reads back. */
static ABI int32_t audiodec_create(uint64_t a, uint64_t b, uint64_t c) {
    static int next_handle;
    int h = __atomic_add_fetch(&next_handle, 1, __ATOMIC_RELAXED);
    if (h < 256) {
        dec_ctrl[h] = a;
        uint64_t q[2] = { 0, 0 }; uint32_t pw[3] = { 0, 0, 0 };
        if (safe_copy(q, (const void *)(uintptr_t)a, 16) && q[0] && safe_copy(pw, (const void *)(uintptr_t)q[0], 12)) {
            memcpy(dec9cfg[h], &pw[2], 4);
            void *d = Atrac9GetHandle();
            if (d && Atrac9InitDecoder(d, dec9cfg[h]) == 0) {
                dec9[h] = d; Atrac9GetCodecInfo(d, &dec9info[h]);
                if (q[1]) {
                    uint32_t bsi[6] = { (uint32_t)dec9info[h].channels, pw[2], (uint32_t)dec9info[h].superframeSize, (uint32_t)dec9info[h].framesInSuperframe, (uint32_t)dec9info[h].superframeSize, 0 };
                    safe_copy_out((char *)(uintptr_t)q[1] + 4, bsi, sizeof bsi);
                }
            } else if (d) Atrac9ReleaseHandle(d);
        }
    }
    /* log_call holds log_lock until log_end: never lock it again in between (that self-deadlocked
     * the stream thread on the first decoder at 3D scene entry and froze every traced call). */
    if (begin(F_DEC_CREATE)) {
        log_call(F_DEC_CREATE, a, b, c, 0, 0);
        if (h < 256) printf("Ngs2: Audiodec create h=%d cfg=%02x%02x%02x%02x ok=%d ch=%d rate=%d super=%d frames=%d fs=%d\n", h, dec9cfg[h][0], dec9cfg[h][1], dec9cfg[h][2], dec9cfg[h][3], dec9[h] != NULL, dec9info[h].channels, dec9info[h].samplingRate, dec9info[h].superframeSize, dec9info[h].framesInSuperframe, dec9info[h].frameSamples);
        log_end();
    }
    return 0;   /* SDK contract: 0 = success; the decoder is tracked by ctrl pointer */
}
/* sceAudiodecDecode(handle, ctrl): ctrl = {param*, bsi*, au*, pcm*}; au {+8 ptr, +0x10 size},
 * pcm {+8 ptr, +0x10 capacity}. One call decodes one ATRAC9 superframe; au.size becomes the bytes
 * consumed and pcm.size the bytes produced (interleaved s16). */
static ABI int32_t audiodec_decode_k(uint64_t arg1, uint64_t arg2, uint64_t arg3) {
    int trace = begin(F_DEC_DECODE);
    if (trace) { log_call(F_DEC_DECODE, arg1, arg2, arg3, 0, 0); }
    uint64_t ctrl = arg1;
    int h = dec_lookup_args(arg1, arg2, &ctrl);
    if (h < 0) {
        if (trace) { printf("Ngs2: Audiodec decode: no decoder for (0x%llx, 0x%llx)\n", (unsigned long long)arg1, (unsigned long long)arg2); log_end(); }
        return (int32_t)0x80630001;
    }
    if (trace) log_end();
    if (!ctrl) return (int32_t)0x80630001;
    uint64_t q[4];
    if (!safe_copy(q, (const void *)(uintptr_t)ctrl, sizeof q) || !q[2] || !q[3]) return (int32_t)0x80630001;
    unsigned char au[24], pc[24];
    if (!safe_copy(au, (const void *)(uintptr_t)q[2], 24) || !safe_copy(pc, (const void *)(uintptr_t)q[3], 24)) return (int32_t)0x80630001;
    uint64_t ain, pout; uint32_t asz, pcap;
    memcpy(&ain, au + 8, 8); memcpy(&asz, au + 16, 4); memcpy(&pout, pc + 8, 8); memcpy(&pcap, pc + 16, 4);
    const Atrac9CodecInfo *ci = &dec9info[h];
    const uint32_t sf = (uint32_t)ci->superframeSize;
    const uint32_t outb = (uint32_t)(ci->frameSamples * ci->channels * ci->framesInSuperframe * 2);
    if (!ain || !pout || asz < sf || pcap < outb || sf > 4096 || outb > 32768) return (int32_t)0x80630011;
    unsigned char in[4096]; static __thread short pcm[8192 * 2];
    if (!safe_copy(in, (const void *)(uintptr_t)ain, sf)) return (int32_t)0x80630001;
    uint32_t used = 0; int fsz = ci->frameSamples * ci->channels;
    for (int f = 0; f < ci->framesInSuperframe; ++f) {
        int u = 0;
        if (Atrac9Decode(dec9[h], in + used, pcm + f * fsz, &u) != 0 || u <= 0) { memset(pcm + f * fsz, 0, (size_t)fsz * 2); u = (int)(sf / ci->framesInSuperframe); }
        used += (uint32_t)u;
    }
    used = sf;   /* a decode call always consumes the whole superframe (padding included) */
    safe_copy_out((void *)(uintptr_t)pout, pcm, outb);
    safe_copy_out((char *)(uintptr_t)q[2] + 16, &used, 4);
    safe_copy_out((char *)(uintptr_t)q[3] + 16, &outb, 4);
    {   unsigned hc = __atomic_add_fetch(&dec9count[h], 1, __ATOMIC_RELAXED);
        if (hc <= 3 || (hc & (hc - 1)) == 0) { pthread_mutex_lock(&log_lock); printf("Ngs2: Audiodec decode h=%llu count=%u in=%u used=%u out=%u\n", (unsigned long long)h, hc, asz, used, outb); fflush(stdout); pthread_mutex_unlock(&log_lock); }
    }
    return 0;
}
/* sceAudiodecDeleteDecoder(ctrl) (NID Tp+ZEy69mLk per ps4libdoc, not a stream restart): release the
 * decoder so a later CreateDecoder that reuses the ctrl pointer does not resolve to a stale slot. */
static ABI int32_t audiodec_delete(uint64_t a, uint64_t b) {
    if (begin(F_DEC_DELETE)) { log_call(F_DEC_DELETE, a, b, 0, 0, 0); log_end(); }
    uint64_t ctrl;
    int h = dec_lookup_args(a, b, &ctrl);
    if (h < 0) return (int32_t)0x80630001;
    if (dec9[h]) Atrac9ReleaseHandle(dec9[h]);
    dec9[h] = NULL; dec_ctrl[h] = 0; dec9count[h] = 0;
    return 0;
}
static ABI int32_t audiodec_clear(uint64_t a) {
    if (begin(F_DEC_CLEAR)) { log_call(F_DEC_CLEAR, a, 0, 0, 0, 0); log_end(); }
    return 0;
}

static const struct { const char *nid; void *function; } exports[] = {
    { "pgFAiLR5qT4", ngs2_system_query }, { "koBbCMvOKWw", ngs2_system_create }, { "u-WrYDaJA3k", ngs2_system_destroy },
    { "i0VnXM-C9fc", ngs2_system_render }, { "gThZqM5PYlQ", ngs2_system_lock }, { "JXRC5n0RQls", ngs2_system_unlock },
    { "0eFLVCfWVds", ngs2_rack_query }, { "cLV4aiT9JpA", ngs2_rack_create }, { "lCqD7oycmIM", ngs2_rack_destroy },
    { "MwmHz8pAdAo", ngs2_rack_voice }, { "uu94irFOGpA", ngs2_voice_control }, { "-TOuuAQ-buE", ngs2_voice_state },
    { "rEh728kXk3w", ngs2_voice_flags }, { "jjBVvPN9964", ngs2_voice_matrix }, { "WCayTgob7-o", ngs2_voice_port },
    { "VjhsmxpcezI", audiodec_init }, { "h5jSB2QIDV0", audiodec_term }, { "O3f1sLMWRvs", audiodec_create },
    { "KHXHMDLkILw", audiodec_decode_k }, { "Tp+ZEy69mLk", audiodec_delete }, { "6Vf9WTLDoss", audiodec_clear },
};
/* Names look like "NID#library"; only libSceNgs2 and libSceAudiodec are claimed here. */
uintptr_t runtime_ngs2_resolve(const char *name) {
    const char *hash = strchr(name, '#');
    if (!hash) return 0;
    pthread_mutex_lock(&lock); configure(); pthread_mutex_unlock(&lock);
    if (!ngs2_enabled) return 0;
    if (strcmp(hash + 1, "libSceNgs2") && strcmp(hash + 1, "libSceAudiodec")) return 0;
    size_t n = (size_t)(hash - name);
    for (size_t i = 0; i < sizeof exports / sizeof *exports; ++i)
        if (strlen(exports[i].nid) == n && !strncmp(name, exports[i].nid, n)) return (uintptr_t)exports[i].function;
    if (!strcmp(hash + 1, "libSceAudiodec")) printf("Ngs2: IMPORT %s -> NOT handled\n", name);
    return 0;
}
void runtime_ngs2_report(void) {
    if (!ngs2_enabled) { printf("Runtime: Ngs2 module off (THEORDER_NGS2=0)\n"); return; }
    printf("Runtime: Ngs2 systems=%lu, racks=%lu, voices=%lu, controls=%lu (%lu params), renders=%lu (%lu bytes silenced)\n",
           systems, racks, voices_made, controls, control_params, renders, rendered_bytes);
    for (int f = 0; f < F_COUNT; ++f) if (calls[f]) printf("Runtime: Ngs2 calls %s=%lu\n", fname[f], calls[f]);
    if (first_render_ns) printf("Runtime: Ngs2 timeline: first render +0 ms, last VoiceControl +%lld ms, last render +%lld ms (state override 0x%x)\n", (long long)(last_control_ns - first_render_ns) / 1000000, (long long)(last_render_ns - first_render_ns) / 1000000, state_flags_override);
    for (int r = 0; r < rack_count; ++r)
        for (int v = 0; v < MAX_VOICES; ++v) {
            Obj *o = rack_list[r]->voices[v];
            if (o && o->samp && o->samp->playing)
                printf("Runtime: Ngs2 sampler voice rack=0x%x index=%d type=0x%x ch=%u rate=%u decoded=%llu queued=%u peak=%.3f\n",
                       rack_list[r]->base.id, v, o->samp->wtype, o->samp->wch, o->samp->wrate,
                       (unsigned long long)o->samp->decoded, o->samp->count, (double)o->samp->peak);
        }
}
