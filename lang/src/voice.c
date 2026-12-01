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
#include "synth_dsp.h"
#include "voice.h"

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

static voice cur;                /* the voice being played, NULL outside one */
static bool warned_outside, warned_order, warned_max, warned_nan;

static void slot_clear(struct voice_slot *s)
{
    if (s->kind == SLOT_COMB) free(s->u.comb.buf);
    if (s->kind == SLOT_LINE && s->heap) free(((struct voice_line *)s->heap)->buf);
    free(s->heap);
    memset(s, 0, sizeof *s);
}

/* The next slot, for a block of `kind`. *fresh: it is new (initialise it). */
static struct voice_slot *take(int kind, bool *fresh)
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
        s->u.glide.oct = cur->from_hz > 0 && cur->hz > 0 ? log2f(cur->from_hz / cur->hz) : 0.0f;
        s->u.glide.coef = seconds > 0 ? env_coef(seconds, cur->rate) : 0.0f;
    }
    s->u.glide.oct *= s->u.glide.coef;
    return cur->hz * exp2f(s->u.glide.oct);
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
    return tanf((float)M_PI * fc / cur->rate);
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
    return tanhf(x * d) / sqrtf(d);
}

stereo voice_drive_s(stereo x, float amount) { return (stereo){ voice_drive_f(x.l, amount), voice_drive_f(x.r, amount) }; }

float voice_fold_f(float x, float amount)
{
    /* sine folder: gentle at 0, folds over and over as amount goes to 1 */
    return sinf(x * (1.0f + 6.0f * clampf(amount, 0, 1)) * (float)M_PI * 0.5f);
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
    static float spare[1024];        /* outside a voice / out of memory: harmless scratch */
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
    if (!coef_hit(s, hz, cur->rate, &p)) p = coef_keep(s, expf(-2.0f * (float)M_PI * clampf(hz, 1.0f, cur->rate * 0.49f) / cur->rate));
    s->u.op.y = x + p * (s->u.op.y - x);
    return s->u.op.y;
}

stereo pan(float x, float where)
{
    float ang = (clampf(where, -1, 1) + 1.0f) * (float)M_PI / 4.0f;
    return (stereo){ x * cosf(ang) * (float)M_SQRT2, x * sinf(ang) * (float)M_SQRT2 };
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
/*  The engine                                                         */
/* ------------------------------------------------------------------ */

static int by_start(const void *a, const void *b)
{
    const note_event *x = a, *y = b;
    return (x->start > y->start) - (x->start < y->start);
}

sound instrument_render(const instrument *ins, const part *notes)
{
    audio_fp_setup();
    hb_init();
    uint32_t len = ticks_to_frames(notes->length);
    sound out = sound_new(len ? len : 1);
    out.length = len;
    if (!notes->count || (!ins->voice && !ins->voice_stereo)) return out;

    note_event *ev = malloc(notes->count * sizeof *ev);
    if (!ev) return out;
    memcpy(ev, notes->events, notes->count * sizeof *ev);
    qsort(ev, notes->count, sizeof *ev, by_start);

    const float rate = 2.0f * (float)audio.rate;
    const float g = db_to_gain(ins->gain);
    const uint32_t tail = (uint32_t)((ins->tail > 0 ? ins->tail : 10.0f) * rate);
    const uint32_t quiet_max = (uint32_t)(0.05f * rate);    /* 50 ms of silence after release: done */
    warned_outside = warned_order = warned_max = warned_nan = false;

    voice_state v = { 0 };
    float prev_hz = 0;
    uint32_t end = 0;
    for (uint32_t n = 0; n < notes->count; n++) {
        const note_event *e = &ev[n];
        uint32_t at = ticks_to_frames(e->start);
        uint32_t gate = 2 * ticks_to_frames(e->length);
        if (gate < 2) gate = 2;
        uint32_t last = gate + tail;                       /* internal samples */
        uint32_t need = at + last / 2 + HB_TAPS + 2;
        if (need > out.frames && !sound_resize(&out, need)) break;

        for (uint32_t k = 0; k < v.slot_count_; k++) slot_clear(&v.slot_[k]);
        v.slot_count_ = v.slot_at_ = 0;
        v.hz = (float)note_freq_edo(e->pitch, e->edo);
        v.vel = e->velocity / 127.0f;
        v.pitch = e->pitch;
        v.edo = e->edo;
        v.held = (float)(gate / rate);
        v.from_hz = prev_hz;
        v.index = n;
        v.rate = rate;
        memcpy(v.knob, ins->knob, sizeof v.knob);
        v.user = ins->user;
        v.done = false;
        v.seed_ = n + e->pitch * 977u + e->start;          /* as the stock synth: patch_voice matches it */
        v.rng_ = v.seed_ * 2654435761u + 1;
        v.frame_ = at;

        halfband hb = { 0 };
        uint32_t i, quiet = 0, flushing = 0;
        for (i = 0; ; i++) {
            float l = 0, r = 0;
            if (!flushing) {
                v.gate = i < gate;
                v.t = i / (double)rate;
                v.slot_at_ = 0;
                cur = &v;
                if (ins->voice) l = r = ins->voice(&v);
                else { stereo s = ins->voice_stereo(&v); l = s.l; r = s.r; }
                cur = NULL;
                if (!isfinite(l) || !isfinite(r)) {
                    if (!warned_nan) fprintf(stderr, "voice: a note went to inf/NaN (a filter blew up?); it was cut\n");
                    warned_nan = true;
                    l = r = 0;
                    v.done = true;
                }
                l *= g; r *= g;
                if (!v.gate) quiet = fabsf(l) < 1e-5f && fabsf(r) < 1e-5f ? quiet + 1 : 0;
                if (v.done || quiet > quiet_max || i + 1 >= last) flushing = 1;
            } else if (++flushing > HB_TAPS + 2) {
                break;
            }
            hb_push(&hb, l, r);
            if (i & 1) {
                long o = (long)at + (long)(i >> 1) - HB_DELAY;
                if (o >= 0 && (uint32_t)o < out.frames) {
                    float yl, yr;
                    hb_out(&hb, &yl, &yr);
                    out.l[o] += yl;
                    out.r[o] += yr;
                }
            }
        }
        if (at + i / 2 > end) end = at + i / 2;
        prev_hz = v.hz;
    }
    for (uint32_t k = 0; k < v.slot_count_; k++) slot_clear(&v.slot_[k]);
    free(v.slot_);
    free(ev);

    out.frames = end > out.length ? end : (out.length ? out.length : 1);
    marks_from_part(&out, notes, MARK_NOTE);
    return out;
}
