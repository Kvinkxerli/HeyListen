/* nn::audio: an HLE of the audio renderer at the API level, and its output.

   The game builds its sound graph through nn::audio calls on objects it owns (VoiceType, SubMixType, FinalMixType,
   SplitterType, DeviceSinkType, MemoryPoolType, effect types): each gets our handle in its first 8 bytes (AU_MAGIC,
   kind, index). A mixer thread renders one audio frame (240 samples at 48 kHz) every 5 ms:
     voices (PCM16, PCM float, DSP-ADPCM; resampled by sample rate x pitch, voice volume)
       -> their destination mix or splitter (per channel pair volumes)
       -> sub mixes in dependency order (sub mix volume, then to their destination)
       -> the final mix (volume) -> the device sink (its channel map: 5.1 as it is to a 5.1 device, else down to stereo)
       -> waveOut
   and signals the renderer event the game's audio thread waits on. Effects run on their mix after its voices: the
   I3DL2 and standard reverbs, delay and biquad filter (ours, see below; splitter destinations' biquads too); aux
   effects pass through. Played sample counts and released wave buffers go back to the game as on hardware.
   The game's parameter changes take effect together at RequestUpdateAudioRenderer, and volume changes ramp over a
   frame, as the console's renderer does them (see "parameter updates").
   HOS_AUDIO_DUMP=<file.wav>: also write what is played (checking without speakers); HOS_AUDIO=0: silence;
   HOS_AUDIO_DEVICE=<n>: that waveOut device first; HOS_AUDIO_MUTE=1: the device fed at volume 0 (test runs);
   HOS_AUDIO_CHANNELS=2 or 6: stereo or 5.1 whatever the default output has and the Insert menu's Audio output say
   (see au_speakers); HOS_AUDIO_CENTRE=0: no centre spread into the front pair in a 5.1 mix (see au_spread_centre). */
#include "hos.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#ifdef _WIN32
#include <mmreg.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#else
#include "hos_sdl.h"
#endif
#include "hos_paths.h"   /* (the game folder: hookshot_options.ini, au_menu_output) */
#include "../gpu/vk/vk_opt_ids.h"   /* (the Insert menu's Volume: HL_OPT_VOLUME) */
int rx_option(int id, int otherwise);

void hos_system_event_init(uint64_t key, int autoclear);
void hos_system_event_signal(uint64_t key);

#define FRAME 240            /* samples per audio frame (5 ms at 48 kHz) */
#define RATE 48000
#define AU_MAGIC 0x41554448u /* the high word of our handles in the game's objects */
#define MAX_VOICES 512
#define MAX_MIXES 96
#define MAX_SPLITTERS 128
#define MAX_SPLIT_DESTS 32
#define MAX_CH 8             /* channels of a voice */
#define MAX_BUF 24           /* buffers of a mix */
#define MAX_WB 32            /* queued wave buffers per voice */
#define MAX_REL 128

enum { K_VOICE = 1, K_MIX, K_SPLITTER, K_SINK, K_POOL, K_EFFECT, K_CONFIG };
enum { FMT_INVALID, FMT_PCM8, FMT_PCM16, FMT_PCM24, FMT_PCM32, FMT_FLOAT, FMT_ADPCM };
enum { PLAY_STARTED, PLAY_STOPPED, PLAY_PAUSED };
enum { DEST_NONE, DEST_MIX, DEST_SPLITTER };
typedef struct { uint64_t buffer, size; int32_t start, end; int loop; uint64_t context; } WB;

typedef struct {
    int used, released, final_mix, buffers;    /* (released: by the game, until the next update applies it) */
    float volume;
    int dest_kind, dest;                       /* (sub mixes) */
    float to[MAX_BUF][MAX_BUF];                /* [src buffer][dst buffer] volume to the destination mix */
    float buf[MAX_BUF][FRAME];
    int depth;                                 /* (processing order: deeper first) */
} Mix;

typedef struct {
    int used, released, channels, dests;
    int dest_mix[MAX_SPLIT_DESTS];
    float vol[MAX_SPLIT_DESTS][MAX_CH][MAX_BUF];
    float ramp[MAX_SPLIT_DESTS][MAX_CH][MAX_BUF];   /* the volumes the last frame ended with */
    int bq_on[MAX_SPLIT_DESTS][2];             /* each destination's two biquad filters (SetSplitterBiquadFilterParameter;
                                                  the voices keep their states: sbq_z) */
    float bq_b[MAX_SPLIT_DESTS][2][3], bq_a[MAX_SPLIT_DESTS][2][2];
} Splitter;

typedef struct {
    int used, released, rate, channels, format, state;
    uint64_t guest, param;                     /* the VoiceType; AdpcmParameter */
    int16_t coefs[16];                         /* ADPCM coefficients, copied when acquired (the game reuses the
                                                  parameter memory) */
    float volume, pitch;
    int dest_kind, dest;
    float vol[MAX_CH][MAX_BUF];                /* to the destination mix */
    float ramp_volume, ramp_vol[MAX_CH][MAX_BUF];   /* the volumes the last frame ended with (ramped to the above) */
    int snap;                                  /* started or a new destination: no ramp from the old volumes */
    uint64_t wb[MAX_WB];                       /* queued WaveBuffer*, oldest first (their identity) */
    WB wbc[MAX_WB];                            /* and their contents when appended */
    int nwb, pending_wb;                       /* (pending: appended, not yet applied by an update) */
    uint64_t rel[MAX_REL];                     /* released, for GetReleasedWaveBuffer */
    int nrel, nrel_seen;                       /* (seen: the first nrel_seen, released by the last update) */
    int64_t played;
    int64_t pos;                               /* sample frame within the current wave buffer */
    int started_wb;                            /* the current one's start was set up */
    double frac;
    float prev[MAX_CH], cur[MAX_CH];           /* resampler: the last two source frames */
    int16_t yn1, yn2;                          /* ADPCM history (mono) */
    int bq_on[2];                              /* the voice's two biquad filters (BiquadFilterParameter, Q14) */
    float bq_b[2][3], bq_a[2][2], bq_z[2][MAX_CH][2];
    float sbq_z[MAX_SPLIT_DESTS][2][MAX_CH][2];   /* its splitter destinations' biquad states */
    int dropped;
} Voice;

static CRITICAL_SECTION lock;
static int lock_ready;
static Voice voices[MAX_VOICES];
static Mix mixes[MAX_MIXES];
static Splitter splitters[MAX_SPLITTERS];
static int sink_mix = -1, sink_n;
static float lim_in = 1.0f, lim_out = 1.0f, lim_threshold = 1.0f, lim_env = 1.0f;   /* the light limiter */
static int lim_enabled;
static int8_t sink_in[8];

static void au_lock(void) {
    if (!lock_ready) { InitializeCriticalSection(&lock); lock_ready = 1; }
    EnterCriticalSection(&lock);
}
static void au_unlock(void) { LeaveCriticalSection(&lock); }

static void put_handle(uint64_t obj, int kind, int index) {
    if (obj) G64(obj) = (uint64_t)AU_MAGIC << 32 | (uint64_t)kind << 24 | (uint32_t)index;
}
static int au_trace = -1;   /* HOS_AUDIO_TRACE=1: the graph setup calls */
#define AUT(...) do { if (au_trace < 0) au_trace = getenv("HOS_AUDIO_TRACE") != NULL; if (au_trace) hos_log(__VA_ARGS__); } while (0)
static int get_handle(uint64_t obj, int kind) {
    if (!obj) return -1;
    const uint64_t h = G64(obj);
    if ((uint32_t)(h >> 32) != AU_MAGIC || (int)((h >> 24) & 0xFF) != kind) return -1;
    return (int)(h & 0xFFFFFF);
}
static int pool_index(uint64_t obj);   /* (a memory pool's handle, checked against the pool table: below) */
static float farg(Ctx *c, int n) {
    float f;
    memcpy(&f, &c->vreg[n][0], 4);
    return f;
}
/* The game's objects, by the handle in their first word; what the game released (until an update applies it) no
   longer counts. */
static int voice_index(uint64_t obj) {
    const int i = get_handle(obj, K_VOICE);
    return i >= 0 && i < MAX_VOICES && voices[i].used && !voices[i].released ? i : -1;
}
static Voice *voice_of(uint64_t obj) {
    const int i = voice_index(obj);
    return i >= 0 ? &voices[i] : NULL;
}
static int mix_index(uint64_t obj) {
    const int i = get_handle(obj, K_MIX);
    return i >= 0 && i < MAX_MIXES && mixes[i].used && !mixes[i].released ? i : -1;
}
static Mix *mix_of(uint64_t obj) {
    const int i = mix_index(obj);
    return i >= 0 ? &mixes[i] : NULL;
}
static int splitter_index(uint64_t obj) {
    const int i = get_handle(obj, K_SPLITTER);
    return i >= 0 && i < MAX_SPLITTERS && splitters[i].used && !splitters[i].released ? i : -1;
}
static Splitter *splitter_of(uint64_t obj) {
    const int i = splitter_index(obj);
    return i >= 0 ? &splitters[i] : NULL;
}

/* ---- wave buffers ---------------------------------------------------------------------------------------------
   nn::audio::WaveBuffer: buffer @0, size @8, startSampleOffset @0x10, endSampleOffset @0x14, loop @0x18,
   isEndOfStream @0x19, pContext @0x20 (AdpcmContext: predScale, history[2]), contextSize @0x28. Copied when
   appended (TOTK appends every buffer through one struct it refills); the pointer is only its identity for
   GetReleasedWaveBuffer. */
static WB read_wb(uint64_t p) {
    WB w;
    w.buffer = G64(p);
    w.size = G64(p + 8);
    w.start = (int32_t)G32(p + 0x10);
    w.end = (int32_t)G32(p + 0x14);
    w.loop = *(uint8_t *)GP(p + 0x18);
    w.context = G64(p + 0x20);
    return w;
}

/* one source frame (all channels) of the voice's current wave buffer at sample frame s; 0 when out of range */
static void adpcm_seek(Voice *v, const WB *w);
static int16_t adpcm_sample(Voice *v, const WB *w, int64_t s) {
    /* 8-byte frames of 14 samples: a header byte (coefficient pair index in 4-6, scale exponent in 0-3), then
       nibbles high first. Decoded in order: s must follow the previous call (adpcm_seek resets it). */
    const uint8_t *data = (const uint8_t *)GP(w->buffer);
    const int64_t frame = s / 14, in = s % 14;
    if ((uint64_t)(frame * 8 + 8) > w->size) return 0;
    const uint8_t header = data[frame * 8];
    const uint8_t byte = data[frame * 8 + 1 + in / 2];
    int nibble = in & 1 ? byte & 0xF : byte >> 4;
    if (nibble >= 8) nibble -= 16;
    const int idx = (header >> 4) & 7, scale = 1 << (header & 0xF);
    const int c1 = v->coefs[idx * 2], c2 = v->coefs[idx * 2 + 1];
    int32_t val = ((nibble * scale) << 11) + c1 * v->yn1 + c2 * v->yn2;
    val = (val + 1024) >> 11;
    if (val > 32767) val = 32767;
    if (val < -32768) val = -32768;
    v->yn2 = v->yn1;
    v->yn1 = (int16_t)val;
    return (int16_t)val;
}
static void adpcm_seek(Voice *v, const WB *w) {
    if (w->context) {   /* AdpcmContext { u16 predScale; s16 history[2]; } */
        const int16_t *ctx = (const int16_t *)GP(w->context);
        v->yn1 = ctx[1];
        v->yn2 = ctx[2];
    }
}
static void source_frame(Voice *v, const WB *w, int64_t s, float *out) {
    for (int ch = 0; ch < v->channels; ch++) out[ch] = 0;
    switch (v->format) {
    case FMT_PCM16: {
        const uint64_t off = (uint64_t)s * v->channels * 2;
        if (off + (uint64_t)v->channels * 2 > w->size) return;
        const int16_t *p = (const int16_t *)GP(w->buffer + off);
        for (int ch = 0; ch < v->channels; ch++) out[ch] = p[ch] * (1.0f / 32768.0f);
        break;
    }
    case FMT_FLOAT: {
        const uint64_t off = (uint64_t)s * v->channels * 4;
        if (off + (uint64_t)v->channels * 4 > w->size) return;
        const float *p = (const float *)GP(w->buffer + off);
        for (int ch = 0; ch < v->channels; ch++) out[ch] = p[ch];
        break;
    }
    case FMT_PCM8: {
        const uint64_t off = (uint64_t)s * v->channels;
        if (off + (uint64_t)v->channels > w->size) return;
        const int8_t *p = (const int8_t *)GP(w->buffer + off);
        for (int ch = 0; ch < v->channels; ch++) out[ch] = p[ch] * (1.0f / 128.0f);
        break;
    }
    case FMT_ADPCM:
        out[0] = adpcm_sample(v, w, s) * (1.0f / 32768.0f);
        break;
    default:
        break;
    }
}

static void release_wb(Voice *v, uint64_t wb) {
    if (v->nrel == MAX_REL) {
        memmove(v->rel, v->rel + 1, (size_t)(MAX_REL - 1) * sizeof v->rel[0]);
        v->nrel--;
        if (v->nrel_seen) v->nrel_seen--;
    }
    v->rel[v->nrel++] = wb;
}

/* the next source frame of the voice into v->cur; 0 when it ran out of wave buffers */
static int next_source_frame(Voice *v) {
    for (int guard = 0; guard < MAX_WB + 1; guard++) {
        if (!v->nwb) return 0;
        const WB w = v->wbc[0];
        if (!v->started_wb) {
            v->pos = w.start;
            v->started_wb = 1;
            if (v->format == FMT_ADPCM) {
                adpcm_seek(v, &w);
                for (int64_t s = (w.start / 14) * 14; s < w.start; s++) adpcm_sample(v, &w, s);   /* (mid-frame start) */
            }
        }
        if (v->pos < w.end) {
            float f[MAX_CH];
            source_frame(v, &w, v->pos, f);
            memcpy(v->cur, f, sizeof f);
            v->pos++;
            v->played++;
            return 1;
        }
        if (w.loop) {   /* (looping: back to the start, the same buffer stays) */
            v->started_wb = 0;
            if (w.end <= w.start) return 0;
            continue;
        }
        /* this buffer is done: released for the game */
        release_wb(v, v->wb[0]);
        memmove(v->wb, v->wb + 1, (size_t)(v->nwb - 1) * sizeof v->wb[0]);
        memmove(v->wbc, v->wbc + 1, (size_t)(v->nwb - 1) * sizeof v->wbc[0]);
        v->nwb--;
        v->started_wb = 0;
    }
    return 0;
}

/* ---- I3DL2 reverb (on a sub mix: its input buffers in place to its output buffers) ------------------------------
   Parameters as the game sets them (gains in millibels, times as nn::TimeSpan); the processing is ours, a small
   feedback delay network in the I3DL2 spirit: a pre-delay line feeding early reflection taps, then 4 delay lines
   (Hadamard feedback, high-frequency damping from the HF decay ratio), wet = room gain x (reflections + late),
   out = dry gain x in + wet. HOS_AUDIO_NO_REVERB=1: left out (dry).
   The standard reverb (AddReverb, Ocarina's) runs through the same network: linear gains, wet = out gain x (early
   gain x reflections + late gain x reverb gain x late), its early mode spacing the reflection taps (none for
   NoEarlyReflection) and its late mode sizing the lines; coloration darkens the late tail. */
