/*
 * voice.c — synths written in the song: the engine that plays a voice
 * function per note, and the building blocks it calls (see voice.h).
 *
 * Blocks keep their state in "slots" on the note's voice, handed out in
 * call order: each sample the counter goes back to 0, so the n-th block
 * called always gets slot n. A slot also remembers which kind of block
 * made it; if a different block shows up (the voice called them in a
 * different order), the slot starts over instead of reading another
 * block's state, and a warning says why it may click.
 *
 * Voices run at 2 x audio.rate and come back down through the same
 * half-band filter as the stock synth.
 */
#include "cm7math.h"
#include "synth_dsp.h"
#include "voice.h"
#include "stream.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    SLOT_FREE, SLOT_OSC, SLOT_UNISON, SLOT_ENV, SLOT_GLIDE, SLOT_SLEW,
    SLOT_SVF, SLOT_LADDER, SLOT_COMB, SLOT_PATCH, SLOT_LINE, SLOT_ALLPASS, SLOT_ONEPOLE, SLOT_MEMORY
};

#define SLOT_MAX   4096          /* a runaway loop, not a synth           */
#define COMB_MIN_HZ 10.0f        /* longest comb delay: 1/10 s            */

typedef struct { float *buf; uint32_t size, pos; float lp; } comb_state;
struct voice_line { float *buf; uint32_t size, pos; };   /* on the heap: handles stay valid */

struct voice_slot {
    int   kind;
    void *heap;                  /* comb buffer, patch voice: freed with the slot */
    /* a coefficient (tan, exp ...) of two inputs, kept while their bits stay
     * the same: the usual case (a filter at a fixed frequency) costs a compare */
    uint32_t ck_a, ck_b;
    float    ck;
    bool     ck_ok;
    union {
        struct { double phase; } osc;
        osc_voice    uni;
        env_state    env;
        struct { float oct, coef; } glide;
        struct { float y; } slew;
        svf_state    svf;
        ladder_state lad;
        comb_state   comb;
        struct { float x1, y1; } ap;
        struct { float y; } op;
    } u;
};

/* per render thread: voices of different sounds play on different threads */
static __thread voice cur;       /* the voice being played, NULL outside one */
static __thread bool warned_outside, warned_order, warned_max, warned_nan;

static void slot_clear(struct voice_slot *s)
{
    if (s->kind == SLOT_COMB) free(s->u.comb.buf);
    if (s->kind == SLOT_LINE && s->heap) free(((struct voice_line *)s->heap)->buf);
    free(s->heap);
    memset(s, 0, sizeof *s);
}

static struct voice_slot *take_slow(int kind, bool *fresh);

/* The next slot, for a block of `kind`. *fresh: it is new (initialise it).
 * Every block calls this every sample: after the first sample the slot is
 * always there and already this block's, so that path is a few loads. */
static inline __attribute__((always_inline)) struct voice_slot *take(int kind, bool *fresh)
{
    voice v = cur;
    if (__builtin_expect(v != NULL && v->slot_at_ < v->slot_count_, 1)) {
        struct voice_slot *s = &v->slot_[v->slot_at_];
        if (__builtin_expect(s->kind == kind, 1)) {
            v->slot_at_++;
            *fresh = false;
            return s;
        }
    }
    return take_slow(kind, fresh);
}

static __attribute__((noinline)) struct voice_slot *take_slow(int kind, bool *fresh)
{
    voice v = cur;
    if (!v) {
        if (!warned_outside) fprintf(stderr, "synth blocks (saw, adsr, ladder, ...) only work inside a voice function\n");
        warned_outside = true;
        return NULL;
    }
    if (v->slot_at_ == v->slot_count_) {
        if (v->slot_count_ == SLOT_MAX) {
            if (!warned_max) fprintf(stderr, "voice: more than %d blocks in one sample; the rest are silent\n", SLOT_MAX);
            warned_max = true;
            return NULL;
        }
        if (v->slot_count_ == v->slot_cap_) {
            uint32_t cap = v->slot_cap_ ? v->slot_cap_ * 2 : 16;
            struct voice_slot *s = realloc(v->slot_, cap * sizeof *s);
            if (!s) return NULL;
            v->slot_ = s;
            v->slot_cap_ = cap;
        }
        memset(&v->slot_[v->slot_count_++], 0, sizeof *v->slot_);
    }
    struct voice_slot *s = &v->slot_[v->slot_at_++];
    *fresh = s->kind != kind;
    if (*fresh) {
        if (s->kind != SLOT_FREE && !warned_order) {
            fprintf(stderr, "voice: its blocks were called in a different order than before "
                            "(one behind an if?), so some restarted: call every block every sample\n");
            warned_order = true;
        }
        slot_clear(s);
        s->kind = kind;
    }
    return s;
}

static rng *voice_rng(void) { return (rng *)&cur->rng_; }

/* the slot's kept coefficient for inputs (a, b), if it has one */
static inline bool coef_hit(struct voice_slot *s, float a, float b, float *out)
{
    uint32_t ua, ub;
    memcpy(&ua, &a, sizeof ua);
    memcpy(&ub, &b, sizeof ub);
    if (s->ck_ok && s->ck_a == ua && s->ck_b == ub) { *out = s->ck; return true; }
    s->ck_a = ua;
    s->ck_b = ub;
    return false;
}
static inline float coef_keep(struct voice_slot *s, float v) { s->ck = v; s->ck_ok = true; return v; }