#define MAX_EFFECTS 16
#define REV_PRE (RATE / 2)          /* pre-delay line: 0.5 s */
#define REV_LINE 4096               /* each late line, at most ~85 ms */
typedef struct {
    int used, mix, enabled, n, seq;            /* (seq: the order effects were added, the order they run in) */
    int standard, early_mode, late_mode;       /* (standard: a ReverbType, its gains linear) */
    float early_gain, late_gain, out_gain, coloration, reverb_gain;
    int8_t in[MAX_CH], out[MAX_CH];
    float room, room_hf, refl, reverb, hf_ratio, diffusion, density, hf_ref, dry;   /* (mB for the gains) */
    int64_t decay_ns, refl_delay_ns, late_delay_ns;
    float pre[REV_PRE];
    int pre_pos;
    float line[4][REV_LINE];
    int pos[4], len[4];
    float lp[4];                    /* damping filter states */
} Reverb;
static Reverb reverbs[MAX_EFFECTS];
static float mb_gain(float mb) { return powf(10.0f, mb / 2000.0f); }
static void reverb_frame(Reverb *rv, Mix *m) {
    static int off = -1;
    if (off < 0) off = getenv("HOS_AUDIO_NO_REVERB") != NULL;
    if (off || !rv->enabled || rv->n <= 0) return;
    static const int base_len[4] = {1559, 1617, 1491, 1422};
    /* the standard reverb's modes: early SmallRoom, LargeRoom, Hall, Cathedral, NoEarlyReflection; late Room, Hall,
       MetallicPlate, Cathedral, LongDelay (any other: Room) */
    static const float early_scale[5] = {0.5f, 1.0f, 1.3f, 1.8f, 0.0f};
    static const float late_scale[5] = {0.6f, 1.0f, 0.5f, 1.4f, 1.8f};
    const int em = rv->early_mode >= 0 && rv->early_mode < 5 ? rv->early_mode : 0;
    const int lm = rv->late_mode >= 0 && rv->late_mode < 5 ? rv->late_mode : 0;
    const float density = rv->density > 0 ? rv->density / 100.0f : 1.0f;
    for (int k = 0; k < 4; k++) {
        const int L = rv->standard ? (int)(base_len[k] * late_scale[lm]) : (int)(base_len[k] * (0.6f + 0.4f * density));
        rv->len[k] = L < 64 ? 64 : L >= REV_LINE ? REV_LINE - 1 : L;
        if (rv->pos[k] >= rv->len[k]) rv->pos[k] = 0;
    }
    const float decay = rv->decay_ns > 0 ? (float)rv->decay_ns / 1e9f : 1.5f;
    const float hf_ratio = rv->hf_ratio > 0.05f ? rv->hf_ratio : 0.5f;
    const float hf_ref = rv->hf_ref > 0 ? rv->hf_ref : 5000.0f;
    /* damping: a one-pole low pass whose cutoff falls with the HF decay ratio */
    const float colour = rv->standard ? 1.0f - 0.5f * fminf(fmaxf(rv->coloration, 0.0f), 1.0f) : 1.0f;
    const float cutoff = fminf(hf_ref * (0.5f + hf_ratio) * colour, 20000.0f);
    const float damp = expf(-2.0f * 3.14159265f * cutoff / RATE);
    const float room = rv->standard ? rv->out_gain : rv->room > -10000 ? mb_gain(rv->room) : 0.0f;
    const float refl = rv->standard ? (em == 4 ? 0.0f : rv->early_gain) : rv->refl > -10000 ? mb_gain(rv->refl) : 0.0f;
    const float late = rv->standard ? rv->late_gain * rv->reverb_gain : rv->reverb > -10000 ? mb_gain(rv->reverb) : 0.0f;
    const float dry = rv->dry;
    const float tap_scale = rv->standard ? early_scale[em] : 1.0f;
    /* (hookshot) the game's delays are any 64-bit TimeSpan: clamped as doubles, before they become ints, and from both
       sides (a negative late delay read before the line) */
    const double pre_f = (double)rv->refl_delay_ns * RATE / 1e9, late_f = (double)rv->late_delay_ns * RATE / 1e9;
    const int pre_d = pre_f > 0 ? (pre_f < REV_PRE / 2 - 1 ? (int)pre_f : REV_PRE / 2 - 1) : 0;
    const double late_sum = pre_d + (late_f > 0 ? late_f : 0);
    const int late_d = late_sum < REV_PRE - 1 ? (int)late_sum : REV_PRE - 1;
    float g[4];
    for (int k = 0; k < 4; k++) g[k] = powf(10.0f, -3.0f * rv->len[k] / (RATE * decay));
    static const int er_tap[6] = {113, 397, 709, 1013, 1301, 1663};
    static const float er_gain[6] = {0.84f, -0.71f, 0.62f, -0.52f, 0.43f, -0.35f};
    const float diff = rv->standard ? 1.0f : rv->diffusion > 0 ? fminf(rv->diffusion / 100.0f, 1.0f) : 1.0f;
    for (int i = 0; i < FRAME; i++) {
        float x = 0;
        for (int c = 0; c < rv->n; c++) {
            const int b = rv->in[c];
            if (b >= 0 && b < m->buffers) x += m->buf[b][i];
        }
        x /= (float)rv->n;
        if (!isfinite(x)) x = 0;   /* (a NaN would stay in the feedback lines for good) */
        rv->pre[rv->pre_pos] = x;
        float er = 0;
        for (int t = 0; t < 6; t++)
            er += er_gain[t] * rv->pre[(rv->pre_pos - pre_d - (int)(er_tap[t] * tap_scale) + 2 * REV_PRE) % REV_PRE];
        er *= 0.4f;
        const float into_late = rv->pre[(rv->pre_pos - late_d + REV_PRE) % REV_PRE];
        rv->pre_pos = (rv->pre_pos + 1) % REV_PRE;
        float o[4];
        for (int k = 0; k < 4; k++) o[k] = rv->line[k][rv->pos[k]];
        /* Hadamard mix (orthonormal), damping, decay */
        const float hm[4] = {(o[0] + o[1] + o[2] + o[3]) * 0.5f, (o[0] - o[1] + o[2] - o[3]) * 0.5f,
                             (o[0] + o[1] - o[2] - o[3]) * 0.5f, (o[0] - o[1] - o[2] + o[3]) * 0.5f};
        for (int k = 0; k < 4; k++) {
            const float v = diff * hm[k] + (1.0f - diff) * o[k];
            rv->lp[k] = v * (1.0f - damp) + rv->lp[k] * damp;
            rv->line[k][rv->pos[k]] = into_late * 0.5f + rv->lp[k] * g[k];
            rv->pos[k] = (rv->pos[k] + 1) % rv->len[k];
        }
        for (int c = 0; c < rv->n; c++) {
            const int bi = rv->in[c], bo = rv->out[c];
            if (bo < 0 || bo >= m->buffers) continue;
            const float in_s = bi >= 0 && bi < m->buffers ? m->buf[bi][i] : 0.0f;
            const float sign = (c & 1) ? -1.0f : 1.0f;
            const float l = sign * o[c % 4] + o[(c + 1) % 4] * 0.5f;
            m->buf[bo][i] = dry * in_s + room * (refl * er * sign + late * l * 0.7f);
        }
    }
}
/* ---- delay (AddDelay: an echo on a mix, its input buffers in place to its output buffers) -----------------------
   Per channel: a delay line of the time the game sets (at most the maximum it added the effect with), out = dry gain
   x in + the delayed signal; into the line goes in gain x in + feedback gain x the delayed signal, that signal mixed
   with its pair channel's by the channel spread and low passed by the low-pass amount. Our own line memory (the work
   buffer the game gives is left alone). */
#define DELAY_MAX (RATE * 2)        /* at most 2 s */
typedef struct {
    int used, mix, enabled, n, seq, max;
    int8_t in[MAX_CH], out[MAX_CH];
    int64_t time_ns;
    float in_gain, feedback, dry, spread, lowpass;
    float *line;                    /* [MAX_CH][max] */
    int pos;
    float lp[MAX_CH];
} Delay;
static Delay delays[MAX_EFFECTS];
static void delay_frame(Delay *dl, Mix *m) {
    if (!dl->enabled || dl->n <= 0 || !dl->line) return;
    const double t = (double)dl->time_ns * RATE / 1e9;
    const int d = t < 1 ? 1 : t > dl->max - 1 ? dl->max - 1 : (int)t;
    const float spread = fminf(fmaxf(dl->spread, 0.0f), 1.0f), lp = fminf(fmaxf(dl->lowpass, 0.0f), 0.99f);
    for (int i = 0; i < FRAME; i++) {
        float x[MAX_CH], y[MAX_CH];
        for (int c = 0; c < dl->n; c++) {
            const int b = dl->in[c];
            x[c] = b >= 0 && b < m->buffers ? m->buf[b][i] : 0.0f;
            if (!isfinite(x[c])) x[c] = 0;
            y[c] = dl->line[c * dl->max + (dl->pos - d + dl->max) % dl->max];
        }
        for (int c = 0; c < dl->n; c++) {
            const int pair = (c ^ 1) < dl->n ? c ^ 1 : c;
            const float fb = (1.0f - spread) * y[c] + spread * y[pair];
            dl->lp[c] = (1.0f - lp) * (dl->in_gain * x[c] + dl->feedback * fb) + lp * dl->lp[c];
            if (!isfinite(dl->lp[c])) dl->lp[c] = 0;
            dl->line[c * dl->max + dl->pos] = dl->lp[c];
            const int bo = dl->out[c];
            if (bo >= 0 && bo < m->buffers) m->buf[bo][i] = dl->dry * x[c] + y[c];
        }
        dl->pos = (dl->pos + 1) % dl->max;
    }
}

/* ---- biquad filter effect (AddBiquadFilter: on a mix's buffers, in place; the same filter as the voices') ------- */
typedef struct {
    int used, mix, enabled, on, n, seq;   /* (on: the parameter's own enable) */
    int8_t in[MAX_CH], out[MAX_CH];
    float b[3], a[2], z[MAX_CH][2];
} MixBiquad;
static MixBiquad mix_biquads[MAX_EFFECTS];
/* transposed direct form II, additive feedback (as the voices' filters); a blown-up state starts over silent */
static void biquad_block(float *x, int n, const float b[3], const float a[2], float z[2]) {
    float z0 = z[0], z1 = z[1];
    for (int i = 0; i < n; i++) {
        const float in = x[i], y = b[0] * in + z0;
        z0 = b[1] * in + a[0] * y + z1;
        z1 = b[2] * in + a[1] * y;
        x[i] = y;
    }
    if (!isfinite(z0) || !isfinite(z1)) {
        z0 = z1 = 0;
        memset(x, 0, (size_t)n * sizeof *x);
    }
    z[0] = z0;
    z[1] = z1;
}
static void mix_biquad_frame(MixBiquad *f, Mix *m) {
    if (!f->enabled || !f->on) return;
    for (int c = 0; c < f->n; c++) {
        const int bi = f->in[c], bo = f->out[c];
        if (bi < 0 || bi >= m->buffers || bo < 0 || bo >= m->buffers) continue;
        float x[FRAME];
        memcpy(x, m->buf[bi], sizeof x);
        biquad_block(x, FRAME, f->b, f->a, f->z[c]);
        memcpy(m->buf[bo], x, sizeof x);
    }
}

static int effect_seq;
static void effects_frame(int mix) {   /* a mix's effects, in the order the game added them */
    static int off = -1;   /* HOS_AUDIO_NO_EFFECTS=1: all of them left out (dry) */
    if (off < 0) off = getenv("HOS_AUDIO_NO_EFFECTS") != NULL;
    if (off) return;
    for (int last = -1;;) {
        int best = -1, kind = 0, idx = 0;
#define EFFECT_NEXT(arr, k) \
        for (int e = 0; e < MAX_EFFECTS; e++) \
            if (arr[e].used && arr[e].mix == mix && arr[e].seq > last && (best < 0 || arr[e].seq < best)) \
                best = arr[e].seq, kind = k, idx = e;
        EFFECT_NEXT(reverbs, 0)
        EFFECT_NEXT(delays, 1)
        EFFECT_NEXT(mix_biquads, 2)
#undef EFFECT_NEXT
        if (best < 0) return;
        if (kind == 0) reverb_frame(&reverbs[idx], &mixes[mix]);
        else if (kind == 1) delay_frame(&delays[idx], &mixes[mix]);
        else mix_biquad_frame(&mix_biquads[idx], &mixes[mix]);
        last = best;
    }
}

/* ---- the mixer ------------------------------------------------------------------------------------------------- */
static void render_voice(Voice *v) {
    /* (a started voice without a destination still plays, as on the DSP: its buffers run out and are released) */
    if (v->state != PLAY_STARTED) return;
    if (v->snap) {   /* (just started, or a new destination: its volumes at once) */
        v->snap = 0;
        v->ramp_volume = v->volume;
        memcpy(v->ramp_vol, v->vol, sizeof v->ramp_vol);
        memset(v->sbq_z, 0, sizeof v->sbq_z);   /* (its splitter filters start from rest too) */
        if (v->dest_kind == DEST_SPLITTER && splitters[v->dest].used)
            memcpy(splitters[v->dest].ramp, splitters[v->dest].vol, sizeof splitters[v->dest].ramp);
    }
    const double step = (double)v->rate * (v->pitch > 0 ? v->pitch : 1.0) / RATE;
    float out[MAX_CH][FRAME];
    int any = 0;
    /* volumes ramp from the last frame's to the new ones over the frame, as the console's DSP does (a jump clicks) */
    const float vol0 = v->ramp_volume, dvol = (v->volume - v->ramp_volume) / FRAME;
    for (int i = 0; i < FRAME; i++) {
        v->frac += step;
        while (v->frac >= 1.0) {
            v->frac -= 1.0;
            memcpy(v->prev, v->cur, sizeof v->prev);
            if (!next_source_frame(v)) memset(v->cur, 0, sizeof v->cur);
            else any = 1;
        }
        const float t = (float)v->frac, gain = vol0 + dvol * (float)(i + 1);
        for (int ch = 0; ch < v->channels; ch++) out[ch][i] = (v->prev[ch] + (v->cur[ch] - v->prev[ch]) * t) * gain;
    }
    v->ramp_volume = v->volume;
    (void)any;
    /* the biquad filters (transposed direct form II, as the DSP's) */
    for (int f = 0; f < 2; f++) {
        if (!v->bq_on[f]) continue;
        const float b0 = v->bq_b[f][0], b1 = v->bq_b[f][1], b2 = v->bq_b[f][2], a1 = v->bq_a[f][0], a2 = v->bq_a[f][1];
        for (int ch = 0; ch < v->channels && ch < MAX_CH; ch++) {
            float z0 = v->bq_z[f][ch][0], z1 = v->bq_z[f][ch][1];
            for (int i = 0; i < FRAME; i++) {
                const float x = out[ch][i], y = b0 * x + z0;
                z0 = b1 * x + a1 * y + z1;   /* (the denominator comes negated: a one-pole low pass is b0 = 1 - p, a1 = p) */
                z1 = b2 * x + a2 * y;
                out[ch][i] = y;
            }
            if (!isfinite(z0) || !isfinite(z1)) {   /* (blown up: silence and start over rather than a full-scale burst) */
                z0 = z1 = 0;
                memset(out[ch], 0, sizeof out[ch]);
            }
            v->bq_z[f][ch][0] = z0;
            v->bq_z[f][ch][1] = z1;
        }
    }
    if (v->dest_kind == DEST_MIX && mixes[v->dest].used) {
        Mix *m = &mixes[v->dest];
        for (int ch = 0; ch < v->channels; ch++)
            for (int b = 0; b < m->buffers; b++) {
                const float g0 = v->ramp_vol[ch][b], g1 = v->vol[ch][b];
                if (g0 == 0.0f && g1 == 0.0f) continue;
                const float dg = (g1 - g0) / FRAME;
                for (int i = 0; i < FRAME; i++) m->buf[b][i] += out[ch][i] * (g0 + dg * (float)(i + 1));
            }
    } else if (v->dest_kind == DEST_SPLITTER && splitters[v->dest].used) {
        Splitter *s = &splitters[v->dest];
        for (int d = 0; d < s->dests; d++) {
            const int mi = s->dest_mix[d];
            if (mi < 0 || !mixes[mi].used) continue;
            Mix *m = &mixes[mi];
            for (int ch = 0; ch < v->channels && ch < MAX_CH; ch++) {
                const float *src = out[ch];
                float filtered[FRAME];
                if (s->bq_on[d][0] || s->bq_on[d][1]) {   /* (this destination's filters, on a copy: per destination) */
                    memcpy(filtered, out[ch], sizeof filtered);
                    for (int f = 0; f < 2; f++)
                        if (s->bq_on[d][f]) biquad_block(filtered, FRAME, s->bq_b[d][f], s->bq_a[d][f], v->sbq_z[d][f][ch]);
                    src = filtered;
                }
                for (int b = 0; b < m->buffers; b++) {
                    const float g0 = s->ramp[d][ch][b], g1 = s->vol[d][ch][b];
                    if (g0 == 0.0f && g1 == 0.0f) continue;
                    const float dg = (g1 - g0) / FRAME;
                    for (int i = 0; i < FRAME; i++) m->buf[b][i] += src[i] * (g0 + dg * (float)(i + 1));
                }
            }
        }
    }
    memcpy(v->ramp_vol, v->vol, sizeof v->ramp_vol);   /* (splitters catch up in render_frame) */
}

/* (hookshot) Issue 82: a 5.1 device or its driver can leave the centre channel out - a headset's virtual surround, a
   soundbar in a stereo mode - and the game puts its voices, the ocarina and Link's own sounds there, so they went silent
   while music and effects played. The output section's au_spread_centre puts the centre into the front pair as well (the
   0.7071 the stereo down-mix gives it): a device that drops the centre still plays them, and a real 5.1 system keeps its
   centre, its voices a little wider. HOS_AUDIO_CENTRE=0 turns the spread off. */
static int au_centre_spread_on(void);
static inline void au_spread_centre(float out[6][FRAME], int six, int on);

static int mix_depth(int i, int guard) {   /* how many sub mixes lie between this one and the final mix */
    if (guard > MAX_MIXES || mixes[i].final_mix || mixes[i].dest_kind != DEST_MIX) return 0;
    return 1 + mix_depth(mixes[i].dest, guard + 1);
}