/* ------------------------------------------------------------------ */
/*  Oscillators                                                        */
/* ------------------------------------------------------------------ */

static float run_osc(int wave, float hz, float pw, float pm)
{
    bool fresh;
    struct voice_slot *s = take(SLOT_OSC, &fresh);
    if (!s) return 0;
    double dt = hz / cur->rate;
    if (dt > 0.5) dt = 0.5; else if (dt < -0.5) dt = -0.5;
    double t = pm != 0 ? frac(s->u.osc.phase + pm / (2.0 * M_PI)) : s->u.osc.phase;
    float y = osc_wave(wave, t, fabs(dt) + 1e-12, clampf(pw, 0.05f, 0.95f), voice_rng());
    s->u.osc.phase = frac(s->u.osc.phase + dt);
    return y;
}

float osc(waveform w, float hz)          { return run_osc(w, hz, 0.5f, 0); }
float saw(float hz)                      { return run_osc(WAVE_SAW, hz, 0.5f, 0); }
float square(float hz)                   { return run_osc(WAVE_SQUARE, hz, 0.5f, 0); }
float pulse(float hz, float width)       { return run_osc(WAVE_SQUARE, hz, width, 0); }
float triangle(float hz)                 { return run_osc(WAVE_TRIANGLE, hz, 0.5f, 0); }
float sine(float hz)                     { return run_osc(WAVE_SINE, hz, 0.5f, 0); }
float lfo(float hz)                      { return run_osc(WAVE_SINE, hz, 0.5f, 0); }
float fm(float hz, float mod)            { return run_osc(WAVE_SINE, hz, 0.5f, mod); }
float noise(void)                        { return cur ? rng_bipolar(voice_rng()) : 0.0f; }

stereo unison(waveform w, float hz, int voices, float detune_cents, float width)
{
    bool fresh;
    struct voice_slot *s = take(SLOT_UNISON, &fresh);
    if (!s) return (stereo){ 0, 0 };
    osc_voice *ov = &s->u.uni;
    if (fresh) {
        osc_params p = { .wave = (uint8_t)w, .level = 1, .pulse_width = 0.5f,
                         .unison = (uint8_t)(voices < 1 ? 1 : voices > MAX_UNISON ? MAX_UNISON : voices),
                         .unison_detune = detune_cents, .unison_width = width };
        osc_voice_init(ov, &p, voice_rng());
    }
    stereo out = { 0, 0 };
    for (int u = 0; u < ov->n; u++) {
        double dt = hz * ov->ratio[u] / cur->rate;
        if (dt > 0.5) dt = 0.5; else if (dt < 0) dt = 0;
        float y = osc_wave(w, ov->phase[u], dt + 1e-12, 0.5f, voice_rng());
        out.l += y * ov->gl[u];
        out.r += y * ov->gr[u];
        ov->phase[u] = frac(ov->phase[u] + dt);
    }
    return out;
}

/* ------------------------------------------------------------------ */
/*  Envelopes and smoothing                                            */
/* ------------------------------------------------------------------ */

float adsr(float attack, float decay, float sustain, float release)
{
    bool fresh;
    struct voice_slot *s = take(SLOT_ENV, &fresh);
    if (!s) return 0;
    env_state *e = &s->u.env;
    if (fresh) env_init(e, &(envelope){ attack, decay, sustain, release }, cur->rate);
    if (!cur->gate && e->stage < ENV_RELEASE) e->stage = ENV_RELEASE;
    return env_tick(e);
}

float glide(float seconds)
{
    bool fresh;
    struct voice_slot *s = take(SLOT_GLIDE, &fresh);
    if (!s) return 0;
    if (fresh) {
        s->u.glide.oct = cur->from_hz > 0 && cur->hz > 0 ? cm7_log2f(cur->from_hz / cur->hz) : 0.0f;
        s->u.glide.coef = seconds > 0 ? env_coef(seconds, cur->rate) : 0.0f;
    }
    s->u.glide.oct *= s->u.glide.coef;
    return cur->hz * cm7_exp2f(s->u.glide.oct);
}

float slew(float x, float seconds)
{
    bool fresh;
    struct voice_slot *s = take(SLOT_SLEW, &fresh);
    if (!s) return x;
    if (fresh) s->u.slew.y = x;
    float c;
    if (!coef_hit(s, seconds, cur->rate, &c)) c = coef_keep(s, seconds > 0 ? env_coef(seconds, cur->rate) : 0.0f);
    s->u.slew.y = x + (s->u.slew.y - x) * c;
    return s->u.slew.y;
}

/* ------------------------------------------------------------------ */
/*  Filters and shapers                                                */
/* ------------------------------------------------------------------ */

static float filter_g(float hz)
{
    float fc = clampf(hz, 16.0f, cur->rate * 0.47f);
    return cm7_tanf((float)M_PI * fc / cur->rate);
}

float voice_svf_f(float x, float hz, float res, int kind)
{
    bool fresh;
    struct voice_slot *s = take(SLOT_SVF, &fresh);
    if (!s) return 0;
    float g;
    if (!coef_hit(s, hz, cur->rate, &g)) g = coef_keep(s, filter_g(hz));
    float y = svf_tick(&s->u.svf, x, g, 2.0f - 1.98f * clampf(res, 0, 1), kind);
    return isfinite(y) ? y : (s->u.svf = (svf_state){ 0 }, 0.0f);
}

stereo voice_svf_s(stereo x, float hz, float res, int kind)
{
    float l = voice_svf_f(x.l, hz, res, kind);
    return (stereo){ l, voice_svf_f(x.r, hz, res, kind) };
}

float voice_ladder_f(float x, float hz, float res)
{
    bool fresh;
    struct voice_slot *s = take(SLOT_LADDER, &fresh);
    if (!s) return 0;
    /* same gain staging as the stock synth's ladder at drive 0 */
    return ladder_tick(&s->u.lad, x * 0.5f, filter_g(hz), 4.0f * clampf(res, 0, 1)) * 2.0f;
}

stereo voice_ladder_s(stereo x, float hz, float res)
{
    float l = voice_ladder_f(x.l, hz, res);
    return (stereo){ l, voice_ladder_f(x.r, hz, res) };
}

float voice_drive_f(float x, float amount)
{
    float d = 1.0f + 9.0f * clampf(amount, 0, 1);
    return cm7_tanhf(x * d) / sqrtf(d);
}

stereo voice_drive_s(stereo x, float amount) { return (stereo){ voice_drive_f(x.l, amount), voice_drive_f(x.r, amount) }; }

float voice_fold_f(float x, float amount)
{
    /* sine folder: gentle at 0, folds over and over as amount goes to 1 */
    return cm7_sinf(x * (1.0f + 6.0f * clampf(amount, 0, 1)) * (float)M_PI * 0.5f);
}

stereo voice_fold_s(stereo x, float amount) { return (stereo){ voice_fold_f(x.l, amount), voice_fold_f(x.r, amount) }; }

float comb(float x, float hz, float feedback, float damping)
{
    bool fresh;
    struct voice_slot *s = take(SLOT_COMB, &fresh);
    if (!s) return 0;
    comb_state *c = &s->u.comb;
    if (fresh) {
        c->size = (uint32_t)(cur->rate / COMB_MIN_HZ) + 8;
        c->buf = calloc(c->size, sizeof *c->buf);
        if (!c->buf) { c->size = 0; return 0; }
    }
    if (!c->buf) return 0;

    /* the damping low-pass delays the loop by d/(1-d) samples: take that
     * off the line so the string stays in tune */
    float d = 0.9f * clampf(damping, 0, 1);
    float len = cur->rate / (hz > COMB_MIN_HZ ? hz : COMB_MIN_HZ) - d / (1.0f - d);
    if (len < 2.0f) len = 2.0f;
    if (len > c->size - 4) len = (float)(c->size - 4);

    /* 4-point Hermite read, len samples back */
    float rp = (float)c->pos - len;
    while (rp < 0) rp += c->size;
    uint32_t i1 = (uint32_t)rp;
    float f = rp - i1;
    uint32_t i0 = (i1 + c->size - 1) % c->size, i2 = (i1 + 1) % c->size, i3 = (i1 + 2) % c->size;
    float y0 = c->buf[i0], y1 = c->buf[i1 % c->size], y2 = c->buf[i2], y3 = c->buf[i3];
    float c1 = 0.5f * (y2 - y0), c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    float delayed = ((c3 * f + c2) * f + c1) * f + y1;

    c->lp = delayed + d * (c->lp - delayed);
    float y = x + clampf(feedback, -0.9999f, 0.9999f) * c->lp;
    if (!isfinite(y)) { memset(c->buf, 0, c->size * sizeof *c->buf); c->lp = 0; y = 0; }
    c->buf[c->pos] = y;
    c->pos = (c->pos + 1) % c->size;
    return y;
}

/* 4-point Hermite read of buf (ring of `size`, next write at `pos`), `len` samples back */
static float ring_read(const float *buf, uint32_t size, uint32_t pos, float len)
{
    float rp = (float)pos - len;
    while (rp < 0) rp += size;
    uint32_t i1 = (uint32_t)rp % size;
    float f = rp - floorf(rp);
    uint32_t i0 = (i1 + size - 1) % size, i2 = (i1 + 1) % size, i3 = (i1 + 2) % size;
    float y0 = buf[i0], y1 = buf[i1], y2 = buf[i2], y3 = buf[i3];
    float c1 = 0.5f * (y2 - y0), c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return ((c3 * f + c2) * f + c1) * f + y1;
}

delay_line line(float max_seconds)
{
    bool fresh;
    struct voice_slot *s = take(SLOT_LINE, &fresh);
    if (!s) return (delay_line){ NULL };
    if (fresh) {
        struct voice_line *l = calloc(1, sizeof *l);
        float secs = max_seconds > 0 ? (max_seconds < 10 ? max_seconds : 10) : 0.1f;
        if (l) {
            l->size = (uint32_t)(secs * cur->rate) + 8;
            l->buf = calloc(l->size, sizeof *l->buf);
            if (!l->buf) { free(l); l = NULL; }
        }
        s->heap = l;
    }
    return (delay_line){ s->heap };
}

float tap(delay_line d, float seconds)
{
    if (!d.l || !cur) return 0;
    float len = seconds * cur->rate;
    if (!(len >= 3.0f)) len = 3.0f;               /* also catches NaN */
    if (len > d.l->size - 4) len = (float)(d.l->size - 4);
    return ring_read(d.l->buf, d.l->size, d.l->pos, len);
}