static void render_frame(int16_t *pcm, int channels) {   /* 240 frames of the device's 2 or 6 channels */
    for (int m = 0; m < MAX_MIXES; m++)
        if (mixes[m].used) {
            const int rows = mixes[m].buffers < 0 ? 0 : mixes[m].buffers > MAX_BUF ? MAX_BUF : mixes[m].buffers;
            memset(mixes[m].buf, 0, (size_t)rows * sizeof mixes[m].buf[0]);
        }
    for (int i = 0; i < MAX_VOICES; i++)
        if (voices[i].used) render_voice(&voices[i]);
    for (int i = 0; i < MAX_SPLITTERS; i++)   /* (the splitters' volume ramps: once a frame, whichever voices use them) */
        if (splitters[i].used)
            for (int d = 0; d < splitters[i].dests; d++)
                memcpy(splitters[i].ramp[d], splitters[i].vol[d], sizeof splitters[i].ramp[d]);
    /* sub mixes, deepest first */
    int order[MAX_MIXES], n = 0;
    for (int m = 0; m < MAX_MIXES; m++)
        if (mixes[m].used && !mixes[m].final_mix) { mixes[m].depth = mix_depth(m, 0); order[n++] = m; }
    for (int a = 0; a < n; a++)
        for (int b = a + 1; b < n; b++)
            if (mixes[order[b]].depth > mixes[order[a]].depth) { const int t = order[a]; order[a] = order[b]; order[b] = t; }
    for (int k = 0; k < n; k++) {
        Mix *s = &mixes[order[k]];
        effects_frame(order[k]);
        if (s->dest_kind != DEST_MIX || !mixes[s->dest].used) continue;
        Mix *d = &mixes[s->dest];
        for (int src = 0; src < s->buffers; src++)
            for (int dst = 0; dst < d->buffers; dst++) {
                const float g = s->to[src][dst] * s->volume;
                if (g == 0.0f) continue;
                for (int i = 0; i < FRAME; i++) d->buf[dst][i] += s->buf[src][i] * g;
            }
    }
    /* the final mix through the sink's channel map: FL FR FC LFE RL RR, as it is to a 5.1 device (the same order on
       Windows' and SDL's 5.1), else down to stereo */
    const int six = channels == 6;
    float out[6][FRAME];
    memset(out, 0, sizeof out);
    if (sink_mix >= 0 && mixes[sink_mix].used) {
        effects_frame(sink_mix);
        Mix *f = &mixes[sink_mix];
        const float g = f->volume;
        for (int k = 0; k < sink_n && k < 6; k++) {
            const int b = sink_in[k];
            if (b < 0 || b >= f->buffers) continue;
            if (six) {
                for (int i = 0; i < FRAME; i++) out[k][i] += f->buf[b][i] * g;
                continue;
            }
            const float gl = k == 0 ? 1.0f : k == 1 ? 0.0f : k == 2 ? 0.7071f : k == 4 ? 0.7071f : k == 3 ? 0.5f : 0.0f;
            const float gr = k == 1 ? 1.0f : k == 0 ? 0.0f : k == 2 ? 0.7071f : k == 5 ? 0.7071f : k == 3 ? 0.5f : 0.0f;
            for (int i = 0; i < FRAME; i++) {
                out[0][i] += f->buf[b][i] * g * gl;
                out[1][i] += f->buf[b][i] * g * gr;
            }
        }
    }
    const int nch = six ? 6 : 2;
    static int centre_spread = -1;   /* (HOS_AUDIO_CENTRE: read once, as the other switches) */
    if (centre_spread < 0) centre_spread = au_centre_spread_on();
    au_spread_centre(out, six, centre_spread);   /* (before the limiter: the added centre is limited with the rest) */
    {   /* HOS_AUDIO_STATS=1: once a second, what plays and where the signal is */
        static int stats = -1, frames;
        if (stats < 0) stats = getenv("HOS_AUDIO_STATS") != NULL;
        if (stats && ++frames % 200 == 0) {
            int started = 0, with_buffers = 0, to_mix = 0, to_split = 0;
            for (int i = 0; i < MAX_VOICES; i++) {
                const Voice *v = &voices[i];
                if (!v->used) continue;
                started += v->state == PLAY_STARTED;
                with_buffers += v->state == PLAY_STARTED && v->nwb > 0;
                to_mix += v->state == PLAY_STARTED && v->dest_kind == DEST_MIX;
                to_split += v->state == PLAY_STARTED && v->dest_kind == DEST_SPLITTER;
            }
            char b[512];
            int n = snprintf(b, sizeof b, "audio: %d voices started (%d with buffers, %d to a mix, %d to a splitter); mixes:",
                             started, with_buffers, to_mix, to_split);
            for (int m = 0; m < MAX_MIXES && n < 480; m++) {
                if (!mixes[m].used) continue;
                double e = 0;
                for (int k = 0; k < mixes[m].buffers; k++)
                    for (int i = 0; i < FRAME; i++) e += mixes[m].buf[k][i] * mixes[m].buf[k][i];
                n += snprintf(b + n, sizeof b - n, " %d%s(%d->%d v%.2f e%.3g)", m, mixes[m].final_mix ? "F" : "",
                              mixes[m].buffers, mixes[m].dest_kind == DEST_MIX ? mixes[m].dest : -1, mixes[m].volume, e);
            }
            hos_log("%s", b);
            {   /* rate x pitch of the playing voices */
                char h[512];
                int hn = snprintf(h, sizeof h, "audio:   rate/pitch:");
                for (int i = 0; i < MAX_VOICES && hn < 480; i++)
                    if (voices[i].used && voices[i].state == PLAY_STARTED)
                        hn += snprintf(h + hn, sizeof h - hn, " %d/%.3f", voices[i].rate, voices[i].pitch);
                hos_log("%s", h);
            }
            int shown = 0;
            for (int i = 0; i < MAX_VOICES && shown < 4; i++) {
                const Voice *v = &voices[i];
                if (!v->used || v->state != PLAY_STARTED) continue;
                shown++;
                int nz = 0;
                float maxv = 0;
                for (int ch = 0; ch < MAX_CH; ch++)
                    for (int k = 0; k < MAX_BUF; k++)
                        if (v->vol[ch][k] != 0) { nz++; if (fabsf(v->vol[ch][k]) > maxv) maxv = fabsf(v->vol[ch][k]); }
                if (v->dest_kind == DEST_SPLITTER && v->dest >= 0) {
                    const Splitter *sp = &splitters[v->dest];
                    for (int d = 0; d < sp->dests; d++)
                        for (int ch = 0; ch < MAX_CH; ch++)
                            for (int k = 0; k < MAX_BUF; k++)
                                if (sp->vol[d][ch][k] != 0) { nz++; if (fabsf(sp->vol[d][ch][k]) > maxv) maxv = fabsf(sp->vol[d][ch][k]); }
                }
                hos_log("audio:   voice %d fmt %d %d Hz pitch %.2f vol %.2f dest %d/%d, %d mix volumes (max %.2f), %d buffers, pos %lld, played %lld, cur %.4f",
                        i, v->format, v->rate, v->pitch, v->volume, v->dest_kind, v->dest, nz, maxv, v->nwb,
                        (long long)v->pos, (long long)v->played, v->cur[0]);
            }
        }
    }
    if (lim_enabled)   /* fast attack, ~50 ms release (one gain for every channel, so the picture does not move) */
        for (int i = 0; i < FRAME; i++) {
            float x = 0;
            for (int ch = 0; ch < nch; ch++) x = fmaxf(x, fabsf(out[ch][i]));
            x *= lim_in;
            const float want = x > lim_threshold ? lim_threshold / x : 1.0f;
            lim_env = want < lim_env ? want : lim_env + (want - lim_env) * 0.0004f;
            for (int ch = 0; ch < nch; ch++) out[ch][i] *= lim_in * lim_env * lim_out;
        }
    /* (after Hookshot 2c87e357) the Insert menu's Volume, in percent, after the limiter: heard at once, squared so its steps sound
       even (50% is about a quarter of the power, -12 dB). Ramped over the frame: a change makes no click; 100% is 1.0; 200% is a
       4.0 gain in amplitude (four times the amplitude, +12 dB, sixteen times the power), with what passes full scale saturated
       softly instead of clipped square (issue #146). */
    static float volume_gain = 1.0f;
    int percent = rx_option(HL_OPT_VOLUME, 100);
    percent = percent < 0 ? 0 : percent > 200 ? 200 : percent;
    static int volume_shown = -1;
    if (percent != volume_shown) {   // (issue #146: once per change, so a run's log shows the volume it mixed at, and
                                     // which saturation mode the mix used - the log is the only record of it)
        volume_shown = percent;
        hos_log("audio: volume %d%%%s", percent,
                percent > 100 ? " (above 100%: peaks saturate softly)"
                              : " (100% or less: peaks hard-clipped, as before the knee)");
    }
    const float want_volume = (float)percent * (float)percent / 10000.0f;
    const float volume_from = volume_gain, volume_step = (want_volume - volume_from) / FRAME;
    volume_gain = want_volume;
    for (int i = 0; i < FRAME; i++)
        for (int ch = 0; ch < nch; ch++) {
            float a = out[ch][i] * (volume_from + volume_step * (float)(i + 1)) * 32767.0f;
            if (a != a) a = 0;   /* (NaN) */
            /* (issue #146, and its follow-up: the saturation knee only above 100%. At 100% or less the sample is clipped
               exactly as it was before the knee existed (bit-identical), so a game that already peaks at full scale does
               not change. Above 100%, where peaks must be kept in check, the knee: below 0.8 of full scale the sample
               passes; above it, tanh on the excess, scaled so value and slope match at the knee and the output tends to
               full scale; the negative side mirrors it. Continuous and monotonic, and inside int16: -32767 at the most.
               The gate is the frame's target gain, so a change of volume never switches the mode mid-frame) */
            if (want_volume > 1.0f) {
                const float T = 0.8f * 32767.0f, R = 32767.0f - T;
                if (a > T) a = T + R * tanhf((a - T) / R);
                else if (a < -T) a = -(T + R * tanhf((-a - T) / R));
            } else {
                if (a > 32767.0f) a = 32767.0f;
                else if (a < -32768.0f) a = -32768.0f;
            }
            pcm[i * nch + ch] = (int16_t)a;
        }
}

/* (the output's platform parts, outside the section tests/audio_output_errors_test.c compiles with its own) */
static unsigned au_device_count(void) {
#ifdef _WIN32
    return waveOutGetNumDevs();
#else
    return 0;   /* (linux: waveOut is SDL's default device) */
#endif
}
static void au_device_name(unsigned device, char *out, size_t size) {
    snprintf(out, size, "device %u", device);
#ifdef _WIN32
    WAVEOUTCAPSA caps;
    if (waveOutGetDevCapsA(device, &caps, sizeof caps) == MMSYSERR_NOERROR) snprintf(out, size, "%s", caps.szPname);
#endif
}
static uint64_t au_ms(void) { return (uint64_t)GetTickCount64(); }
/* (hookshot) Which output Windows has as its default now (the waveOut mapper's preferred device, its number and name):
   a key that changes when the default does; 0 when unknown. A device opened as the default stays on that device when
   Windows moves its default (a Bluetooth headset gone and back), so the output section asks every second */
#ifndef DRVM_MAPPER_PREFERRED_GET
#define DRVM_MAPPER_PREFERRED_GET (0x2000 + 21)   /* (mmddk.h: DRVM_MAPPER + 21) */
#endif
static uint32_t au_default_key(void) {
#ifdef _WIN32
    DWORD id = (DWORD)-1, flags = 0;
    if (waveOutMessage((HWAVEOUT)(UINT_PTR)WAVE_MAPPER, DRVM_MAPPER_PREFERRED_GET, (DWORD_PTR)&id, (DWORD_PTR)&flags) !=
            MMSYSERR_NOERROR || id == (DWORD)-1)
        return 0;
    char name[64];
    au_device_name(id, name, sizeof name);
    uint32_t h = 2166136261u ^ id;
    for (const char *p = name; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
    return h ? h : 1;
#else
    return 0;   /* (linux: SDL follows the default device itself) */
#endif
}
/* HOS_AUDIO_MUTE=1 (test runs): the device opened and fed as for a player, at volume 0 */
static void au_opened(HWAVEOUT w) {
#ifdef _WIN32
    if (getenv("HOS_AUDIO_MUTE")) waveOutSetVolume(w, 0);
#else
    (void)w;
#endif
}
/* The default output's channels (its shared-mode mix format on Windows, SDL's default device on Linux); 2 when
   unknown. */
#ifdef _WIN32
/* (longshot) The channels of a mix format that are 5.1 speakers: its channel count when its mask names a centre and a
   pair behind or beside the player (5.1 back or side, 7.1), else 2. A device with more channels than speakers (an
   audio interface's outputs, a Scarlett's 8 with mask 0; quad without a centre; no mask at all) was counted by its
   channels: the game mixed 5.1, and what it puts in the centre (voices, the ocarina, Link's own sounds) and behind went
   to outputs nothing listens to, silent (issue 2182). As stereo, the game's own mix down keeps every sound. */
static int au_layout_channels(int channels, int extensible, unsigned long mask) {
    if (channels <= 2 || !extensible) return 2;
    const unsigned long front = 0x7, back = 0x30, side = 0x600;   /* FL FR FC; BL BR; SL SR (ksmedia.h SPEAKER_) */
    if ((mask & front) == front && ((mask & back) == back || (mask & side) == side)) return channels;
    return 2;
}
static int au_device_channels(void) {
    static const GUID clsid_enumerator = {0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};
    static const GUID iid_enumerator = {0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};
    static const GUID iid_audio_client = {0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}};
    int n = 2;
    const HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);   /* (a thread in another apartment keeps it) */
    IMMDeviceEnumerator *e = NULL;
    if (SUCCEEDED(CoCreateInstance(&clsid_enumerator, NULL, CLSCTX_ALL, &iid_enumerator, (void **)&e)) && e) {
        IMMDevice *d = NULL;
        if (SUCCEEDED(e->lpVtbl->GetDefaultAudioEndpoint(e, eRender, eConsole, &d)) && d) {
            IAudioClient *a = NULL;
            if (SUCCEEDED(d->lpVtbl->Activate(d, &iid_audio_client, CLSCTX_ALL, NULL, (void **)&a)) && a) {
                WAVEFORMATEX *mix = NULL;
                if (SUCCEEDED(a->lpVtbl->GetMixFormat(a, &mix)) && mix) {
                    const int extensible = mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
                                           (size_t)mix->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
                    const unsigned long mask = extensible ? (unsigned long)((WAVEFORMATEXTENSIBLE *)mix)->dwChannelMask : 0;
                    n = au_layout_channels(mix->nChannels, extensible, mask);
                    if (n != mix->nChannels)
                        hos_log("audio: the default output has %d channels but not 5.1 speakers (channel mask %#lx): "
                                "counted as stereo", mix->nChannels, mask);
                    CoTaskMemFree(mix);
                }
                a->lpVtbl->Release(a);
            }
            d->lpVtbl->Release(d);
        }
        e->lpVtbl->Release(e);
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return n;
}
#else
static int au_device_channels(void) { return hos_sdl_audio_channels(); }
#endif
/* (hookshot) The Insert menu's Audio output (gpu/vk/vk_menu.cpp): audio_output= in hookshot_options.ini beside the game,
   0 Auto, 1 Stereo, 2 5.1 (a number past them is the nearest, as the menu reads it). Read from the file, as
   host/nn_applet.c reads the Handheld profile: the game asks for its speakers only once, at its start */
static int au_menu_output(void) {
    char path[MAX_PATH];
    const DWORD len = hos_game_path_a(path, MAX_PATH);
    char *slash = len ? (strrchr(path, 92) ? strrchr(path, 92) : strrchr(path, 47)) : NULL;   /* (linux: '/') */
    if (!slash) return 0;
    snprintf(slash + 1, (size_t)(path + MAX_PATH - slash - 1), "hookshot_options.ini");
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[80];
    int v = 0;
    while (fgets(line, sizeof line, f))
        if (!strncmp(line, "audio_output=", 13)) v = atoi(line + 13);
    fclose(f);
    return v < 1 ? 0 : v > 2 ? 2 : v;
}
/* The speakers the game mixes for: the Insert menu's Audio output, Stereo 2 or 5.1 6, HOS_AUDIO_CHANNELS=2 or 6 over it;
   Auto: 6 when the default output has 5.1 or more speakers (au_layout_channels), else 2. The game asks once, at its start
   (GetActiveAudioDeviceChannelCountForOutput), and pans for that many, so a change takes a restart. Told 2 (always,
   before), it put nothing behind the player, and a 5.1 system played the whole game from the front speakers (issue
   1124). Its device sink has the six channels either way; with two speakers they are mixed down. */
static int au_speakers(void) {
    static volatile int known;
    if (!known) {
        au_lock();   /* (the game's thread and the mixer's ask at about the same time: one of them looks) */
        if (!known) {
            const char *want = getenv("HOS_AUDIO_CHANNELS");
            const int menu = want && *want ? 0 : au_menu_output();
            int n;
            if (want && *want) {
                n = atoi(want) >= 6 ? 6 : 2;
                hos_log("audio: %s for the game (HOS_AUDIO_CHANNELS)", n == 6 ? "5.1" : "stereo");
            } else if (menu) {
                n = menu == 2 ? 6 : 2;
                hos_log("audio: %s for the game (the Insert menu's Audio output)", n == 6 ? "5.1" : "stereo");
            } else {
                const int device = au_device_channels();
                n = device >= 6 ? 6 : 2;
                hos_log("audio: %s for the game (the default output has %d channels)", n == 6 ? "5.1" : "stereo", device);
            }
            known = n;
        }
        au_unlock();
    }
    return known;
}
/* The device's format, 16-bit PCM at 48 kHz: Windows takes more than two channels only as WAVE_FORMAT_EXTENSIBLE,
   with the speakers named (5.1: FL FR FC LFE BL BR, the device sink's order). SDL takes the channel count as it is. */