void feed(delay_line d, float x)
{
    if (!d.l) return;
    d.l->buf[d.l->pos] = isfinite(x) ? x : 0.0f;
    d.l->pos = (d.l->pos + 1) % d.l->size;
}

float *memory(int count)
{
    static __thread float spare[1024];   /* outside a voice / out of memory: harmless scratch */
    bool fresh;
    struct voice_slot *s = take(SLOT_MEMORY, &fresh);
    if (!s) return memset(spare, 0, sizeof spare);
    if (fresh) s->heap = calloc(count > 0 ? (size_t)count : 1, sizeof(float));
    return s->heap ? s->heap : memset(spare, 0, sizeof spare);
}

float allpass(float x, float a)
{
    bool fresh;
    struct voice_slot *s = take(SLOT_ALLPASS, &fresh);
    if (!s) return 0;
    a = clampf(a, -0.999f, 0.999f);
    float y = a * x + s->u.ap.x1 - a * s->u.ap.y1;
    s->u.ap.x1 = x;
    s->u.ap.y1 = y;
    return y;
}

float onepole(float x, float hz)
{
    bool fresh;
    struct voice_slot *s = take(SLOT_ONEPOLE, &fresh);
    if (!s) return 0;
    float p;
    if (!coef_hit(s, hz, cur->rate, &p)) p = coef_keep(s, cm7_expf(-2.0f * (float)M_PI * clampf(hz, 1.0f, cur->rate * 0.49f) / cur->rate));
    s->u.op.y = x + p * (s->u.op.y - x);
    return s->u.op.y;
}

stereo pan(float x, float where)
{
    float ang = (clampf(where, -1, 1) + 1.0f) * (float)M_PI / 4.0f;
    return (stereo){ x * cm7_cosf(ang) * (float)M_SQRT2, x * cm7_sinf(ang) * (float)M_SQRT2 };
}

/* ------------------------------------------------------------------ */
/*  A stock synth patch as a block                                     */
/* ------------------------------------------------------------------ */

stereo patch_voice(synth_patch p)
{
    bool fresh;
    struct voice_slot *s = take(SLOT_PATCH, &fresh);
    if (!s) return (stereo){ 0, 0 };
    if (fresh) {
        s->heap = malloc(sizeof(patch_voice_state));
        if (!s->heap) return (stereo){ 0, 0 };
        patch_voice_init(s->heap, &p, cur->pitch, cur->edo, (uint8_t)(cur->vel * 127.0f + 0.5f),
                         cur->from_hz, cur->frame_, cur->seed_);
    }
    if (!s->heap) return (stereo){ 0, 0 };
    stereo out;
    patch_voice_tick(s->heap, &p, cur->gate, &out.l, &out.r);
    return out;
}


/* ------------------------------------------------------------------ */
/*  The engine: an instrument playing a part, as a node of the graph   */
/* ------------------------------------------------------------------ */

/*
 * Each note is its own voice from its start until it has rung out. Notes
 * take turns in fixed blocks of IGRID frames counted from the sound's own
 * frame 0: block by block, every sounding note advances to the block's end,
 * in note order. So when voices share something (a global they write),
 * they meet it in the same order however the frames are asked for.
 */
#define IGRID 64

const voice_hooks *audio_voice_hooks;

typedef struct {
    note_event e;
    uint32_t at, gate, last, seed, index, id;
    float    from_hz;
} instr_note_par;

typedef struct {
    instrument ins;
    uint32_t count, len, quiet_max, tail;
    float    g, rate;
    instr_note_par *n;          /* by start */
    void    *cap;               /* what the runtime kept for its voices (Cm7) */
} instr_par;

typedef struct {
    voice_state v;
    halfband hb;
    uint32_t i, quiet, flushing;
} instr_voice;

typedef struct {
    instr_voice **voice;        /* by note, while it sounds */
    uint32_t *active, nactive;
    uint32_t next;
    int64_t  end;               /* furthest frame a note wrote */
    int64_t  b0;                /* the block in bl/br (-1: none) */
    float    bl[IGRID], br[IGRID];
    /* parallel voices: a chunk rendered at once (every note in it on the pool) */
    float   *cl, *cr;
    int64_t  c0, c1;            /* frames [c0, c1) in cl/cr (c0 -1: none) */
    uint32_t cgrow;             /* chunks so far: they start small (live play starts at once) and grow */
} instr_st;

/* notes by start; at the same start, as written (qsort isn't stable, and
 * C libraries differ: the order must not depend on which one) */
typedef struct { note_event e; uint32_t id; } note_at;
static int by_start(const void *a, const void *b)
{
    const note_at *x = a, *y = b;
    if (x->e.start != y->e.start) return (x->e.start > y->e.start) - (x->e.start < y->e.start);
    return (x->id > y->id) - (x->id < y->id);
}

static bool instr_start(sinst *I, void *vst)
{
    instr_st *st = vst;
    const instr_par *p = I->n->par;
    warned_outside = warned_order = warned_max = warned_nan = false;
    st->b0 = -1;
    st->c0 = -1;
    if (!p->count || (!p->ins.voice && !p->ins.voice_stereo)) { I->end = p->len ? p->len : 1; return true; }
    st->voice = calloc(p->count, sizeof *st->voice);
    st->active = calloc(p->count, sizeof *st->active);
    return st->voice && st->active;
}

static void voice_free(instr_voice *sv)
{
    if (!sv) return;
    for (uint32_t k = 0; k < sv->v.slot_count_; k++) slot_clear(&sv->v.slot_[k]);
    free(sv->v.slot_);
    free(sv);
}

static void instr_stop(sinst *I, void *vst)
{
    instr_st *st = vst;
    const instr_par *p = I->n->par;
    for (uint32_t i = 0; st->voice && i < p->count; i++) voice_free(st->voice[i]);
    free(st->voice);
    free(st->active);
    free(st->cl);
    if (p->cap && audio_voice_hooks && audio_voice_hooks->inst_done) audio_voice_hooks->inst_done(I, p->cap);
}

/* Play a note until its next output frame would be >= F. False: it ended. */
static bool instr_voice_run(instr_voice *sv, const instr_par *p, const instr_note_par *np,
                            int64_t b0, int64_t F, float *L, float *R)
{
    const instrument *ins = &p->ins;
    voice_state *v = &sv->v;
    for (;;) {
        uint32_t i = sv->i;
        if (!(i & 1) && (int64_t)np->at + (i >> 1) - HB_DELAY >= F) return true;
        float l = 0, r = 0;
        if (!sv->flushing) {
            v->gate = i < np->gate;
            v->t = i / (double)p->rate;
            v->slot_at_ = 0;
            cur = v;
            if (ins->voice) l = r = ins->voice(v);
            else { stereo s = ins->voice_stereo(v); l = s.l; r = s.r; }
            cur = NULL;
            if (!isfinite(l) || !isfinite(r)) {
                if (!warned_nan) fprintf(stderr, "voice: a note went to inf/NaN (a filter blew up?); it was cut\n");
                warned_nan = true;
                l = r = 0;
                v->done = true;
            }
            l *= p->g; r *= p->g;
            if (!v->gate) sv->quiet = fabsf(l) < 1e-5f && fabsf(r) < 1e-5f ? sv->quiet + 1 : 0;
            if (v->done || sv->quiet > p->quiet_max || i + 1 >= np->last) sv->flushing = 1;
        } else if (++sv->flushing > HB_TAPS + 2) {
            return false;
        }
        hb_push(&sv->hb, l, r);
        if (i & 1) {
            int64_t o = (int64_t)np->at + (i >> 1) - HB_DELAY;
            if (o >= 0) {
                float yl, yr;
                hb_out(&sv->hb, &yl, &yr);
                L[o - b0] += yl;
                R[o - b0] += yr;
            }
        }
        sv->i = i + 1;
    }
}

/* Notes whose first output frame is before F start sounding. */
static void instr_start_notes(const instr_par *p, instr_st *st, int64_t F)
{
    while (st->next < p->count && (int64_t)p->n[st->next].at - HB_DELAY < F) {
        const instr_note_par *np = &p->n[st->next];
        instr_voice *sv = calloc(1, sizeof *sv);
        if (!sv) { st->next++; continue; }
        voice_state *v = &sv->v;
        v->hz = (float)note_freq_edo(np->e.pitch, np->e.edo);
        v->vel = np->e.velocity / 127.0f;
        v->pitch = np->e.pitch;
        v->edo = np->e.edo;
        v->held = (float)(np->gate / p->rate);
        v->from_hz = np->from_hz;
        v->index = np->index;
        v->id = np->id;
        v->rate = p->rate;
        memcpy(v->knob, p->ins.knob, sizeof v->knob);
        v->user = p->ins.user;
        v->seed_ = np->seed;                         /* as the stock synth: patch_voice matches it */
        v->rng_ = v->seed_ * 2654435761u + 1;
        v->frame_ = np->at;
        st->voice[st->next] = sv;
        st->active[st->nactive++] = st->next++;
    }
}

/* A note that has rung out: its end counts, its voice goes. */
static void instr_note_done(instr_st *st, const instr_par *p, uint32_t idx)
{
    instr_voice *sv = st->voice[idx];
    int64_t e = (int64_t)p->n[idx].at + sv->i / 2;
    if (e > st->end) st->end = e;
    voice_free(sv);
    st->voice[idx] = NULL;
}

static void instr_check_end(sinst *I, instr_st *st, const instr_par *p)
{
    if (st->next == p->count && st->nactive == 0)
        I->end = st->end > p->len ? st->end : (p->len ? p->len : 1);
}

/* Frames [b0, b0 + IGRID) into st->bl, br: every note in turn (serial voices). */
static void instr_block(sinst *I, instr_st *st, int64_t b0)
{
    const instr_par *p = I->n->par;
    const int64_t F = b0 + IGRID;
    memset(st->bl, 0, sizeof st->bl);
    memset(st->br, 0, sizeof st->br);
    st->b0 = b0;
    if (!st->voice) return;
    instr_start_notes(p, st, F);
    uint32_t keep = 0;
    for (uint32_t k = 0; k < st->nactive; k++) {
        uint32_t idx = st->active[k];
        if (instr_voice_run(st->voice[idx], p, &p->n[idx], b0, F, st->bl, st->br)) st->active[keep++] = idx;
        else instr_note_done(st, p, idx);
    }
    st->nactive = keep;
    instr_check_end(I, st, p);
}