static const WAVEFORMATEX *au_format(const WAVEFORMATEX *f) {
#ifdef _WIN32
    if (f->nChannels <= 2) return f;
    static const GUID pcm = {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
    static WAVEFORMATEXTENSIBLE x;
    memset(&x, 0, sizeof x);
    x.Format = *f;
    x.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    x.Format.cbSize = sizeof x - sizeof x.Format;
    x.Samples.wValidBitsPerSample = f->wBitsPerSample;
    x.dwChannelMask = 0x3F;   /* front left, right, centre, low frequency, back left, right */
    x.SubFormat = pcm;        /* (KSDATAFORMAT_SUBTYPE_PCM) */
    return &x.Format;
#else
    return f;
#endif
}

/* (hookshot) The Insert menu's Output device (gpu/vk/vk_menu.cpp, Gameplay): the device the sound plays on. Default follows
   the system's default output, as before; or one of the active outputs, kept by its endpoint id (output_device_id= in
   hookshot_options.ini, the name beside it for display). The menu lists them (hos_out_count, hos_out_name, hos_out_id) and
   tells its choice (hos_out_select); the audio thread sees the choice's generation change at its next frame and reopens
   the stream on the new device (output_switch), no click and no wait. A chosen device that is not there when the stream
   opens, does not open, or stops taking sound (unplugged: 40 blocks in a row refused, about 0.4 s, or no block done for 1.5 s) is given
   up for the generation it was chosen in: the default stands in, with a log line, until the menu tells its choice again
   (opening the menu does, so a device plugged in again is tried again). HOS_AUDIO_DEVICE=<n> in the environment, a
   waveOut number, still wins over the menu. Linux has no list (waveOut there is SDL's default device): the menu's row
   shows Default only. */
#define OUT_MAX_DEV 16
#define OUT_ID_MAX 128
#define OUT_NAME_MAX 128
typedef struct { char id[OUT_ID_MAX], name[OUT_NAME_MAX]; } OutDev;
/* (the platform's: the active outputs in the system's order, -1 where the system has no list, and the waveOut number of the one with that id, -1 when it is
   not there; the name is the fallback when the system does not tell a waveOut device's endpoint) */
static int out_enum(OutDev *list, int max);
static int out_wave_index(const char *id, const char *name);
static int out_lock_word;   /* (the menu's thread and the audio thread: held for copies only) */
static void out_lock(void) { while (__atomic_exchange_n(&out_lock_word, 1, __ATOMIC_ACQUIRE)) {} }
static void out_unlock(void) { __atomic_store_n(&out_lock_word, 0, __ATOMIC_RELEASE); }
static OutDev out_list[OUT_MAX_DEV];
static int out_listed;
static int out_mode;                           /* 0 the default, 1 the device out_want_id */
static char out_want_id[OUT_ID_MAX], out_want_name[OUT_NAME_MAX];
static long out_gen = 1;                       /* (the choice's generation: a change of it is a reopen) */
static long out_bad_gen;                       /* (the generation the chosen device was given up for) */

int hos_out_count(void) {   /* (lists them again: one plugged in since shows up; the system asked without the lock) */
    OutDev now[OUT_MAX_DEV];
    memset(now, 0, sizeof now);
    int n = out_enum(now, OUT_MAX_DEV);
    if (n < 0) {   /* (this system cannot list them: Linux) */
        out_lock();
        out_listed = 0;
        out_unlock();
        return -1;
    }
    if (n > OUT_MAX_DEV) n = OUT_MAX_DEV;
    out_lock();
    memcpy(out_list, now, sizeof now), out_listed = n;
    out_unlock();
    return n;
}
const char *hos_out_name(int index) {
    static char name[OUT_NAME_MAX];
    out_lock();
    snprintf(name, sizeof name, "%s", index >= 0 && index < out_listed ? out_list[index].name : "");
    out_unlock();
    return name;
}
const char *hos_out_id(int index) {
    static char id[OUT_ID_MAX];
    out_lock();
    snprintf(id, sizeof id, "%s", index >= 0 && index < out_listed ? out_list[index].id : "");
    out_unlock();
    return id;
}
/* The menu's choice: mode 0 the default, 1 the device with that id (name: for the log). A new generation only when the
   choice changed, or the chosen device was given up for the one in force (the menu asks again when it opens) */
void hos_out_select(int mode, const char *id, const char *name) {
    out_lock();
    if (mode != 1) mode = 0;
    const int same = mode == out_mode && (mode == 0 || !strcmp(out_want_id, id ? id : ""));
    const int retry = mode == 1 && out_bad_gen == out_gen;
    out_mode = mode;
    snprintf(out_want_id, sizeof out_want_id, "%s", mode == 1 && id ? id : "");
    snprintf(out_want_name, sizeof out_want_name, "%s", mode == 1 && name ? name : "");
    if (!same || retry) out_gen++;
    out_unlock();
    if (!same || retry) hos_log("audio: output device: %s", mode == 1 && name && *name ? name : "the default");
}
static long out_gen_now(void) {
    out_lock();
    const long g = out_gen;
    out_unlock();
    return g;
}
/* The waveOut number the stream is to open on (-1: the default), and the generation that was read into *gen. A chosen
   device that is not there is given up for that generation, with a line in the log */
static int out_selected_index(long *gen) {
    char id[OUT_ID_MAX], name[OUT_NAME_MAX];
    out_lock();
    const int mode = out_mode, bad = out_bad_gen == out_gen;
    *gen = out_gen;
    snprintf(id, sizeof id, "%s", out_want_id), snprintf(name, sizeof name, "%s", out_want_name);
    out_unlock();
    if (mode != 1 || bad) return -1;
    const char *env = getenv("HOS_AUDIO_DEVICE");
    if (env && *env) return -1;   /* (the environment's device wins) */
    const int index = out_wave_index(id, name);
    if (index < 0) {
        hos_log("audio: the chosen output device \"%s\" is not there: the default stands in", name);
        out_lock();
        out_bad_gen = *gen;
        out_unlock();
    }
    return index;
}
static void out_mark_bad(long gen) {   /* (the device chosen in generation gen does not play: the default stands in) */
    out_lock();
    out_bad_gen = gen;
    out_unlock();
}
/* (Windows' endpoints) */
#ifdef _WIN32
#define DRV_QUERYFUNCTIONINSTANCEID 0x0811       /* (DRV_RESERVED + 17: the waveOut device's endpoint id) */
#define DRV_QUERYFUNCTIONINSTANCEIDSIZE 0x0812
static void out_utf8(const WCHAR *w, char *out, int size) {
    out[0] = 0;
    if (w && WideCharToMultiByte(CP_UTF8, 0, w, -1, out, size, NULL, NULL) <= 0) out[0] = 0;   /* (too long: no name) */
}
static int out_enum(OutDev *list, int max) {
    static const GUID clsid_enumerator = {0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};
    static const GUID iid_enumerator = {0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};
    static const PROPERTYKEY friendly = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
    int n = 0;
    const HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);   /* (a thread in another apartment keeps it) */
    IMMDeviceEnumerator *e = NULL;
    if (SUCCEEDED(CoCreateInstance(&clsid_enumerator, NULL, CLSCTX_ALL, &iid_enumerator, (void **)&e)) && e) {
        IMMDeviceCollection *c = NULL;
        UINT count = 0;
        if (SUCCEEDED(e->lpVtbl->EnumAudioEndpoints(e, eRender, DEVICE_STATE_ACTIVE, &c)) && c &&
            SUCCEEDED(c->lpVtbl->GetCount(c, &count))) {
            for (UINT i = 0; i < count && n < max; i++) {
                IMMDevice *d = NULL;
                if (FAILED(c->lpVtbl->Item(c, i, &d)) || !d) continue;
                WCHAR *wid = NULL;
                OutDev *o = &list[n];
                if (SUCCEEDED(d->lpVtbl->GetId(d, &wid)) && wid) {
                    out_utf8(wid, o->id, sizeof o->id);
                    CoTaskMemFree(wid);
                }
                IPropertyStore *p = NULL;
                if (SUCCEEDED(d->lpVtbl->OpenPropertyStore(d, STGM_READ, &p)) && p) {
                    PROPVARIANT v;
                    PropVariantInit(&v);
                    if (SUCCEEDED(p->lpVtbl->GetValue(p, &friendly, &v)) && v.vt == VT_LPWSTR)
                        out_utf8(v.pwszVal, o->name, sizeof o->name);
                    PropVariantClear(&v);
                    p->lpVtbl->Release(p);
                }
                if (!o->name[0]) snprintf(o->name, sizeof o->name, "Output %u", (unsigned)(i + 1));
                if (o->id[0]) n++;
                d->lpVtbl->Release(d);
            }
        }
        if (c) c->lpVtbl->Release(c);
        e->lpVtbl->Release(e);
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return n;
}
/* The waveOut device that is an endpoint: by its endpoint id (what the driver says through waveOutMessage), else by its
   name (waveOut cuts the names to 31 characters) */
static int out_wave_index(const char *id, const char *name) {
    WCHAR want[OUT_ID_MAX];
    if (!MultiByteToWideChar(CP_UTF8, 0, id, -1, want, OUT_ID_MAX)) want[0] = 0;
    const UINT devices = waveOutGetNumDevs();
    int by_name = -1;
    for (UINT i = 0; i < devices; i++) {
        DWORD_PTR size = 0;
        WCHAR have[OUT_ID_MAX];
        have[0] = 0;
        if (waveOutMessage((HWAVEOUT)(UINT_PTR)i, DRV_QUERYFUNCTIONINSTANCEIDSIZE, (DWORD_PTR)&size, 0) == MMSYSERR_NOERROR &&
            (DWORD)size >= 2 && (DWORD)size <= sizeof have &&
            waveOutMessage((HWAVEOUT)(UINT_PTR)i, DRV_QUERYFUNCTIONINSTANCEID, (DWORD_PTR)have, (DWORD)size) == MMSYSERR_NOERROR) {
            have[OUT_ID_MAX - 1] = 0;
            if (want[0] && !wcscmp(have, want)) return (int)i;
        }
        WAVEOUTCAPSA caps;
        if (by_name < 0 && name[0] && waveOutGetDevCapsA(i, &caps, sizeof caps) == MMSYSERR_NOERROR && caps.szPname[0] &&
            !strncmp(name, caps.szPname, strlen(caps.szPname)))
            by_name = (int)i;
    }
    return by_name;
}
#else
static int out_enum(OutDev *list, int max) { (void)list, (void)max; return -1; }
static int out_wave_index(const char *id, const char *name) { (void)id, (void)name; return -1; }
#endif

/* ---- output: waveOut, 10 ms blocks; a WAV file with HOS_AUDIO_DUMP ---------------------------------------------- */
#define NBLOCKS 10
#define OUT_MAX_CH 6
static HWAVEOUT wout;
static WAVEHDR hdr[NBLOCKS];
static int16_t blocks[NBLOCKS][FRAME * 2 * OUT_MAX_CH];
static int fill_block, fill_frames;
static int out_channels = 2;   /* the device's (and the dump's): 2, or 6 for 5.1 */
static long out_applied;       /* the Output device row's generation the stream was opened for (out_selected_index) */
static int on_selected, sel_write_fails;   /* (the stream is on the menu's chosen device; writes refused in a row on it) */
static FILE *dump;
static uint32_t dump_bytes;

static void output_error(const char *operation, MMRESULT result) {
    static unsigned logged;
    if (logged < 8) {
        logged++;
        hos_log("audio: %s failed (MMRESULT %u)", operation, (unsigned)result);
    }
}
/* (hookshot) Issue 82: the centre also goes to the front pair at -3 dB in a 5.1 mix (au_spread_centre; HOS_AUDIO_CENTRE=0
   turns it off). Here, in the output section, so tests/audio_output_errors_test.c compiles the real pair with its spies. */
static int au_centre_spread_on(void) {
    const char *v = getenv("HOS_AUDIO_CENTRE");
    return !(v && *v && atoi(v) == 0);
}
static inline void au_spread_centre(float out[6][FRAME], int six, int on) {
    if (!six || !on) return;
    for (int i = 0; i < FRAME; i++) {
        const float c = out[2][i] * 0.7071f;
        out[0][i] += c;
        out[1][i] += c;
    }
}
/* The device: HOS_AUDIO_DEVICE=<n> (a waveOut device number) first, then the Windows default (WAVE_MAPPER), then each
   device in turn. Players had no sound at all while every other program played ("no sound in 2.0.5"): the log now
   names the device; one that takes no block for 1.5 s (an unplugged headset, a default bound to a dead output) is
   closed and the next candidate opened (at most 6 times a run); 10 s after opening the log says how many blocks the
   device took and how loud the game's sound was, which tells a silent game from a deaf device.
   Issue 99: when HOS_AUDIO_DEVICE is unset, device 0 is tried first (not skipped to WAVE_MAPPER). */
static int out_next;           /* the next candidate: 0 = device 0 (or HOS_AUDIO_DEVICE), 1 = the default, 2.. = device n-2 */
static uint64_t out_opened, out_stall_since;
static unsigned out_played, out_peak, out_reported;
/* (hookshot, Robin, #2190) A device gone (a Bluetooth headset off, the audio service restarted: "no driver", "invalid handle" from the
   next call) is closed and the default opened again; none opening, the default is tried every second until one does.
   Opened as the default, the output follows Windows': its key (au_default_key) looked at every second, a change reopens
   there. Before, a call that failed this way was only logged, the same block tried again for good, and the game had no
   sound for the rest of the run, on any device (RX 5500M laptop, a WH-CH720N headset) */
static int out_retry, out_reopens;
static uint64_t out_retry_at, out_default_seen;
static uint32_t out_default_key;   /* (0: not opened as the default, or Windows did not say which it is) */
static int au_device_gone(MMRESULT r) { return r == 2 || r == 5 || r == 6; }   /* BADDEVICEID, INVALHANDLE, NODRIVER */
static int output_try(int candidate, const WAVEFORMATEX *f) {
    const char *want = getenv("HOS_AUDIO_DEVICE");
    unsigned device;
    if (candidate == 0) {
        if (!want || !*want) {
#ifndef _WIN32
            device = 0;   /* Issue 99: try device 0 when HOS_AUDIO_DEVICE is unset (Linux only — Windows device 0 isn't always default) */
#else
            return 0;   /* (Windows: no device asked for, so the default is the first candidate, as before) */
#endif
        }
        else device = (unsigned)atoi(want);
    } else device = candidate == 1 ? WAVE_MAPPER : (unsigned)(candidate - 2);
    const MMRESULT result = waveOutOpen(&wout, device, au_format(f), 0, 0, CALLBACK_NULL);
    if (result != MMSYSERR_NOERROR) {
        output_error("waveOutOpen", result);
        wout = NULL;
        return 0;
    }
    au_opened(wout);
    out_default_key = device == WAVE_MAPPER ? au_default_key() : 0;
    out_default_seen = au_ms();
    char name[64];
    if (device == WAVE_MAPPER) snprintf(name, sizeof name, "the default device");
    else au_device_name(device, name, sizeof name);
    hos_log("audio: output on %s (%u devices), %s%s", name, au_device_count(), f->nChannels == 6 ? "5.1" : "stereo",
            f->nChannels == 6 && au_centre_spread_on() ? " (the centre also to the front pair)" : "");
    return 1;
}
/* The channels: the game's speakers (au_speakers). A 5.1 format no device takes is stereo instead: the device sink's
   six channels are then mixed down, nothing is lost. */
static void output_open(void) {
    static int dump_done;
    int channels = au_speakers();
    if (!dump_done) {
        const char *d = getenv("HOS_AUDIO_DUMP");
        if (d && (dump = fopen(d, "wb")) != NULL) {
            static const uint8_t z[44];
            fwrite(z, 1, 44, dump);
        }
        out_channels = channels;
        dump_done = 1;
    }
    int sel = out_selected_index(&out_applied);   /* (the Output device row: a waveOut number, -1 the default) */
    on_selected = sel_write_fails = 0;
    out_default_key = 0;
    if (getenv("HOS_AUDIO") && atoi(getenv("HOS_AUDIO")) == 0) return;
    if (dump) channels = out_channels, sel = -1;   /* (a dump keeps one layout: no stereo fallback) */
    for (;;) {
        WAVEFORMATEX f = {0};
        f.wFormatTag = WAVE_FORMAT_PCM;
        f.nChannels = channels;
        f.nSamplesPerSec = RATE;
        f.wBitsPerSample = 16;
        f.nBlockAlign = 2 * channels;
        f.nAvgBytesPerSec = RATE * 2 * channels;
        const int candidates = 2 + (int)au_device_count();
        if (sel >= 0) {   /* (the chosen device, at the game's speakers, then in stereo; else the default stands in) */
            if (output_try(sel + 2, &f)) on_selected = 1;
            else if (channels == 6) { channels = 2; continue; }
            else {
                hos_log("audio: the chosen output device did not open: the default stands in");
                out_mark_bad(out_applied);
                sel = -1, channels = au_speakers();
                continue;
            }
        } else {
            for (int tried = 0; tried < candidates && !wout; tried++) {
                const int c = out_next;
                out_next = (out_next + 1) % candidates;
                output_try(c, &f);
            }
        }
        if (wout || channels == 2 || dump) break;
        hos_log("audio: no device took 5.1: stereo instead");
        channels = 2;
    }
    out_channels = channels;
    out_retry = !wout, out_retry_at = au_ms();   /* (none opened: tried again in a second, output_frame) */
    if (!wout) return;
    for (int i = 0; i < NBLOCKS; i++) {
        memset(&hdr[i], 0, sizeof hdr[i]);
        hdr[i].lpData = (LPSTR)blocks[i];
        hdr[i].dwBufferLength = FRAME * 2 * channels * sizeof blocks[0][0];   /* (two frames) */
        hdr[i].dwFlags = WHDR_DONE;
    }
    fill_block = fill_frames = 0;
    out_opened = au_ms();
    out_stall_since = 0;
    out_played = out_peak = out_reported = 0;
}
static void output_close(void) {
    waveOutReset(wout);
    for (int i = 0; i < NBLOCKS; i++)
        if (hdr[i].dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(wout, &hdr[i], sizeof hdr[i]);
    waveOutClose(wout);
    wout = NULL;
}
/* The Output device row's choice changed (or the stream never opened): reopened on the new choice at the next frame */
static void output_switch(void) {
    hos_log("audio: reopening the output for the Output device row");
    if (wout) output_close();
    out_next = 0;   /* (from the default: not the device after the last one tried) */
    output_open();
}
/* The chosen device plays nothing (unplugged): given up for this choice, the default stands in */
static void output_leave_chosen(const char *why) {
    hos_log("audio: the chosen output device %s: the default stands in", why);
    out_mark_bad(out_applied);
    if (wout) output_close();
    out_next = 0;
    output_open();
}
static void output_reopen(void) {   /* (a device that takes nothing: the next candidate, 6 times; again after 30 s of sound) */
    out_stall_since = 0;
    if (on_selected) {
        output_leave_chosen("took no sound for 1.5 s");
        return;
    }
    if (++out_reopens > 6) return;
    hos_log("audio: the output device took no sound for 1.5 s: trying the next one");
    output_close();
    output_open();
}
/* A waveOut call said the device is gone (or Windows' default moved): the default opened again, HOS_AUDIO_DEVICE first when
   set. On the Output device row's chosen device the row's own rule applies: given up, the default stands in */
static void output_move(const char *why) {
    if (on_selected) {
        output_leave_chosen("went away");
        return;
    }
    hos_log("audio: %s: the output opened again on the default device", why);
    if (wout) output_close();
    out_next = 0;   /* (HOS_AUDIO_DEVICE, else the default, as at the start) */
    output_open();
}
static void dump_finish(void) {
    if (!dump) return;
    uint8_t h[44];
    memcpy(h, "RIFF", 4);
    const uint16_t pcm = 1, ch = (uint16_t)out_channels, align = (uint16_t)(2 * out_channels), bits = 16;
    const uint32_t riff = 36 + dump_bytes, fmt = 16, rate = RATE, brate = RATE * align, data = dump_bytes;
    memcpy(h + 4, &riff, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    memcpy(h + 16, &fmt, 4);
    memcpy(h + 20, &pcm, 2);
    memcpy(h + 22, &ch, 2);
    memcpy(h + 24, &rate, 4);
    memcpy(h + 28, &brate, 4);
    memcpy(h + 32, &align, 2);
    memcpy(h + 34, &bits, 2);
    memcpy(h + 36, "data", 4);
    memcpy(h + 40, &data, 4);
    fseek(dump, 0, SEEK_SET);
    fwrite(h, 1, 44, dump);
    fflush(dump);
}
static void output_frame(const int16_t *pcm) {
    if (dump) {
        fwrite(pcm, (size_t)(2 * out_channels), FRAME, dump);
        dump_bytes += (uint32_t)(FRAME * 2 * out_channels);
        static int n;
        if (++n % 200 == 0) {   /* (the header kept valid every second: the process may end without notice) */
            const long at = ftell(dump);
            dump_finish();
            fseek(dump, at, SEEK_SET);
        }
    }
    if (!dump && out_gen_now() != out_applied) output_switch();
    if (!wout) {
        if (!out_retry || au_ms() - out_retry_at < 1000) return;
        out_next = 0;
        output_open();   /* (the service back, a device plugged in: the default, every second until one opens) */
        if (!wout) return;
    }
    if (out_default_key && au_ms() - out_default_seen >= 1000) {
        out_default_seen = au_ms();
        const uint32_t now = au_default_key();
        if (now && now != out_default_key) {
            output_move("Windows' default output changed");
            if (!wout) return;
        }
    }
    for (int i = 0; i < FRAME * out_channels; i++) {
        const unsigned a = (unsigned)(pcm[i] < 0 ? -pcm[i] : pcm[i]);
        if (a > out_peak) out_peak = a;
    }
    if (!out_reported && au_ms() - out_opened > 10000) {
        out_reported = 1;
        hos_log("audio: %u blocks played in the first 10 s, loudest sample %u of 32767%s", out_played, out_peak,
                out_played == 0 ? " (the device takes nothing)" : out_peak == 0 ? " (the game sent silence)" : "");
    }
    WAVEHDR *h = &hdr[fill_block];
    if (fill_frames == 0) {
        if (!(h->dwFlags & WHDR_DONE)) {   /* the device is behind: this frame is dropped */
            const uint64_t now = au_ms();
            if (!out_stall_since) out_stall_since = now;
            else if (now - out_stall_since > 1500) output_reopen();
            return;
        }
        out_stall_since = 0;
        if (h->dwFlags & WHDR_PREPARED) {
            const MMRESULT result = waveOutUnprepareHeader(wout, h, sizeof *h);
            if (result != MMSYSERR_NOERROR) {
                output_error("waveOutUnprepareHeader", result);
                if (au_device_gone(result)) output_move("the output device went away");
                return;   /* the driver has not released the header: do not change its samples or flags */
            }
        }
    }
    memcpy(blocks[fill_block] + fill_frames * FRAME * out_channels, pcm, (size_t)(FRAME * 2 * out_channels));
    if (++fill_frames == 2) {
        h->dwFlags = 0;
        const char *operation = "waveOutPrepareHeader";
        MMRESULT result = waveOutPrepareHeader(wout, h, sizeof *h);
        if (result == MMSYSERR_NOERROR) {
            operation = "waveOutWrite";
            result = waveOutWrite(wout, h, sizeof *h);
            if (result == MMSYSERR_NOERROR) {
                out_played++;
                if (out_reopens && au_ms() - out_opened > 30000) out_reopens = 0;   /* (sound again: the stall rule's 6 anew) */
            }
        }
        int gone = 0;
        if (result == MMSYSERR_NOERROR) sel_write_fails = 0;
        else gone = on_selected && ++sel_write_fails >= 40;   /* (40 blocks, 0.4 s, refused: unplugged) */
        if (result != MMSYSERR_NOERROR) {
            output_error(operation, result);
            if (au_device_gone(result)) {
                output_move("the output device went away");
                return;
            }
            /* A failed submission has no completion to set DONE. Reuse only a host-owned block; a prepared header
               is unprepared on its next turn. Without this, returning to this slot drops every later audio frame. */
            if (!(h->dwFlags & WHDR_INQUEUE)) h->dwFlags |= WHDR_DONE;
        }
        fill_frames = 0;
        fill_block = (fill_block + 1) % NBLOCKS;
        if (gone) output_leave_chosen("refuses the sound");
    }
}

/* ---- parameter updates ------------------------------------------------------------------------------------------
   The game changes a voice's play state, wave buffers, volumes, filters and destination (and its mixes' and
   splitters') with separate calls, then commits them together with RequestUpdateAudioRenderer; the console's renderer
   only ever sees whole updates. Applied as each call came, the mixer thread rendered frames between them: a voice
   started before its volumes were set (1.0, or the previous sound's), or still sent to its old mix, played a short
   loud blip. The calls queue their change instead (with the arguments copied: TOTK refills the structs it passes),
   and the update applies the queue under the mixer's lock. Should no update come for 50 ms, the mixer applies the
   queue itself. Acquisitions stay immediate (they return the object); releases are queued like the rest, the object
   invalid to the game at once. Objects are queued as our slot indices, looked up when the game calls: the game reuses
   its VoiceType for the next sound right after releasing it, so its handle names the new voice by the time the
   update comes (looked up then, a queued release ended the new sound: no footsteps or hits). A released slot stays
   taken until the update applies the release, so the indices hold for the queue's life.
   The other way too: the wave buffers the mixer finishes reach the game at the next update (GetReleasedWaveBuffer
   returns them, GetWaveBufferCount stops counting them), as the console's renderer reports them. Seen as the mixer
   finished them, a pass over the voices could find the first ones full and a later one a buffer short: Ocarina's sound
   thread feeds its six speaker voices that way, appended the short one an extra buffer, then one more each pass, until
   the queue was full and that speaker went silent for good (a run in five or so).
   HOS_AUDIO_IMMEDIATE=1: every change applied as it comes (as before). */
enum { OP_VOICE_RELEASE, OP_VOICE_DEST, OP_VOICE_MIX_VOLUME, OP_VOICE_VOLUME, OP_VOICE_PITCH, OP_VOICE_BIQUAD,
       OP_VOICE_STATE, OP_VOICE_APPEND, OP_MIX_RELEASE, OP_MIX_VOLUME, OP_MIX_DEST, OP_MIX_MIX_VOLUME, OP_SPLIT_RELEASE,
       OP_SPLIT_DEST, OP_SPLIT_VOLUME, OP_SPLIT_BIQUAD };
typedef struct {
    int op, idx, tgt;          /* our voice / mix / splitter; a destination mix or splitter (-1: none) */
    int i0, i1, i2;            /* (op-specific: a kind, an index, channels, a state) */
    uint64_t wbp;              /* an appended WaveBuffer's identity */
    float f, b[3], a[2];
    WB wb;
} Cmd;
static Cmd *cmds;
static int ncmds, cmds_cap;
static int64_t last_update_ns;

static void apply(const Cmd *k) {   /* (with the lock held) */
    if (k->op <= OP_VOICE_APPEND) {
        Voice *v = &voices[k->idx];
        if (!v->used) return;
        switch (k->op) {
        case OP_VOICE_RELEASE: v->used = 0; break;
        case OP_VOICE_DEST:
            v->dest = k->tgt;
            v->dest_kind = k->tgt < 0 ? DEST_NONE
                         : k->i0 == DEST_MIX ? (mixes[k->tgt].used ? DEST_MIX : DEST_NONE)
                         : k->i0 == DEST_SPLITTER ? (splitters[k->tgt].used ? DEST_SPLITTER : DEST_NONE) : DEST_NONE;
            v->snap = 1;
            break;
        case OP_VOICE_MIX_VOLUME: v->vol[k->i0][k->i1] = k->f; break;
        case OP_VOICE_VOLUME: v->volume = k->f; break;
        case OP_VOICE_PITCH: v->pitch = k->f; break;
        case OP_VOICE_BIQUAD:
            if (k->i1 && !v->bq_on[k->i0]) memset(v->bq_z[k->i0], 0, sizeof v->bq_z[k->i0]);
            v->bq_on[k->i0] = k->i1;
            memcpy(v->bq_b[k->i0], k->b, sizeof k->b);
            memcpy(v->bq_a[k->i0], k->a, sizeof k->a);
            break;
        case OP_VOICE_STATE:
            if (k->i0 == PLAY_STOPPED && v->state != PLAY_STOPPED) {   /* stopped: every queued buffer is released */
                for (int i = 0; i < v->nwb; i++) release_wb(v, v->wb[i]);
                v->nwb = 0;
                v->started_wb = 0;
                v->frac = 0;
                memset(v->prev, 0, sizeof v->prev);
                memset(v->cur, 0, sizeof v->cur);
                v->yn1 = v->yn2 = 0;
            }
            if (k->i0 == PLAY_STARTED && v->state != PLAY_STARTED) v->snap = 1;
            v->state = k->i0;
            break;
        case OP_VOICE_APPEND:
            if (v->pending_wb > 0) v->pending_wb--;
            if (v->nwb < MAX_WB) {
                v->wbc[v->nwb] = k->wb;
                v->wb[v->nwb++] = k->wbp;
            } else {
                release_wb(v, k->wbp);
            }
            break;
        }
        return;
    }
    const int tgt_mix = k->tgt >= 0 && k->tgt < MAX_MIXES && mixes[k->tgt].used ? k->tgt : -1;
    if (k->op <= OP_MIX_MIX_VOLUME) {
        Mix *m = &mixes[k->idx];
        if (!m->used) return;
        switch (k->op) {
        case OP_MIX_RELEASE:
            m->used = 0;
            if (sink_mix == k->idx) sink_mix = -1;
            break;
        case OP_MIX_VOLUME: m->volume = k->f; break;
        case OP_MIX_DEST:   /* (a sub mix into a splitter: not used by TOTK so far) */
            m->dest = k->i0 == DEST_MIX ? tgt_mix : -1;
            m->dest_kind = m->dest >= 0 ? DEST_MIX : DEST_NONE;
            break;
        case OP_MIX_MIX_VOLUME: m->to[k->i0][k->i1] = k->f; break;
        }
        return;
    }
    Splitter *s = &splitters[k->idx];
    if (!s->used) return;
    switch (k->op) {
    case OP_SPLIT_RELEASE: s->used = 0; break;
    case OP_SPLIT_DEST: s->dest_mix[k->i0] = tgt_mix; break;
    case OP_SPLIT_VOLUME:
        s->vol[k->i0][k->i1][k->i2] = k->f;
        if (s->dest_mix[k->i0] < 0) s->dest_mix[k->i0] = tgt_mix;
        break;
    case OP_SPLIT_BIQUAD:   /* (i0 destination, i1 on, i2 filter) */
        s->bq_on[k->i0][k->i2] = k->i1;
        memcpy(s->bq_b[k->i0][k->i2], k->b, sizeof k->b);
        memcpy(s->bq_a[k->i0][k->i2], k->a, sizeof k->a);
        if (s->dest_mix[k->i0] < 0) s->dest_mix[k->i0] = tgt_mix;
        break;
    }
}
static void submit(const Cmd *k) {   /* (with the lock held) */
    static int immediate = -1;
    if (immediate < 0) immediate = getenv("HOS_AUDIO_IMMEDIATE") != NULL;
    if (ncmds == cmds_cap && !immediate) {
        const int cap = cmds_cap ? cmds_cap * 2 : 4096;
        Cmd *grown = (Cmd *)realloc(cmds, (size_t)cap * sizeof *grown);
        if (grown) cmds = grown, cmds_cap = cap;
    }
    if (immediate || ncmds == cmds_cap) apply(k);
    else cmds[ncmds++] = *k;
}
static void commit(void) {   /* (with the lock held) */
    for (int i = 0; i < ncmds; i++) apply(&cmds[i]);
    ncmds = 0;
    for (int i = 0; i < MAX_VOICES; i++) voices[i].nrel_seen = voices[i].nrel;   /* (the finished buffers, to the game) */
}

/* The mixer's next deadline. `next` was the one just woken for; one frame is `period` later, on that same grid.
   A wake more than 100 ms late used to move the grid to now. The frames in between were never mixed, so each stall
   left the sound that far behind the picture: a little on the intro, and by seconds after a longer one. The loop
   mixes the owed frames instead (a late wake returns at once until the grid has caught up). A pause of more than a
   few seconds still jumps, so a suspend is not mixed out all at once. */
static int64_t audio_mix_deadline(int64_t now, int64_t next, int64_t period) {
    next += period;
    if (now - next > 3000000000LL) next = now + period;
    return next;
}

/* ---- the renderer thread --------------------------------------------------------------------------------------- */
static uint64_t renderer_event;
static volatile int renderer_running;
static volatile int64_t elapsed_frames;
static HANDLE renderer_thread;

static DWORD WINAPI renderer_main(void *p) {
    (void)p;
    SetThreadDescription(GetCurrentThread(), L"hos audio renderer");   /* (a name: the performance profile's audio role, gpu/vk/profile_report.h) */
    hos_thread_boost(2);
    output_open();
    int64_t period = 5000000, next = hos_now_ns() + period;   /* one audio frame: 240 samples at 48 kHz */
    static int16_t pcm[FRAME * OUT_MAX_CH];
    for (;;) {
        hos_sleep_ns(next - hos_now_ns());
        next = audio_mix_deadline(hos_now_ns(), next, period);
        if (!renderer_running) continue;
        au_lock();
        if (ncmds && hos_now_ns() - last_update_ns > 50000000) commit();   /* (no update came: see "parameter updates") */
        render_frame(pcm, out_channels);
        au_unlock();
        output_frame(pcm);
        elapsed_frames++;
        if (renderer_event) hos_system_event_signal(renderer_event);
    }
}

/* ---- renderer lifecycle ---------------------------------------------------------------------------------------- */
/* OpenAudioRenderer(AudioRendererHandle*, os::SystemEvent*, AudioRendererParameter const&, void*, unsigned long) */
HLE(_ZN2nn5audio17OpenAudioRendererEPNS0_19AudioRendererHandleEPNS_2os11SystemEventERKNS0_22AudioRendererParameterEPvm) {
    G64(ARG(0)) = 1;
    /* nn::os::SystemEvent (the C++ class) starts with its SystemEventType: key the event on that address */
    renderer_event = ARG(1);
    hos_system_event_init(renderer_event, 1);
    au_lock();
    au_unlock();
    if (!renderer_thread) renderer_thread = CreateThread(NULL, 0, renderer_main, NULL, 0, NULL);
    hos_log("audio: renderer opened");
    RET(0);
}
HLE(_ZN2nn5audio18StartAudioRendererENS0_19AudioRendererHandleE) { renderer_running = 1; RET(0); }
HLE(_ZN2nn5audio17StopAudioRendererENS0_19AudioRendererHandleE) { renderer_running = 0; }
HLE(_ZN2nn5audio18CloseAudioRendererENS0_19AudioRendererHandleE) { renderer_running = 0; renderer_event = 0; dump_finish(); }
HLE(_ZN2nn5audio26RequestUpdateAudioRendererENS0_19AudioRendererHandleEPKNS0_19AudioRendererConfigE) {
    au_lock();
    commit();
    last_update_ns = hos_now_ns();
    au_unlock();
    RET(0);
}
HLE(_ZN2nn5audio33GetAudioRendererElapsedFrameCountEPKNS0_19AudioRendererConfigE) { RET(elapsed_frames); }

/* Sizes the game allocates for the renderer: generous, never touched by us. */
HLE(_ZN2nn5audio30GetAudioRendererWorkBufferSizeERKNS0_22AudioRendererParameterE) { RET(0x10000); }
HLE(_ZN2nn5audio36GetAudioRendererConfigWorkBufferSizeERKNS0_22AudioRendererParameterE) { RET(0x10000); }
HLE(_ZN2nn5audio41GetRequiredBufferSizeForPerformanceFramesERKNS0_22AudioRendererParameterE) { RET(0x1000); }
HLE(_ZN2nn5audio35GetRequiredBufferSizeForI3dl2ReverbEii) { RET(0x10000); }
HLE(_ZN2nn5audio30GetRequiredBufferSizeForReverbEii) { RET(0x10000); }
HLE(_ZN2nn5audio29GetRequiredBufferSizeForDelayENS_8TimeSpanEii) { RET(0x10000); }
HLE(_ZN2nn5audio36GetRequiredBufferSizeForLightLimiterENS_8TimeSpanEii) { RET(0x1000); }
HLE(_ZN2nn5audio43GetRequiredBufferSizeForAuxSendReturnBufferEPKNS0_22AudioRendererParameterEii) {
    RET((uint64_t)(int)ARG(1) * (uint64_t)(int)ARG(2) * 4 + 0x100);   /* frames x channels of int32 */
}

/* AudioRendererParameter: sampleRate, sampleCount, mixBufferCount, subMixCount, voiceCount, sinkCount, effectCount,
   performanceFrameCount, isVoiceDropEnabled, splitterCount, splitterSendChannelCount, renderingDevice,
   executionMode, magic: the defaults; the game sets its own values after. */
HLE(_ZN2nn5audio32InitializeAudioRendererParameterEPNS0_22AudioRendererParameterE) {
    uint32_t *p = (uint32_t *)GP(ARG(0));
    p[0] = RATE;
    p[1] = FRAME;
    p[2] = 1;
    p[3] = 0;
    p[4] = 24;
    p[5] = 1;
    p[6] = 0;
    p[7] = 0;
}
HLE(_ZN2nn5audio29InitializeAudioRendererConfigEPNS0_19AudioRendererConfigERKNS0_22AudioRendererParameterEPvm) {
    put_handle(ARG(0), K_CONFIG, 0);
}

/* The output device: one device, "MainAudioOut", stereo or 5.1 as the PC's default output (au_speakers).
   AudioDeviceName is char[256]. */
HLE(_ZN2nn5audio39AcquireAudioDeviceNotificationForOutputEPNS_2os11SystemEventE) { hos_system_event_init(ARG(0), 1); }
HLE(_ZN2nn5audio41GetActiveAudioDeviceChannelCountForOutputEv) { RET(au_speakers()); }
HLE(_ZN2nn5audio30GetActiveAudioOutputDeviceNameEPNS0_15AudioDeviceNameE) {
    memset(GP(ARG(0)), 0, 256);
    memcpy(GP(ARG(0)), "MainAudioOut", 12);
}
HLE(_ZN2nn5audio25ListAudioOutputDeviceNameEPNS0_15AudioDeviceNameEi) {
    if ((int)ARG(1) > 0) {
        memset(GP(ARG(0)), 0, 256);
        memcpy(GP(ARG(0)), "MainAudioOut", 12);
    }
    RET((int)ARG(1) > 0 ? 1 : 0);
}
HLE(_ZN2nn5audio26SetAudioDeviceOutputVolumeEPKNS0_15AudioDeviceNameEf) {}

/* GetSampleByteSize(SampleFormat): PcmInt8 1, PcmInt16 2, PcmInt24 3, PcmInt32 4, PcmFloat 4 (ADPCM: no fixed size).
   The game steps through sample buffers by it: 0 kept the main thread looping (f_089d3588) while Great Sky Island
   loaded. */
HLE(_ZN2nn5audio17GetSampleByteSizeENS0_12SampleFormatE) {
    static const uint8_t size[7] = {0, 1, 2, 3, 4, 4, 0};
    const uint32_t f = (uint32_t)ARG(0);
    RET(f < 7 ? size[f] : 0);
}

/* ---- memory pools: bookkeeping only (all guest memory is readable) --------------------------------------------- */
/* (mkw-recomp) a MemoryPoolType is one pointer in the SDK: the pool's address and size live here, the object holds
   a handle only. The three words written into it before overwrote the 16 bytes after it: MKW keeps pool objects
   where those bytes are a heap's links (its "Sound" heap's free list broke). */
static struct { uint64_t addr, size; int used; } au_pools[1024];
/* (hookshot) the handle lives in the game's MemoryPoolType (guest memory): its index is checked against the table */
static int pool_index(uint64_t obj) {
    const int i = get_handle(obj, K_POOL);
    return i >= 0 && i < 1024 && au_pools[i].used ? i : -1;
}
HLE(_ZN2nn5audio17AcquireMemoryPoolEPNS0_19AudioRendererConfigEPNS0_14MemoryPoolTypeEPvm) {
    au_lock();
    int i = 0;
    while (i < 1024 && au_pools[i].used) i++;
    if (i < 1024) au_pools[i].used = 1, au_pools[i].addr = ARG(2), au_pools[i].size = ARG(3);
    au_unlock();
    if (i == 1024) { RET(0); return; }
    put_handle(ARG(1), K_POOL, i);
    RET(1);
}
HLE(_ZN2nn5audio17ReleaseMemoryPoolEPNS0_19AudioRendererConfigEPNS0_14MemoryPoolTypeE) {
    const int i = pool_index(ARG(1));
    if (i >= 0) au_pools[i].used = 0;
    G64(ARG(1)) = 0;
}
HLE(_ZN2nn5audio23RequestAttachMemoryPoolEPNS0_14MemoryPoolTypeE) { RET(1); }
HLE(_ZN2nn5audio23RequestDetachMemoryPoolEPNS0_14MemoryPoolTypeE) { RET(1); }
HLE(_ZN2nn5audio20IsMemoryPoolAttachedEPKNS0_14MemoryPoolTypeE) { RET(1); }
HLE(_ZN2nn5audio20GetMemoryPoolAddressEPKNS0_14MemoryPoolTypeE) {
    const int i = pool_index(ARG(0));
    RET(i >= 0 ? au_pools[i].addr : 0);
}
HLE(_ZN2nn5audio17GetMemoryPoolSizeEPKNS0_14MemoryPoolTypeE) {
    const int i = pool_index(ARG(0));
    RET(i >= 0 ? au_pools[i].size : 0);
}

/* ---- mixes ------------------------------------------------------------------------------------------------------ */
static int new_mix(uint64_t obj, int final_mix, int buffers) {
    au_lock();
    int i = 0;
    while (i < MAX_MIXES && mixes[i].used) i++;
    if (i == MAX_MIXES) { au_unlock(); return 0; }
    memset(&mixes[i], 0, sizeof mixes[i]);
    mixes[i].used = 1;
    mixes[i].final_mix = final_mix;
    mixes[i].buffers = buffers < 1 ? 1 : buffers > MAX_BUF ? MAX_BUF : buffers;
    mixes[i].volume = 1.0f;
    put_handle(obj, K_MIX, i);
    AUT("audio: %s mix %d (%d buffers) at %#llx", final_mix ? "final" : "sub", i, buffers, (unsigned long long)obj);
    au_unlock();
    return 1;
}
/* AcquireFinalMix(config, FinalMixType*, int bufferCount) */
HLE(_ZN2nn5audio15AcquireFinalMixEPNS0_19AudioRendererConfigEPNS0_12FinalMixTypeEi) { RET(new_mix(ARG(1), 1, (int)ARG(2))); }
/* AcquireSubMix(config, SubMixType*, int sampleRate, int bufferCount) */
HLE(_ZN2nn5audio13AcquireSubMixEPNS0_19AudioRendererConfigEPNS0_10SubMixTypeEii) { RET(new_mix(ARG(1), 0, (int)ARG(3))); }
static void release_mix(uint64_t obj) {
    au_lock();
    Mix *m = mix_of(obj);
    if (m) {
        m->released = 1;
        const Cmd k = {.op = OP_MIX_RELEASE, .idx = (int)(m - mixes)};
        submit(&k);
    }
    au_unlock();
}
HLE(_ZN2nn5audio15ReleaseFinalMixEPNS0_19AudioRendererConfigEPNS0_12FinalMixTypeE) { release_mix(ARG(1)); }
HLE(_ZN2nn5audio13ReleaseSubMixEPNS0_19AudioRendererConfigEPNS0_10SubMixTypeE) { release_mix(ARG(1)); }
static void set_mix_volume(Ctx *c) {
    au_lock();
    if (mix_of(ARG(0))) {
        const Cmd k = {.op = OP_MIX_VOLUME, .idx = mix_index(ARG(0)), .f = farg(c, 0)};
        submit(&k);
    }
    au_unlock();
}
HLE(_ZN2nn5audio17SetFinalMixVolumeEPNS0_12FinalMixTypeEf) { set_mix_volume(c); }
HLE(_ZN2nn5audio15SetSubMixVolumeEPNS0_10SubMixTypeEf) {
    AUT("audio: sub mix %d volume %.3f", mix_index(ARG(0)), farg(c, 0));
    set_mix_volume(c);
}
static void set_mix_dest(uint64_t obj, int kind, uint64_t dest) {
    au_lock();
    AUT("audio: sub mix %d destination %s %#llx (mix %d, splitter %d)", mix_index(obj), kind == DEST_MIX ? "mix" : "splitter",
        (unsigned long long)dest, mix_index(dest), get_handle(dest, K_SPLITTER));
    if (mix_of(obj)) {
        const Cmd k = {.op = OP_MIX_DEST, .idx = mix_index(obj), .tgt = kind == DEST_MIX ? mix_index(dest) : -1, .i0 = kind};
        submit(&k);
    }
    au_unlock();
}
HLE(_ZN2nn5audio20SetSubMixDestinationEPNS0_19AudioRendererConfigEPNS0_10SubMixTypeEPNS0_12FinalMixTypeE) { set_mix_dest(ARG(1), DEST_MIX, ARG(2)); }
HLE(_ZN2nn5audio20SetSubMixDestinationEPNS0_19AudioRendererConfigEPNS0_10SubMixTypeES4_) { set_mix_dest(ARG(1), DEST_MIX, ARG(2)); }
HLE(_ZN2nn5audio20SetSubMixDestinationEPNS0_19AudioRendererConfigEPNS0_10SubMixTypeEPNS0_12SplitterTypeE) {
    set_mix_dest(ARG(1), DEST_SPLITTER, ARG(2));
}
HLE(_ZN2nn5audio22ClearSubMixDestinationEPNS0_19AudioRendererConfigEPNS0_10SubMixTypeE) { set_mix_dest(ARG(1), DEST_MIX, 0); }
/* SetSubMixMixVolume(SubMixType*, destination, float volume, int src, int dst) */
static void set_submix_volume(Ctx *c) {
    au_lock();
    const int src = (int)ARG(2), dst = (int)ARG(3);
    if (mix_of(ARG(0)) && src >= 0 && src < MAX_BUF && dst >= 0 && dst < MAX_BUF) {
        const Cmd k = {.op = OP_MIX_MIX_VOLUME, .idx = mix_index(ARG(0)), .i0 = src, .i1 = dst, .f = farg(c, 0)};
        submit(&k);
    }
    au_unlock();
}
HLE(_ZN2nn5audio18SetSubMixMixVolumeEPNS0_10SubMixTypeEPNS0_12FinalMixTypeEfii) { set_submix_volume(c); }
HLE(_ZN2nn5audio18SetSubMixMixVolumeEPNS0_10SubMixTypeES2_fii) { set_submix_volume(c); }

/* ---- splitters -------------------------------------------------------------------------------------------------- */
/* AcquireSplitter(config, SplitterType*, int sampleRate, int sourceChannelCount, int destinationCount) */
HLE(_ZN2nn5audio15AcquireSplitterEPNS0_19AudioRendererConfigEPNS0_12SplitterTypeEiii) {
    au_lock();
    int i = 0;
    while (i < MAX_SPLITTERS && splitters[i].used) i++;
    if (i == MAX_SPLITTERS) { au_unlock(); RET(0); return; }
    memset(&splitters[i], 0, sizeof splitters[i]);
    splitters[i].used = 1;
    splitters[i].channels = (int)ARG(3);
    splitters[i].dests = (int)ARG(4) > MAX_SPLIT_DESTS ? MAX_SPLIT_DESTS : (int)ARG(4);
    for (int d = 0; d < MAX_SPLIT_DESTS; d++) splitters[i].dest_mix[d] = -1;
    put_handle(ARG(1), K_SPLITTER, i);
    au_unlock();
    RET(1);
}
HLE(_ZN2nn5audio15ReleaseSplitterEPNS0_19AudioRendererConfigEPNS0_12SplitterTypeE) {
    au_lock();
    Splitter *s = splitter_of(ARG(1));
    if (s) {
        s->released = 1;
        const Cmd k = {.op = OP_SPLIT_RELEASE, .idx = (int)(s - splitters)};
        submit(&k);
    }
    au_unlock();
}
/* SetSplitterDestination(config, SplitterType*, int destinationIndex, mix) */
static void set_split_dest(Ctx *c) {
    au_lock();
    const int d = (int)ARG(2);
    if (splitter_of(ARG(1)) && d >= 0 && d < MAX_SPLIT_DESTS) {
        const Cmd k = {.op = OP_SPLIT_DEST, .idx = splitter_index(ARG(1)), .tgt = mix_index(ARG(3)), .i0 = d};
        submit(&k);
    }
    AUT("audio: splitter %d destination %d = mix %d", get_handle(ARG(1), K_SPLITTER), d, mix_index(ARG(3)));
    au_unlock();
}
HLE(_ZN2nn5audio22SetSplitterDestinationEPNS0_19AudioRendererConfigEPNS0_12SplitterTypeEiPNS0_10SubMixTypeE) { set_split_dest(c); }
HLE(_ZN2nn5audio22SetSplitterDestinationEPNS0_19AudioRendererConfigEPNS0_12SplitterTypeEiPNS0_12FinalMixTypeE) { set_split_dest(c); }
/* SetSplitterMixVolume(SplitterType*, int destinationIndex, mix, float volume, int src, int dst) */
static void set_split_volume(Ctx *c) {
    au_lock();
    const int d = (int)ARG(1), src = (int)ARG(3), dst = (int)ARG(4);
    if (splitter_of(ARG(0)) && d >= 0 && d < MAX_SPLIT_DESTS && src >= 0 && src < MAX_CH && dst >= 0 && dst < MAX_BUF) {
        const Cmd k = {.op = OP_SPLIT_VOLUME, .idx = splitter_index(ARG(0)), .tgt = mix_index(ARG(2)), .i0 = d, .i1 = src,
                       .i2 = dst, .f = farg(c, 0)};
        submit(&k);
    }
    au_unlock();
}
HLE(_ZN2nn5audio20SetSplitterMixVolumeEPNS0_12SplitterTypeEiPNS0_10SubMixTypeEfii) { set_split_volume(c); }
HLE(_ZN2nn5audio20SetSplitterMixVolumeEPNS0_12SplitterTypeEiPNS0_12FinalMixTypeEfii) { set_split_volume(c); }
/* SetSplitterBiquadFilterParameter(SplitterType*, int destinationIndex, mix, int filterIndex,
   const TBiquadFilterParameter<float>&: bool @0, numerator[3] @4, additive-feedback denominator[2] @16) */
static void set_split_biquad(Ctx *c) {
    au_lock();
    const int d = (int)ARG(1), f = (int)ARG(3);
    if (splitter_of(ARG(0)) && d >= 0 && d < MAX_SPLIT_DESTS && f >= 0 && f < 2 && ARG(4)) {
        const uint64_t p = ARG(4);
        Cmd k = {.op = OP_SPLIT_BIQUAD, .idx = splitter_index(ARG(0)), .tgt = mix_index(ARG(2)), .i0 = d,
                 .i1 = *(uint8_t *)GP(p) != 0, .i2 = f};
        memcpy(k.b, GP(p + 4), sizeof k.b);
        memcpy(k.a, GP(p + 16), sizeof k.a);
        submit(&k);
        static int logged;
        if (k.i1 && logged++ < 8)
            AUT("audio: splitter %d destination %d biquad %d: b %.3f %.3f %.3f a %.3f %.3f", k.idx, d, f, k.b[0], k.b[1],
                k.b[2], k.a[0], k.a[1]);
    }
    au_unlock();
}
HLE(_ZN2nn5audio32SetSplitterBiquadFilterParameterEPNS0_12SplitterTypeEiPNS0_10SubMixTypeEiRKNS0_22TBiquadFilterParameterIfEE) { set_split_biquad(c); }
HLE(_ZN2nn5audio32SetSplitterBiquadFilterParameterEPNS0_12SplitterTypeEiPNS0_12FinalMixTypeEiRKNS0_22TBiquadFilterParameterIfEE) { set_split_biquad(c); }

/* ---- the device sink: AddDeviceSink(config, DeviceSinkType*, FinalMixType*, const int8* input, int count, name) - */
HLE(_ZN2nn5audio13AddDeviceSinkEPNS0_19AudioRendererConfigEPNS0_14DeviceSinkTypeEPNS0_12FinalMixTypeEPKaiPKc) {
    au_lock();
    sink_mix = mix_index(ARG(2));
    sink_n = (int)ARG(4) > 8 ? 8 : (int)ARG(4);
    memcpy(sink_in, GP(ARG(3)), (size_t)(sink_n > 0 ? sink_n : 0));
    put_handle(ARG(1), K_SINK, 0);
    hos_log("audio: device sink on mix %d, %d channels (%d %d %d %d %d %d)", sink_mix, sink_n, sink_in[0], sink_in[1],
            sink_in[2], sink_in[3], sink_in[4], sink_in[5]);
    au_unlock();
    RET(0);
}
HLE(_ZN2nn5audio16RemoveDeviceSinkEPNS0_19AudioRendererConfigEPNS0_14DeviceSinkTypeEPNS0_12FinalMixTypeE) {
    au_lock();
    sink_mix = -1;
    au_unlock();
}

/* ---- voices ----------------------------------------------------------------------------------------------------- */
/* AcquireVoiceSlot(config, VoiceType*, int sampleRate, int channelCount, SampleFormat, int priority,
                    const void* parameter, size_t parameterSize, const BehaviorOptions*) */
HLE(_ZN2nn5audio16AcquireVoiceSlotEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeEiiNS0_12SampleFormatEiPKvmPKNS3_15BehaviorOptionsE) {
    au_lock();
    int i = 0;
    while (i < MAX_VOICES && voices[i].used) i++;
    if (i == MAX_VOICES) { au_unlock(); RET(0); return; }
    Voice *v = &voices[i];
    memset(v, 0, sizeof *v);
    v->used = 1;
    v->guest = ARG(1);
    v->rate = (int)ARG(2) > 0 ? (int)ARG(2) : RATE;
    v->channels = (int)ARG(3) < 1 ? 1 : (int)ARG(3) > MAX_CH ? MAX_CH : (int)ARG(3);
    v->format = (int)ARG(4);
    v->param = ARG(6);
    if (v->param && ARG(7) >= 32) memcpy(v->coefs, GP(v->param), 32);
    v->volume = 1.0f;
    v->pitch = 1.0f;
    v->state = PLAY_STOPPED;
    put_handle(ARG(1), K_VOICE, i);
    static int logged;
    if (logged++ < 12 || au_trace > 0)
        hos_log("audio: voice %d: %d Hz, %d channels, format %d, parameter %#llx (%llu bytes) at %.1f s", i, v->rate, v->channels,
                v->format, (unsigned long long)ARG(6), (unsigned long long)ARG(7), hos_now_ns() / 1e9);
    au_unlock();
    RET(1);
}
HLE(_ZN2nn5audio16ReleaseVoiceSlotEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeE) {
    au_lock();
    Voice *v = voice_of(ARG(1));
    if (v) {
        v->released = 1;
        const Cmd k = {.op = OP_VOICE_RELEASE, .idx = (int)(v - voices)};
        submit(&k);
    }
    au_unlock();
}
HLE(_ZN2nn5audio12IsVoiceValidEPKNS0_9VoiceTypeE) {
    au_lock();
    RET(voice_of(ARG(0)) != NULL);
    au_unlock();
}
static void set_voice_dest(Ctx *c, int kind) {
    au_lock();
    if (voice_of(ARG(1))) {
        const Cmd k = {.op = OP_VOICE_DEST, .idx = voice_index(ARG(1)), .i0 = kind,
                       .tgt = kind == DEST_MIX ? mix_index(ARG(2)) : splitter_index(ARG(2))};
        submit(&k);
    }
    au_unlock();
    RET(1);
}
HLE(_ZN2nn5audio19SetVoiceDestinationEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeEPNS0_10SubMixTypeE) { set_voice_dest(c, DEST_MIX); }
HLE(_ZN2nn5audio19SetVoiceDestinationEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeEPNS0_12FinalMixTypeE) { set_voice_dest(c, DEST_MIX); }
HLE(_ZN2nn5audio19SetVoiceDestinationEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeEPNS0_12SplitterTypeE) { set_voice_dest(c, DEST_SPLITTER); }
HLE(_ZN2nn5audio21ClearVoiceDestinationEPNS0_19AudioRendererConfigEPNS0_9VoiceTypeE) {
    au_lock();
    if (voice_of(ARG(1))) {
        const Cmd k = {.op = OP_VOICE_DEST, .idx = voice_index(ARG(1)), .tgt = -1, .i0 = DEST_NONE};
        submit(&k);
    }
    au_unlock();
}
/* SetVoiceMixVolume(VoiceType*, mix, float volume, int src, int dst) */
static void set_voice_mix_volume(Ctx *c) {
    au_lock();
    const int src = (int)ARG(2), dst = (int)ARG(3);
    if (voice_of(ARG(0)) && src >= 0 && src < MAX_CH && dst >= 0 && dst < MAX_BUF) {
        const Cmd k = {.op = OP_VOICE_MIX_VOLUME, .idx = voice_index(ARG(0)), .i0 = src, .i1 = dst, .f = farg(c, 0)};
        submit(&k);
    }
    au_unlock();
}
HLE(_ZN2nn5audio17SetVoiceMixVolumeEPNS0_9VoiceTypeEPNS0_10SubMixTypeEfii) { set_voice_mix_volume(c); }
HLE(_ZN2nn5audio17SetVoiceMixVolumeEPNS0_9VoiceTypeEPNS0_12FinalMixTypeEfii) { set_voice_mix_volume(c); }
HLE(_ZN2nn5audio14SetVoiceVolumeEPNS0_9VoiceTypeEf) {
    au_lock();
    Voice *v = voice_of(ARG(0));
    if (v) {
        if (v->volume != farg(c, 0)) AUT("audio: voice %d volume %.3f", (int)(v - voices), farg(c, 0));
        const Cmd k = {.op = OP_VOICE_VOLUME, .idx = (int)(v - voices), .f = farg(c, 0)};
        submit(&k);
    }
    au_unlock();
}
HLE(_ZN2nn5audio13SetVoicePitchEPNS0_9VoiceTypeEf) {
    au_lock();
    if (voice_of(ARG(0))) {
        const Cmd k = {.op = OP_VOICE_PITCH, .idx = voice_index(ARG(0)), .f = farg(c, 0)};
        submit(&k);
    }
    au_unlock();
}
HLE(_ZN2nn5audio16SetVoicePriorityEPNS0_9VoiceTypeEi) {}
/* BiquadFilterParameter: bool enable @0, int16 numerator[3] @2, int16 denominator[2] @8 (Q14) */
HLE(_ZN2nn5audio29SetVoiceBiquadFilterParameterEPNS0_9VoiceTypeEiRKNS0_21BiquadFilterParameterE) {
    au_lock();
    Voice *v = voice_of(ARG(0));
    const int f = (int)ARG(1);
    if (v && f >= 0 && f < 2 && ARG(2)) {
        const uint64_t p = ARG(2);
        Cmd k = {.op = OP_VOICE_BIQUAD, .idx = (int)(v - voices), .i0 = f, .i1 = *(uint8_t *)GP(p) != 0};
        for (int n = 0; n < 3; n++) k.b[n] = *(int16_t *)GP(p + 2 + 2 * n) / 16384.0f;
        for (int n = 0; n < 2; n++) k.a[n] = *(int16_t *)GP(p + 8 + 2 * n) / 16384.0f;
        submit(&k);
        static int logged;
        if (k.i1 && logged++ < 8) AUT("audio: voice biquad %d: b %.3f %.3f %.3f a %.3f %.3f", f, k.b[0], k.b[1], k.b[2], k.a[0], k.a[1]);
    }
    au_unlock();
}
/* TBiquadFilterParameter<float>: bool @0, numerator[3] @4, additive-feedback denominator[2] @16. */
HLE(_ZN2nn5audio29SetVoiceBiquadFilterParameterEPNS0_9VoiceTypeEiRKNS0_22TBiquadFilterParameterIfEE) {
    au_lock();
    Voice *v = voice_of(ARG(0));
    const int f = (int)ARG(1);
    if (v && f >= 0 && f < 2 && ARG(2)) {
        const uint64_t p = ARG(2);
        Cmd k = {.op = OP_VOICE_BIQUAD, .idx = (int)(v - voices), .i0 = f, .i1 = *(uint8_t *)GP(p) != 0};
        memcpy(k.b, GP(p + 4), sizeof k.b);
        memcpy(k.a, GP(p + 16), sizeof k.a);
        submit(&k);
    }
    au_unlock();
}
/* SetVoicePlayState(VoiceType*, PlayState): Started 0, Stopped 1, Paused 2 */
HLE(_ZN2nn5audio17SetVoicePlayStateEPNS0_9VoiceTypeENS1_9PlayStateE) {
    au_lock();
    Voice *v = voice_of(ARG(0));
    if (v) {
        const int s = (int)ARG(1);
        if (v->state != s) AUT("audio: voice %d %s", (int)(v - voices), s == 0 ? "start" : s == 1 ? "stop" : "pause");
        const Cmd k = {.op = OP_VOICE_STATE, .idx = (int)(v - voices), .i0 = s};
        submit(&k);
    }
    au_unlock();
}
HLE(_ZN2nn5audio16AppendWaveBufferEPNS0_9VoiceTypeEPKNS0_10WaveBufferE) {
    au_lock();
    Voice *v = voice_of(ARG(0));
    int ok = 0;
    if (v && v->nwb + v->pending_wb < MAX_WB) {
        {   /* HOS_AUDIO_WB_DUMP=<dir>: the first 40 wave buffers' data and the voice's coefficients (debugging) */
            static const char *dir;
            static int init, nd;
            if (!init) { init = 1; dir = getenv("HOS_AUDIO_WB_DUMP"); }
            if (dir && nd < 40) {
                const WB w = read_wb(ARG(1));
                char path[512];
                snprintf(path, sizeof path, "%s/wb%02d_v%d_f%d_r%d_s%d_e%d.bin", dir, nd++, (int)(v - voices), v->format, v->rate,
                         w.start, w.end);
                FILE *f = fopen(path, "wb");
                if (f) {
                    fwrite(v->coefs, 1, 32, f);
                    fwrite(GP(w.buffer), 1, (size_t)w.size, f);
                    fclose(f);
                }
            }
        }
        const Cmd k = {.op = OP_VOICE_APPEND, .idx = (int)(v - voices), .wbp = ARG(1), .wb = read_wb(ARG(1))};
        v->pending_wb++;
        submit(&k);
        ok = 1;
        static int logged;
        if (logged++ < 8) {
            const WB w = read_wb(ARG(1));
            hos_log("audio: wave buffer %#llx: data %#llx size %llu samples %d..%d loop %d context %#llx (voice format %d)",
                    (unsigned long long)ARG(1), (unsigned long long)w.buffer, (unsigned long long)w.size, w.start, w.end,
                    w.loop, (unsigned long long)w.context, v->format);
        }
    }
    au_unlock();
    RET(ok);
}
HLE(_ZN2nn5audio21GetReleasedWaveBufferEPNS0_9VoiceTypeE) {
    au_lock();
    Voice *v = voice_of(ARG(0));
    uint64_t r = 0;
    if (v && v->nrel_seen) {   /* (those released by the last update: see "parameter updates") */
        r = v->rel[0];
        memmove(v->rel, v->rel + 1, (size_t)(v->nrel - 1) * sizeof v->rel[0]);
        v->nrel--;
        v->nrel_seen--;
    }
    au_unlock();
    RET(r);
}
HLE(_ZN2nn5audio18GetWaveBufferCountEPKNS0_9VoiceTypeE) {
    au_lock();
    Voice *v = voice_of(ARG(0));
    RET(v ? v->nwb + v->pending_wb + (v->nrel - v->nrel_seen) : 0);   /* (finished since the last update: still queued) */
    au_unlock();
}
HLE(_ZN2nn5audio25GetVoicePlayedSampleCountEPKNS0_9VoiceTypeE) {
    au_lock();
    Voice *v = voice_of(ARG(0));
    RET(v ? v->played : 0);
    au_unlock();
}
HLE(_ZN2nn5audio20IsVoiceDroppedFlagOnEPKNS0_9VoiceTypeE) { RET(0); }

/* ---- effects: accepted, not processed (the dry signal goes through) -------------------------------------------- */
HLE(_ZN2nn5audio6AddAuxEPNS0_19AudioRendererConfigEPNS0_7AuxTypeEPNS0_10SubMixTypeEPvS7_m) { RET(0); }
HLE(_ZN2nn5audio6AddAuxEPNS0_19AudioRendererConfigEPNS0_7AuxTypeEPNS0_12FinalMixTypeEPvS7_m) { RET(0); }
HLE(_ZN2nn5audio12IsAuxEnabledEPKNS0_7AuxTypeE) { RET(1); }
HLE(_ZN2nn5audio14IsAuxRemovableEPKNS0_7AuxTypeE) { RET(1); }
HLE(_ZN2nn5audio17ReadAuxSendBufferEPNS0_7AuxTypeEPii) { RET(0); }
HLE(_ZN2nn5audio20WriteAuxReturnBufferEPNS0_7AuxTypeEPKii) { RET((int)ARG(2)); }
HLE(_ZN2nn5audio17GetAuxSampleCountEPKNS0_7AuxTypeE) { RET(0); }
HLE(_ZN2nn5audio17IsReverbRemovableEPKNS0_10ReverbTypeE) { RET(1); }
HLE(_ZN2nn5audio22IsBufferMixerRemovableEPKNS0_15BufferMixerTypeE) { RET(1); }
HLE(_ZN2nn5audio22IsI3dl2ReverbRemovableEPKNS0_15I3dl2ReverbTypeE) { RET(1); }
HLE(_ZN2nn5audio23IsBiquadFilterRemovableEPKNS0_16BiquadFilterTypeE) { RET(1); }
HLE(_ZN2nn5audio23IsLightLimiterRemovableEPKNS0_16LightLimiterTypeE) { RET(1); }

/* ---- the light limiter on the final mix: input gain, then a peak limiter at the threshold, then output gain ---- */
HLE(_ZN2nn5audio24SetLightLimiterInputGainEPNS0_16LightLimiterTypeEf) { lim_in = farg(c, 0); AUT("audio: limiter input gain %.3f", lim_in); }
HLE(_ZN2nn5audio25SetLightLimiterOutputGainEPNS0_16LightLimiterTypeEf) { lim_out = farg(c, 0); AUT("audio: limiter output gain %.3f", lim_out); }
HLE(_ZN2nn5audio24SetLightLimiterThresholdEPNS0_16LightLimiterTypeEf) { lim_threshold = farg(c, 0); AUT("audio: limiter threshold %.3f", lim_threshold); }
HLE(_ZN2nn5audio22SetLightLimiterEnabledEPNS0_16LightLimiterTypeEb) { lim_enabled = (int)(ARG(1) & 1); AUT("audio: limiter %s", lim_enabled ? "on" : "off"); }
HLE(_ZN2nn5audio21IsLightLimiterEnabledEPKNS0_16LightLimiterTypeE) { RET(lim_enabled); }

/* ---- I3DL2 reverb: AddI3dl2Reverb(config, I3dl2ReverbType*, buffer, size, SubMixType* / FinalMixType*, channels) - */
static Reverb *reverb_of(uint64_t obj) {
    const int i = get_handle(obj, K_EFFECT);
    return i >= 0 && i < MAX_EFFECTS && reverbs[i].used ? &reverbs[i] : NULL;
}
static void add_reverb(Ctx *c) {
    au_lock();
    int e = 0;
    while (e < MAX_EFFECTS && reverbs[e].used) e++;
    const int m = mix_index(ARG(4));
    if (e == MAX_EFFECTS || m < 0) {
        au_unlock();
        AUT("audio: i3dl2 reverb refused (mix %d)", m);
        RET(0x1A9 << 9 | 153);   /* (out of effects: an audio result) */
        return;
    }
    Reverb *rv = &reverbs[e];
    memset(rv, 0, sizeof *rv);
    rv->used = 1;
    rv->mix = m;
    rv->seq = effect_seq++;
    rv->n = (int)ARG(5) > MAX_CH ? MAX_CH : (int)ARG(5);
    for (int k = 0; k < MAX_CH; k++) rv->in[k] = rv->out[k] = (int8_t)k;
    /* the I3DL2 defaults */
    rv->room = -1000; rv->room_hf = -100; rv->refl = -2602; rv->reverb = 200; rv->hf_ratio = 0.83f;
    rv->diffusion = 100; rv->density = 100; rv->hf_ref = 5000; rv->dry = 1.0f;
    rv->decay_ns = 1490000000ll; rv->refl_delay_ns = 7000000; rv->late_delay_ns = 11000000;
    put_handle(ARG(1), K_EFFECT, e);
    au_unlock();
    AUT("audio: i3dl2 reverb %d on mix %d, %d channels", e, m, rv->n);
    RET(0);
}
HLE(_ZN2nn5audio14AddI3dl2ReverbEPNS0_19AudioRendererConfigEPNS0_15I3dl2ReverbTypeEPvmPNS0_10SubMixTypeEi) { add_reverb(c); }
HLE(_ZN2nn5audio14AddI3dl2ReverbEPNS0_19AudioRendererConfigEPNS0_15I3dl2ReverbTypeEPvmPNS0_12FinalMixTypeEi) { add_reverb(c); }
static void ret_float(Ctx *c, float f) {
    uint32_t bits;
    memcpy(&bits, &f, 4);
    memset(&c->vreg[0], 0, sizeof c->vreg[0]);
    memcpy(&c->vreg[0][0], &bits, 4);
}
#define REVERB_FLOAT(NAME, field) \
    HLE(_ZN2nn5audio##NAME##EPNS0_15I3dl2ReverbTypeEf) { Reverb *rv = reverb_of(ARG(0)); if (rv) rv->field = farg(c, 0); }
#define REVERB_FLOAT_GET(NAME, field) \
    HLE(_ZN2nn5audio##NAME##EPKNS0_15I3dl2ReverbTypeE) { Reverb *rv = reverb_of(ARG(0)); ret_float(c, rv ? rv->field : 0.0f); }
#define REVERB_TIME(NAME, field) \
    HLE(_ZN2nn5audio##NAME##EPNS0_15I3dl2ReverbTypeENS_8TimeSpanE) { Reverb *rv = reverb_of(ARG(0)); if (rv) rv->field = (int64_t)ARG(1); }
#define REVERB_TIME_GET(NAME, field) \
    HLE(_ZN2nn5audio##NAME##EPKNS0_15I3dl2ReverbTypeE) { Reverb *rv = reverb_of(ARG(0)); RET(rv ? (uint64_t)rv->field : 0); }
HLE(_ZN2nn5audio22SetI3dl2ReverbRoomGainEPNS0_15I3dl2ReverbTypeEf) { Reverb *rv = reverb_of(ARG(0)); if (rv) rv->room = farg(c, 0); }
HLE(_ZN2nn5audio22GetI3dl2ReverbRoomGainEPKNS0_15I3dl2ReverbTypeE) { Reverb *rv = reverb_of(ARG(0)); ret_float(c, rv ? rv->room : 0.0f); }
HLE(_ZN2nn5audio24SetI3dl2ReverbRoomHfGainEPNS0_15I3dl2ReverbTypeEf) { Reverb *rv = reverb_of(ARG(0)); if (rv) rv->room_hf = farg(c, 0); }
HLE(_ZN2nn5audio24GetI3dl2ReverbRoomHfGainEPKNS0_15I3dl2ReverbTypeE) { Reverb *rv = reverb_of(ARG(0)); ret_float(c, rv ? rv->room_hf : 0.0f); }
HLE(_ZN2nn5audio29SetI3dl2ReverbReflectionsGainEPNS0_15I3dl2ReverbTypeEf) { Reverb *rv = reverb_of(ARG(0)); if (rv) rv->refl = farg(c, 0); }
HLE(_ZN2nn5audio29GetI3dl2ReverbReflectionsGainEPKNS0_15I3dl2ReverbTypeE) { Reverb *rv = reverb_of(ARG(0)); ret_float(c, rv ? rv->refl : 0.0f); }
HLE(_ZN2nn5audio24SetI3dl2ReverbReverbGainEPNS0_15I3dl2ReverbTypeEf) { Reverb *rv = reverb_of(ARG(0)); if (rv) rv->reverb = farg(c, 0); }
HLE(_ZN2nn5audio24GetI3dl2ReverbReverbGainEPKNS0_15I3dl2ReverbTypeE) { Reverb *rv = reverb_of(ARG(0)); ret_float(c, rv ? rv->reverb : 0.0f); }
HLE(_ZN2nn5audio36SetI3dl2ReverbLateReverbHfDecayRatioEPNS0_15I3dl2ReverbTypeEf) { Reverb *rv = reverb_of(ARG(0)); if (rv) rv->hf_ratio = farg(c, 0); }
HLE(_ZN2nn5audio36GetI3dl2ReverbLateReverbHfDecayRatioEPKNS0_15I3dl2ReverbTypeE) { Reverb *rv = reverb_of(ARG(0)); ret_float(c, rv ? rv->hf_ratio : 0.0f); }
HLE(_ZN2nn5audio33SetI3dl2ReverbLateReverbDiffusionEPNS0_15I3dl2ReverbTypeEf) { Reverb *rv = reverb_of(ARG(0)); if (rv) rv->diffusion = farg(c, 0); }
HLE(_ZN2nn5audio33GetI3dl2ReverbLateReverbDiffusionEPKNS0_15I3dl2ReverbTypeE) { Reverb *rv = reverb_of(ARG(0)); ret_float(c, rv ? rv->diffusion : 0.0f); }
HLE(_ZN2nn5audio31SetI3dl2ReverbLateReverbDensityEPNS0_15I3dl2ReverbTypeEf) { Reverb *rv = reverb_of(ARG(0)); if (rv) rv->density = farg(c, 0); }
HLE(_ZN2nn5audio31GetI3dl2ReverbLateReverbDensityEPKNS0_15I3dl2ReverbTypeE) { Reverb *rv = reverb_of(ARG(0)); ret_float(c, rv ? rv->density : 0.0f); }
HLE(_ZN2nn5audio25SetI3dl2ReverbHfReferenceEPNS0_15I3dl2ReverbTypeEf) { Reverb *rv = reverb_of(ARG(0)); if (rv) rv->hf_ref = farg(c, 0); }
HLE(_ZN2nn5audio25GetI3dl2ReverbHfReferenceEPKNS0_15I3dl2ReverbTypeE) { Reverb *rv = reverb_of(ARG(0)); ret_float(c, rv ? rv->hf_ref : 0.0f); }
HLE(_ZN2nn5audio21SetI3dl2ReverbDryGainEPNS0_15I3dl2ReverbTypeEf) { Reverb *rv = reverb_of(ARG(0)); if (rv) rv->dry = farg(c, 0); }
HLE(_ZN2nn5audio21GetI3dl2ReverbDryGainEPKNS0_15I3dl2ReverbTypeE) { Reverb *rv = reverb_of(ARG(0)); ret_float(c, rv ? rv->dry : 0.0f); }
HLE(_ZN2nn5audio33SetI3dl2ReverbLateReverbDecayTimeEPNS0_15I3dl2ReverbTypeENS_8TimeSpanE) { Reverb *rv = reverb_of(ARG(0)); if (rv) rv->decay_ns = (int64_t)ARG(1); }
HLE(_ZN2nn5audio33GetI3dl2ReverbLateReverbDecayTimeEPKNS0_15I3dl2ReverbTypeE) { Reverb *rv = reverb_of(ARG(0)); RET(rv ? (uint64_t)rv->decay_ns : 0); }
HLE(_ZN2nn5audio33SetI3dl2ReverbReflectionDelayTimeEPNS0_15I3dl2ReverbTypeENS_8TimeSpanE) { Reverb *rv = reverb_of(ARG(0)); if (rv) rv->refl_delay_ns = (int64_t)ARG(1); }
HLE(_ZN2nn5audio33GetI3dl2ReverbReflectionDelayTimeEPKNS0_15I3dl2ReverbTypeE) { Reverb *rv = reverb_of(ARG(0)); RET(rv ? (uint64_t)rv->refl_delay_ns : 0); }
HLE(_ZN2nn5audio33SetI3dl2ReverbLateReverbDelayTimeEPNS0_15I3dl2ReverbTypeENS_8TimeSpanE) { Reverb *rv = reverb_of(ARG(0)); if (rv) rv->late_delay_ns = (int64_t)ARG(1); }
HLE(_ZN2nn5audio33GetI3dl2ReverbLateReverbDelayTimeEPKNS0_15I3dl2ReverbTypeE) { Reverb *rv = reverb_of(ARG(0)); RET(rv ? (uint64_t)rv->late_delay_ns : 0); }
HLE(_ZN2nn5audio21SetI3dl2ReverbEnabledEPNS0_15I3dl2ReverbTypeEb) {
    Reverb *rv = reverb_of(ARG(0));
    if (rv) rv->enabled = (int)(ARG(1) & 1);
    AUT("audio: i3dl2 reverb %s", ARG(1) & 1 ? "on" : "off");
}
HLE(_ZN2nn5audio20IsI3dl2ReverbEnabledEPKNS0_15I3dl2ReverbTypeE) { Reverb *rv = reverb_of(ARG(0)); RET(rv ? rv->enabled : 0); }
HLE(_ZN2nn5audio25SetI3dl2ReverbInputOutputEPNS0_15I3dl2ReverbTypeEPKaS4_i) {
    Reverb *rv = reverb_of(ARG(0));
    if (!rv) return;
    const int n = (int)ARG(3) > MAX_CH ? MAX_CH : (int)ARG(3);
    for (int k = 0; k < n; k++) {
        rv->in[k] = *(int8_t *)GP(ARG(1) + k);
        rv->out[k] = *(int8_t *)GP(ARG(2) + k);
    }
    rv->n = n;
    AUT("audio: i3dl2 reverb %d channels: in %d %d out %d %d", n, rv->in[0], rv->in[1], rv->out[0], rv->out[1]);
}
HLE(_ZN2nn5audio25GetI3dl2ReverbInputOutputEPKNS0_15I3dl2ReverbTypeEPaS4_Pii) {
    Reverb *rv = reverb_of(ARG(0));
    const int n = rv ? rv->n : 0;
    for (int k = 0; k < n && k < (int)ARG(4); k++) {
        *(int8_t *)GP(ARG(1) + k) = rv->in[k];
        *(int8_t *)GP(ARG(2) + k) = rv->out[k];
    }
    if (ARG(3)) G32(ARG(3)) = (uint32_t)n;
}

/* ---- the other effects: standard reverb, delay, biquad filter (AddReverb, AddDelay, AddBiquadFilter) ------------
   Added to a sub or final mix, off until enabled, on the mix's first channels until SetXInputOutput says. Their
   settings take effect at once (as the I3DL2 reverb's). */
static int effect_slot_mix(Ctx *c, int used0, uint64_t mix_obj, const char *what) {
    const int m = mix_index(mix_obj);
    if (used0 < 0 || m < 0) {
        AUT("audio: %s refused (mix %d)", what, m);
        RET(0x1A9 << 9 | 153);   /* (out of effects: an audio result) */
        return -1;
    }
    return m;
}
static void effect_channels(int8_t *in, int8_t *out, int *n, Ctx *c) {   /* SetXInputOutput(effect, in, out, count) */
    const int k = (int)ARG(3) < 0 ? 0 : (int)ARG(3) > MAX_CH ? MAX_CH : (int)ARG(3);
    for (int i = 0; i < k; i++) {
        in[i] = *(int8_t *)GP(ARG(1) + i);
        out[i] = *(int8_t *)GP(ARG(2) + i);
    }
    *n = k;
}
static void effect_channels_get(const int8_t *in, const int8_t *out, int n, Ctx *c) {   /* GetXInputOutput(effect, in, out, &count, max) */
    for (int i = 0; i < n && i < (int)ARG(4); i++) {
        *(int8_t *)GP(ARG(1) + i) = in[i];
        *(int8_t *)GP(ARG(2) + i) = out[i];
    }
    if (ARG(3)) G32(ARG(3)) = (uint32_t)n;
}

/* AddReverb(config, ReverbType*, buffer, size, SubMixType* / FinalMixType*, channels) */
static void add_std_reverb(Ctx *c) {
    au_lock();
    int e = 0;
    while (e < MAX_EFFECTS && reverbs[e].used) e++;
    const int m = effect_slot_mix(c, e == MAX_EFFECTS ? -1 : e, ARG(4), "reverb");
    if (m < 0) { au_unlock(); return; }
    Reverb *rv = &reverbs[e];
    memset(rv, 0, sizeof *rv);
    rv->used = rv->standard = 1;
    rv->mix = m;
    rv->seq = effect_seq++;
    rv->n = (int)ARG(5) < 0 ? 0 : (int)ARG(5) > MAX_CH ? MAX_CH : (int)ARG(5);
    for (int k = 0; k < MAX_CH; k++) rv->in[k] = rv->out[k] = (int8_t)k;
    /* (defaults until the game's settings come) */
    rv->early_mode = 2; rv->late_mode = 1;
    rv->early_gain = 0.7f; rv->late_gain = 0.7f; rv->reverb_gain = 0.7f; rv->out_gain = 0.5f; rv->dry = 1.0f;
    rv->hf_ratio = 0.5f; rv->decay_ns = 1500000000ll; rv->refl_delay_ns = 10000000; rv->late_delay_ns = 20000000;
    put_handle(ARG(1), K_EFFECT, e);
    au_unlock();
    AUT("audio: reverb %d on mix %d, %d channels", e, m, rv->n);
    RET(0);
}
HLE(_ZN2nn5audio9AddReverbEPNS0_19AudioRendererConfigEPNS0_10ReverbTypeEPvmPNS0_10SubMixTypeEi) { add_std_reverb(c); }
HLE(_ZN2nn5audio9AddReverbEPNS0_19AudioRendererConfigEPNS0_10ReverbTypeEPvmPNS0_12FinalMixTypeEi) { add_std_reverb(c); }
static Reverb *std_reverb_of(uint64_t obj) { Reverb *rv = reverb_of(obj); return rv && rv->standard ? rv : NULL; }
HLE(_ZN2nn5audio18SetReverbEarlyGainEPNS0_10ReverbTypeEf) { au_lock(); Reverb *x = std_reverb_of(ARG(0)); if (x) x->early_gain = farg(c, 0); au_unlock(); }
HLE(_ZN2nn5audio18GetReverbEarlyGainEPKNS0_10ReverbTypeE) { Reverb *x = std_reverb_of(ARG(0)); ret_float(c, x ? x->early_gain : 0.0f); }
HLE(_ZN2nn5audio17SetReverbLateGainEPNS0_10ReverbTypeEf) { au_lock(); Reverb *x = std_reverb_of(ARG(0)); if (x) x->late_gain = farg(c, 0); au_unlock(); }
HLE(_ZN2nn5audio17GetReverbLateGainEPKNS0_10ReverbTypeE) { Reverb *x = std_reverb_of(ARG(0)); ret_float(c, x ? x->late_gain : 0.0f); }
HLE(_ZN2nn5audio32SetReverbHighFrequencyDecayRatioEPNS0_10ReverbTypeEf) { au_lock(); Reverb *x = std_reverb_of(ARG(0)); if (x) x->hf_ratio = farg(c, 0); au_unlock(); }
HLE(_ZN2nn5audio32GetReverbHighFrequencyDecayRatioEPKNS0_10ReverbTypeE) { Reverb *x = std_reverb_of(ARG(0)); ret_float(c, x ? x->hf_ratio : 0.0f); }
HLE(_ZN2nn5audio19SetReverbColorationEPNS0_10ReverbTypeEf) { au_lock(); Reverb *x = std_reverb_of(ARG(0)); if (x) x->coloration = farg(c, 0); au_unlock(); }
HLE(_ZN2nn5audio19GetReverbColorationEPKNS0_10ReverbTypeE) { Reverb *x = std_reverb_of(ARG(0)); ret_float(c, x ? x->coloration : 0.0f); }
HLE(_ZN2nn5audio19SetReverbReverbGainEPNS0_10ReverbTypeEf) { au_lock(); Reverb *x = std_reverb_of(ARG(0)); if (x) x->reverb_gain = farg(c, 0); au_unlock(); }
HLE(_ZN2nn5audio19GetReverbReverbGainEPKNS0_10ReverbTypeE) { Reverb *x = std_reverb_of(ARG(0)); ret_float(c, x ? x->reverb_gain : 0.0f); }
HLE(_ZN2nn5audio16SetReverbOutGainEPNS0_10ReverbTypeEf) { au_lock(); Reverb *x = std_reverb_of(ARG(0)); if (x) x->out_gain = farg(c, 0); au_unlock(); }
HLE(_ZN2nn5audio16GetReverbOutGainEPKNS0_10ReverbTypeE) { Reverb *x = std_reverb_of(ARG(0)); ret_float(c, x ? x->out_gain : 0.0f); }
HLE(_ZN2nn5audio16SetReverbDryGainEPNS0_10ReverbTypeEf) { au_lock(); Reverb *x = std_reverb_of(ARG(0)); if (x) x->dry = farg(c, 0); au_unlock(); }
HLE(_ZN2nn5audio16GetReverbDryGainEPKNS0_10ReverbTypeE) { Reverb *x = std_reverb_of(ARG(0)); ret_float(c, x ? x->dry : 0.0f); }
HLE(_ZN2nn5audio21SetReverbPredelayTimeEPNS0_10ReverbTypeENS_8TimeSpanE) { au_lock(); Reverb *x = std_reverb_of(ARG(0)); if (x) x->refl_delay_ns = (int64_t)ARG(1); au_unlock(); }
HLE(_ZN2nn5audio21GetReverbPredelayTimeEPKNS0_10ReverbTypeE) { Reverb *x = std_reverb_of(ARG(0)); RET(x ? (uint64_t)x->refl_delay_ns : 0); }
HLE(_ZN2nn5audio18SetReverbDecayTimeEPNS0_10ReverbTypeENS_8TimeSpanE) { au_lock(); Reverb *x = std_reverb_of(ARG(0)); if (x) x->decay_ns = (int64_t)ARG(1); au_unlock(); }
HLE(_ZN2nn5audio18GetReverbDecayTimeEPKNS0_10ReverbTypeE) { Reverb *x = std_reverb_of(ARG(0)); RET(x ? (uint64_t)x->decay_ns : 0); }
HLE(_ZN2nn5audio18SetReverbEarlyModeEPNS0_10ReverbTypeENS1_9EarlyModeE) { au_lock(); Reverb *x = std_reverb_of(ARG(0)); if (x) x->early_mode = (int)ARG(1); au_unlock(); }
HLE(_ZN2nn5audio18GetReverbEarlyModeEPKNS0_10ReverbTypeE) { Reverb *x = std_reverb_of(ARG(0)); RET(x ? (uint64_t)x->early_mode : 0); }
HLE(_ZN2nn5audio17SetReverbLateModeEPNS0_10ReverbTypeENS1_8LateModeE) { au_lock(); Reverb *x = std_reverb_of(ARG(0)); if (x) x->late_mode = (int)ARG(1); au_unlock(); }
HLE(_ZN2nn5audio17GetReverbLateModeEPKNS0_10ReverbTypeE) { Reverb *x = std_reverb_of(ARG(0)); RET(x ? (uint64_t)x->late_mode : 0); }
HLE(_ZN2nn5audio16SetReverbEnabledEPNS0_10ReverbTypeEb) {
    au_lock();
    Reverb *x = std_reverb_of(ARG(0));
    if (x) x->enabled = (int)(ARG(1) & 1);
    au_unlock();
    AUT("audio: reverb %s", ARG(1) & 1 ? "on" : "off");
}
HLE(_ZN2nn5audio15IsReverbEnabledEPKNS0_10ReverbTypeE) { Reverb *x = std_reverb_of(ARG(0)); RET(x ? x->enabled : 0); }
HLE(_ZN2nn5audio20SetReverbInputOutputEPNS0_10ReverbTypeEPKaS4_i) {
    au_lock();
    Reverb *x = std_reverb_of(ARG(0));
    if (x) effect_channels(x->in, x->out, &x->n, c);
    au_unlock();
}
HLE(_ZN2nn5audio20GetReverbInputOutputEPKNS0_10ReverbTypeEPaS4_Pii) {
    Reverb *x = std_reverb_of(ARG(0));
    if (x) effect_channels_get(x->in, x->out, x->n, c);
    else if (ARG(3)) G32(ARG(3)) = 0;
}

/* AddDelay(config, DelayType*, buffer, size, SubMixType* / FinalMixType*, TimeSpan maximum delay, channels) */
static Delay *delay_of(uint64_t obj) {
    const int i = get_handle(obj, K_EFFECT);
    return i >= 0 && i < MAX_EFFECTS && delays[i].used ? &delays[i] : NULL;
}
static void add_delay(Ctx *c) {
    au_lock();
    int e = 0;
    while (e < MAX_EFFECTS && delays[e].used) e++;
    const int m = effect_slot_mix(c, e == MAX_EFFECTS ? -1 : e, ARG(4), "delay");
    if (m < 0) { au_unlock(); return; }
    const double want = (double)(int64_t)ARG(5) * RATE / 1e9 + 1;
    const int max = want < 2 ? 2 : want > DELAY_MAX ? DELAY_MAX : (int)want;
    float *line = calloc((size_t)MAX_CH * (size_t)max, sizeof *line);
    if (!line) {
        au_unlock();
        RET(0x1A9 << 9 | 153);
        return;
    }
    Delay *dl = &delays[e];
    free(dl->line);
    memset(dl, 0, sizeof *dl);
    dl->used = 1;
    dl->mix = m;
    dl->seq = effect_seq++;
    dl->line = line;
    dl->max = max;
    dl->n = (int)ARG(6) < 0 ? 0 : (int)ARG(6) > MAX_CH ? MAX_CH : (int)ARG(6);
    for (int k = 0; k < MAX_CH; k++) dl->in[k] = dl->out[k] = (int8_t)k;
    dl->time_ns = (int64_t)ARG(5);
    dl->in_gain = 0.5f; dl->feedback = 0.4f; dl->dry = 1.0f; dl->lowpass = 0.3f;
    put_handle(ARG(1), K_EFFECT, e);
    au_unlock();
    AUT("audio: delay %d on mix %d, %d channels, at most %d samples", e, m, dl->n, max);
    RET(0);
}
HLE(_ZN2nn5audio8AddDelayEPNS0_19AudioRendererConfigEPNS0_9DelayTypeEPvmPNS0_10SubMixTypeENS_8TimeSpanEi) { add_delay(c); }
HLE(_ZN2nn5audio8AddDelayEPNS0_19AudioRendererConfigEPNS0_9DelayTypeEPvmPNS0_12FinalMixTypeENS_8TimeSpanEi) { add_delay(c); }
HLE(_ZN2nn5audio14SetDelayInGainEPNS0_9DelayTypeEf) { au_lock(); Delay *x = delay_of(ARG(0)); if (x) x->in_gain = farg(c, 0); au_unlock(); }
HLE(_ZN2nn5audio14GetDelayInGainEPKNS0_9DelayTypeE) { Delay *x = delay_of(ARG(0)); ret_float(c, x ? x->in_gain : 0.0f); }
HLE(_ZN2nn5audio20SetDelayFeedbackGainEPNS0_9DelayTypeEf) { au_lock(); Delay *x = delay_of(ARG(0)); if (x) x->feedback = farg(c, 0); au_unlock(); }
HLE(_ZN2nn5audio20GetDelayFeedbackGainEPKNS0_9DelayTypeE) { Delay *x = delay_of(ARG(0)); ret_float(c, x ? x->feedback : 0.0f); }
HLE(_ZN2nn5audio15SetDelayDryGainEPNS0_9DelayTypeEf) { au_lock(); Delay *x = delay_of(ARG(0)); if (x) x->dry = farg(c, 0); au_unlock(); }
HLE(_ZN2nn5audio15GetDelayDryGainEPKNS0_9DelayTypeE) { Delay *x = delay_of(ARG(0)); ret_float(c, x ? x->dry : 0.0f); }
HLE(_ZN2nn5audio21SetDelayChannelSpreadEPNS0_9DelayTypeEf) { au_lock(); Delay *x = delay_of(ARG(0)); if (x) x->spread = farg(c, 0); au_unlock(); }
HLE(_ZN2nn5audio21GetDelayChannelSpreadEPKNS0_9DelayTypeE) { Delay *x = delay_of(ARG(0)); ret_float(c, x ? x->spread : 0.0f); }
HLE(_ZN2nn5audio21SetDelayLowPassAmountEPNS0_9DelayTypeEf) { au_lock(); Delay *x = delay_of(ARG(0)); if (x) x->lowpass = farg(c, 0); au_unlock(); }
HLE(_ZN2nn5audio21GetDelayLowPassAmountEPKNS0_9DelayTypeE) { Delay *x = delay_of(ARG(0)); ret_float(c, x ? x->lowpass : 0.0f); }
HLE(_ZN2nn5audio12SetDelayTimeEPNS0_9DelayTypeENS_8TimeSpanE) { au_lock(); Delay *x = delay_of(ARG(0)); if (x) x->time_ns = (int64_t)ARG(1); au_unlock(); }
HLE(_ZN2nn5audio12GetDelayTimeEPKNS0_9DelayTypeE) { Delay *x = delay_of(ARG(0)); RET(x ? (uint64_t)x->time_ns : 0); }
HLE(_ZN2nn5audio15SetDelayEnabledEPNS0_9DelayTypeEb) {
    au_lock();
    Delay *x = delay_of(ARG(0));
    if (x) x->enabled = (int)(ARG(1) & 1);
    au_unlock();
    AUT("audio: delay %s", ARG(1) & 1 ? "on" : "off");
}
HLE(_ZN2nn5audio14IsDelayEnabledEPKNS0_9DelayTypeE) { Delay *x = delay_of(ARG(0)); RET(x ? x->enabled : 0); }
HLE(_ZN2nn5audio19SetDelayInputOutputEPNS0_9DelayTypeEPKaS4_i) {
    au_lock();
    Delay *x = delay_of(ARG(0));
    if (x) effect_channels(x->in, x->out, &x->n, c);
    au_unlock();
}
HLE(_ZN2nn5audio19GetDelayInputOutputEPKNS0_9DelayTypeEPaS4_Pii) {
    Delay *x = delay_of(ARG(0));
    if (x) effect_channels_get(x->in, x->out, x->n, c);
    else if (ARG(3)) G32(ARG(3)) = 0;
}
HLE(_ZN2nn5audio16IsDelayRemovableEPKNS0_9DelayTypeE) { RET(1); }

/* AddBiquadFilter(config, BiquadFilterType*, SubMixType* / FinalMixType*): on all of the mix's channels (at most 8) */
static MixBiquad *mix_biquad_of(uint64_t obj) {
    const int i = get_handle(obj, K_EFFECT);
    return i >= 0 && i < MAX_EFFECTS && mix_biquads[i].used ? &mix_biquads[i] : NULL;
}
static void add_mix_biquad(Ctx *c) {
    au_lock();
    int e = 0;
    while (e < MAX_EFFECTS && mix_biquads[e].used) e++;
    const int m = effect_slot_mix(c, e == MAX_EFFECTS ? -1 : e, ARG(2), "biquad filter");
    if (m < 0) { au_unlock(); return; }
    MixBiquad *f = &mix_biquads[e];
    memset(f, 0, sizeof *f);
    f->used = 1;
    f->mix = m;
    f->seq = effect_seq++;
    f->n = mixes[m].buffers < 0 ? 0 : mixes[m].buffers > MAX_CH ? MAX_CH : mixes[m].buffers;
    for (int k = 0; k < MAX_CH; k++) f->in[k] = f->out[k] = (int8_t)k;
    f->b[0] = 1.0f;
    put_handle(ARG(1), K_EFFECT, e);
    au_unlock();
    AUT("audio: biquad filter %d on mix %d, %d channels", e, m, f->n);
    RET(0);
}
HLE(_ZN2nn5audio15AddBiquadFilterEPNS0_19AudioRendererConfigEPNS0_16BiquadFilterTypeEPNS0_10SubMixTypeE) { add_mix_biquad(c); }
HLE(_ZN2nn5audio15AddBiquadFilterEPNS0_19AudioRendererConfigEPNS0_16BiquadFilterTypeEPNS0_12FinalMixTypeE) { add_mix_biquad(c); }
/* SetBiquadFilterParameter(BiquadFilterType*, const TBiquadFilterParameter<float>&: bool @0, numerator[3] @4,
   additive-feedback denominator[2] @16) */
HLE(_ZN2nn5audio24SetBiquadFilterParameterEPNS0_16BiquadFilterTypeERKNS0_22TBiquadFilterParameterIfEE) {
    au_lock();
    MixBiquad *f = mix_biquad_of(ARG(0));
    if (f && ARG(1)) {
        f->on = *(uint8_t *)GP(ARG(1)) != 0;
        memcpy(f->b, GP(ARG(1) + 4), sizeof f->b);
        memcpy(f->a, GP(ARG(1) + 16), sizeof f->a);
        static int logged;
        if (f->on && logged++ < 8)
            AUT("audio: biquad filter %d: b %.3f %.3f %.3f a %.3f %.3f", (int)(f - mix_biquads), f->b[0], f->b[1], f->b[2],
                f->a[0], f->a[1]);
    }
    au_unlock();
}
HLE(_ZN2nn5audio22SetBiquadFilterEnabledEPNS0_16BiquadFilterTypeEb) {
    au_lock();
    MixBiquad *x = mix_biquad_of(ARG(0));
    if (x) x->enabled = (int)(ARG(1) & 1);
    au_unlock();    AUT("audio: biquad filter %s", ARG(1) & 1 ? "on" : "off");
}
HLE(_ZN2nn5audio21IsBiquadFilterEnabledEPKNS0_16BiquadFilterTypeE) { MixBiquad *x = mix_biquad_of(ARG(0)); RET(x ? x->enabled : 0); }
HLE(_ZN2nn5audio26SetBiquadFilterInputOutputEPNS0_16BiquadFilterTypeEPKaS4_i) {
    au_lock();
    MixBiquad *x = mix_biquad_of(ARG(0));
    if (x) effect_channels(x->in, x->out, &x->n, c);
    au_unlock();
}
HLE(_ZN2nn5audio26GetBiquadFilterInputOutputEPKNS0_16BiquadFilterTypeEPaS4_Pii) {
    MixBiquad *x = mix_biquad_of(ARG(0));
    if (x) effect_channels_get(x->in, x->out, x->n, c);
    else if (ARG(3)) G32(ARG(3)) = 0;
}
/* aux effects pass through (nothing is sent to the game's buffers): their switch and channels change nothing */
HLE(_ZN2nn5audio13SetAuxEnabledEPNS0_7AuxTypeEb) {}
HLE(_ZN2nn5audio17SetAuxInputOutputEPNS0_7AuxTypeEPKaS4_i) {}
/* float answers (an import we leave out returns 0 in x0 only: s0 would hold whatever was there) */
HLE(_ZN2nn5audio26GetAudioDeviceOutputVolumeEPKNS0_15AudioDeviceNameE) { ret_float(c, 1.0f); }
HLE(_ZN2nn5audio34GetAudioRendererVoiceDropParameterENS0_19AudioRendererHandleE) { ret_float(c, 1.0f); }
HLE(_ZN2nn5audio34SetAudioRendererVoiceDropParameterENS0_19AudioRendererHandleEf) {}