/* Notes that share nothing play at the same time on several cores, each
 * into its own buffer; the buffers are then added in note order, which
 * gives each frame the same sum as playing them one after another. */
typedef struct {
    sinst *I;
    instr_st *st;
    const instr_par *p;
    int64_t pos, F;
    uint32_t n;
    float *buf;             /* per sounding note: n frames left, then n right */
    bool  *alive;
} instr_job;

static void instr_note_job(void *ctx, int k)
{
    instr_job *j = ctx;
    uint32_t idx = j->st->active[k];
    float *L = j->buf + (size_t)k * 2 * j->n, *R = L + j->n;
    memset(L, 0, 2 * j->n * sizeof *L);
    if (j->p->cap && audio_voice_hooks) audio_voice_hooks->enter(j->I, j->p->cap);
    j->alive[k] = instr_voice_run(j->st->voice[idx], j->p, &j->p->n[idx], j->pos, j->F, L, R);
    if (j->p->cap && audio_voice_hooks) audio_voice_hooks->leave(j->I, j->p->cap);
}

/* Frames [c0, c0 + size) of a parallel voice into st->cl, cr. Every note
 * sounding in the chunk renders it on the pool, each into its own buffer,
 * the buffers then added in note order: the same sum, frame by frame, as
 * any other slicing (a note is sample-sequential and doesn't know how it's
 * sliced). Chunks, not the reader's blocks: a 0.7 s chunk has many notes
 * in it to share between cores, and the pool is woken once for it, not
 * once per block. The first chunks are small, so live play starts at once. */
#define PCHUNK_MIN 4096
#define PCHUNK_MAX 32768
static bool instr_chunk(sinst *I, instr_st *st, int64_t c0)
{
    const instr_par *p = I->n->par;
    uint32_t size = PCHUNK_MIN << (st->cgrow < 3 ? st->cgrow : 3);
    if (size > PCHUNK_MAX) size = PCHUNK_MAX;
    st->cgrow++;
    if (!st->cl) {
        st->cl = malloc(2 * (size_t)PCHUNK_MAX * sizeof *st->cl);
        if (!st->cl) { sinst_fail(I, "out of memory"); return false; }
        st->cr = st->cl + PCHUNK_MAX;
    }
    const int64_t F = c0 + size;
    st->c0 = c0;
    st->c1 = F;
    memset(st->cl, 0, size * sizeof *st->cl);
    memset(st->cr, 0, size * sizeof *st->cr);
    if (!st->voice) return true;
    instr_start_notes(p, st, F);
    if (st->nactive) {
        instr_job j = { I, st, p, c0, F, size, NULL, NULL };
        j.buf = malloc((size_t)st->nactive * 2 * size * sizeof *j.buf);
        j.alive = malloc(st->nactive * sizeof *j.alive);
        if (!j.buf || !j.alive) { free(j.buf); free(j.alive); sinst_fail(I, "out of memory"); return false; }
        bool share = audio_voice_hooks && audio_voice_hooks->share_in;
        if (share) audio_voice_hooks->share_in(I, p->cap);
        pool_for((int)st->nactive, instr_note_job, &j);
        if (share) audio_voice_hooks->share_out(I, p->cap);
        uint32_t keep = 0;
        for (uint32_t k = 0; k < st->nactive; k++) {
            const float *bl = j.buf + (size_t)k * 2 * size, *br = bl + size;
            for (uint32_t i = 0; i < size; i++) { st->cl[i] += bl[i]; st->cr[i] += br[i]; }
            uint32_t idx = st->active[k];
            if (j.alive[k]) st->active[keep++] = idx;
            else instr_note_done(st, p, idx);
        }
        st->nactive = keep;
        free(j.buf);
        free(j.alive);
    }
    instr_check_end(I, st, p);
    return true;
}

static void instr_run_parallel(sinst *I, instr_st *st, float *L, float *R, uint32_t n)
{
    for (uint32_t k = 0; k < n;) {
        int64_t f = I->pos + k;
        if (st->c0 < 0 || f >= st->c1) {
            if (!instr_chunk(I, st, st->c0 < 0 ? f : st->c1)) {
                memset(L + k, 0, (n - k) * sizeof *L);
                memset(R + k, 0, (n - k) * sizeof *R);
                return;
            }
            continue;
        }
        uint32_t off = (uint32_t)(f - st->c0), cnt = (uint32_t)(st->c1 - f);
        if (cnt > n - k) cnt = n - k;
        memcpy(L + k, st->cl + off, cnt * sizeof *L);
        memcpy(R + k, st->cr + off, cnt * sizeof *R);
        k += cnt;
    }
}

static void instr_run(sinst *I, void *vst, float *L, float *R, uint32_t n)
{
    instr_st *st = vst;
    const instr_par *p = I->n->par;
    /* Cm7 voices that touch no globals and draw no random numbers: notes in parallel */
    if (p->cap && !(I->n->flags & SNF_SERIAL)) { instr_run_parallel(I, st, L, R, n); return; }
    if (p->cap && audio_voice_hooks) audio_voice_hooks->enter(I, p->cap);
    for (uint32_t k = 0; k < n;) {
        int64_t f = I->pos + k;
        if (st->b0 < 0 || f >= st->b0 + IGRID) instr_block(I, st, f - f % IGRID);
        uint32_t off = (uint32_t)(f - st->b0), cnt = IGRID - off;
        if (cnt > n - k) cnt = n - k;
        memcpy(L + k, st->bl + off, cnt * sizeof *L);
        memcpy(R + k, st->br + off, cnt * sizeof *R);
        k += cnt;
    }
    if (p->cap && audio_voice_hooks) audio_voice_hooks->leave(I, p->cap);
}

static void instr_drop(snode *n)
{
    instr_par *p = n->par;
    if (!p) return;
    if (p->cap && audio_voice_hooks) audio_voice_hooks->release(p->cap);
    free(p->n);
    free(p);
}

static const snode_ops instr_ops = { "instrument", sizeof(instr_st), instr_start, instr_run, instr_stop, instr_drop, 0, NULL };

sound instrument_render(const instrument *ins, const part *notes)
{
    audio_fp_setup();
    dsp_tables_init();
    instr_par *p = calloc(1, sizeof *p);
    if (!p) return (sound){ 0 };
    p->ins = *ins;
    p->len = ticks_to_frames(notes->length);
    p->rate = 2.0f * (float)audio.rate;
    p->g = db_to_gain(ins->gain);
    p->tail = (uint32_t)((ins->tail > 0 ? ins->tail : 10.0f) * p->rate);
    p->quiet_max = (uint32_t)(0.05f * p->rate);         /* 50 ms of silence after release: done */
    p->count = notes->count;
    if (notes->count && (ins->voice || ins->voice_stereo)) {
        note_at *ev = malloc(notes->count * sizeof *ev);
        p->n = calloc(notes->count, sizeof *p->n);
        if (!ev || !p->n) { free(ev); free(p->n); free(p); return (sound){ 0 }; }
        for (uint32_t i = 0; i < notes->count; i++) { ev[i].e = notes->events[i]; ev[i].id = i; }
        qsort(ev, notes->count, sizeof *ev, by_start);
        float prev_hz = 0;
        for (uint32_t i = 0; i < notes->count; i++) {
            instr_note_par *np = &p->n[i];
            np->e = ev[i].e;
            np->index = i;
            np->id = ev[i].id;
            np->at = ticks_to_frames(ev[i].e.start);
            np->gate = 2 * ticks_to_frames(ev[i].e.length);
            if (np->gate < 2) np->gate = 2;
            np->last = np->gate + p->tail;                 /* internal samples */
            np->seed = i + ev[i].e.pitch * 977u + ev[i].e.start;
            np->from_hz = prev_hz;
            prev_hz = (float)note_freq_edo(ev[i].e.pitch, ev[i].e.edo);
        }
        free(ev);
    } else {
        p->count = 0;
    }
    snode *n = snode_new(&instr_ops, p, p->len, 0);
    if (!n) { free(p->n); free(p); return (sound){ 0 }; }
    shash h;
    shash_init(&h, "instrument");
    shash_u64(&h, (uint64_t)(uintptr_t)ins->voice);
    shash_u64(&h, (uint64_t)(uintptr_t)ins->voice_stereo);
    shash_u64(&h, (uint64_t)(uintptr_t)ins->user);
    for (int k = 0; k < VOICE_KNOBS; k++) shash_f32(&h, ins->knob[k]);
    shash_f32(&h, ins->gain);
    shash_f32(&h, ins->tail);
    shash_u64(&h, p->len);
    shash_u64(&h, audio.rate);
    for (uint32_t i = 0; i < p->count; i++) {
        const instr_note_par *np = &p->n[i];
        shash_u64(&h, np->at); shash_u64(&h, np->gate); shash_u64(&h, np->seed); shash_f32(&h, np->from_hz); shash_u64(&h, np->id);
        shash_u64(&h, (uint64_t)np->e.pitch << 16 | (uint64_t)np->e.velocity << 8 | np->e.edo);
    }
    /* a voice running song code keeps what it reads with the recipe */
    if (p->count && audio_voice_hooks && audio_voice_hooks->capture)
        p->cap = audio_voice_hooks->capture(ins, &h, &n->flags);
    shash_done(&h, n);
    sound out = sound_of_node(n, NULL);
    marks_from_part(&out, notes, MARK_NOTE);
    return sound_finish(out);
}

/* ------------------------------------------------------------------ */
/*  Effects written in the song: a voice run on a sound                */
/* ------------------------------------------------------------------ */

/* The voice reads the sound coming in as v->in and returns what goes out,
 * sample by sample, as the sound streams: an amp or a pedal plays live,
 * nothing waits for the whole sound. Its blocks (svf, onepole, line ...)
 * and keep variables hold their state across samples as in a note. A mono
 * voice runs once per side (v->index 0 left, 1 right, v->in both that side).
 * It runs at audio.rate; its tail (instrument.tail, seconds) plays on after
 * the sound ends, gate false. */
typedef struct {
    instrument ins;
    uint32_t extra;          /* tail frames past the input's end */
    float    g;
    void    *cap;            /* what the runtime kept for the voice (Cm7) */
} eff_par;

typedef struct {
    voice_state v[2];        /* stereo: v[0]; mono: one per side */
    int64_t ended_at;        /* the voice said done (frame), or -1 */
} eff_st;

static bool eff_start(sinst *I, void *vst)
{
    eff_st *st = vst;
    const eff_par *p = I->n->par;
    st->ended_at = -1;
    for (int c = 0; c < 2; c++) {
        voice_state *v = &st->v[c];
        v->vel = 1;
        v->gate = true;
        v->index = (uint32_t)c;
        v->rate = (float)audio.rate;
        memcpy(v->knob, p->ins.knob, sizeof v->knob);
        v->user = p->ins.user;
        v->seed_ = 0x5eed0000u + (uint32_t)c;
        v->rng_ = v->seed_ * 2654435761u + 1;
    }
    return true;
}

static void eff_stop(sinst *I, void *vst)
{
    eff_st *st = vst;
    const eff_par *p = I->n->par;
    for (int c = 0; c < 2; c++) {
        voice_state *v = &st->v[c];
        for (uint32_t k = 0; k < v->slot_count_; k++) slot_clear(&v->slot_[k]);
        free(v->slot_);
        v->slot_ = NULL;
    }
    if (p->cap && audio_voice_hooks && audio_voice_hooks->inst_done) audio_voice_hooks->inst_done(I, p->cap);
}

/* one sample of v: false when it blew up or said done */
static inline bool eff_call(const instrument *ins, voice_state *v, double t, bool gate, stereo in, stereo *out)
{
    v->in = in;
    v->t = t;
    v->gate = gate;
    v->slot_at_ = 0;
    cur = v;
    if (ins->voice) { float y = ins->voice(v); out->l = out->r = y; }
    else *out = ins->voice_stereo(v);
    cur = NULL;
    if (!isfinite(out->l) || !isfinite(out->r)) {
        if (!warned_nan) fprintf(stderr, "effect: its output went to inf/NaN (a filter blew up?); it was cut\n");
        warned_nan = true;
        return false;
    }
    return !v->done;
}

static void eff_run(sinst *I, void *vst, float *L, float *R, uint32_t n)
{
    eff_st *st = vst;
    const eff_par *p = I->n->par;
    const instrument *ins = &p->ins;
    sinst_read(I, 0, I->pos, n, L, R);
    int64_t in_end = sinst_kid_end(I, 0);            /* -1: not known yet */
    const voice_hooks *hk = p->cap ? audio_voice_hooks : NULL;
    if (hk) { hk->enter(I, p->cap); if (hk->share_in) hk->share_in(I, p->cap); }
    const double rate = audio.rate;
    for (uint32_t i = 0; i < n; i++) {
        int64_t f = I->pos + i;
        if (st->ended_at >= 0) { L[i] = R[i] = 0; continue; }
        bool gate = in_end < 0 || f < in_end;
        double t = f / rate;
        stereo y;
        bool ok;
        if (ins->voice) {                            /* mono: each side on its own */
            stereo yr;
            ok = eff_call(ins, &st->v[0], t, gate, (stereo){ L[i], L[i] }, &y)
               & eff_call(ins, &st->v[1], t, gate, (stereo){ R[i], R[i] }, &yr);
            y.r = yr.l;
        } else {
            ok = eff_call(ins, &st->v[0], t, gate, (stereo){ L[i], R[i] }, &y);
        }
        if (!ok) {
            st->ended_at = f;
            if (!isfinite(y.l) || !isfinite(y.r)) y.l = y.r = 0;
        }
        L[i] = y.l * p->g;
        R[i] = y.r * p->g;
    }
    if (hk) { if (hk->share_out) hk->share_out(I, p->cap); hk->leave(I, p->cap); }
    if (st->ended_at >= 0) I->end = st->ended_at + 1;
    else if (in_end >= 0) I->end = in_end + p->extra;
}

static void eff_drop(snode *n)
{
    eff_par *p = n->par;
    if (!p) return;
    if (p->cap && audio_voice_hooks) audio_voice_hooks->release(p->cap);
    free(p);
}

static const snode_ops eff_ops = { "effect", sizeof(eff_st), eff_start, eff_run, eff_stop, eff_drop, 0, NULL };

sound effect_render(const instrument *ins, sound s)
{
    audio_fp_setup();
    dsp_tables_init();
    if (!ins->voice && !ins->voice_stereo) return s;
    eff_par *p = calloc(1, sizeof *p);
    if (!p) return s;
    p->ins = *ins;
    p->g = db_to_gain(ins->gain);
    p->extra = (uint32_t)((ins->tail > 0 ? ins->tail : 0) * audio.rate);
    sound_marks *m = s.marks;
    s.marks = NULL;
    uint32_t len = s.length;
    snode *in = sound_node(&s);
    sound_free(&s);
    snode *n = in ? snode_new(&eff_ops, p, len, 1) : NULL;
    if (!n) { free(p); snode_unref(in); sound out = { 0 }; out.marks = m; return out; }
    n->kid[0] = in;
    shash h;
    shash_init(&h, "effect");
    shash_u64(&h, (uint64_t)(uintptr_t)ins->voice);
    shash_u64(&h, (uint64_t)(uintptr_t)ins->voice_stereo);
    shash_u64(&h, (uint64_t)(uintptr_t)ins->user);
    for (int k = 0; k < VOICE_KNOBS; k++) shash_f32(&h, ins->knob[k]);
    shash_f32(&h, ins->gain);
    shash_f32(&h, ins->tail);
    shash_u64(&h, audio.rate);
    if (audio_voice_hooks && audio_voice_hooks->capture)
        p->cap = audio_voice_hooks->capture(ins, &h, &n->flags);
    shash_done(&h, n);
    return sound_finish(sound_of_node(n, m));
}
