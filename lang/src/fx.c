/*
 * fx.c — effects. Each takes a sound, consumes it, and returns the result.
 * Effects with tails (reverb, delay) extend `frames` but not `length`.
 *
 * Every effect is a node of the sound graph (stream.h): its state lives in
 * a render, and it processes its input in order, a run of frames at a time.
 * Eager calls (the C API) build the node and render it at once.
 */
#include "cm7math.h"
#include "stream.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* Fractional delay line. */
typedef struct { float *buf; uint32_t size, pos; } delay_line_t;

static bool dl_init(delay_line_t *d, uint32_t size)
{
    d->buf = calloc(size, sizeof(float));
    d->size = size; d->pos = 0;
    return d->buf != NULL;
}
static void dl_free(delay_line_t *d) { free(d->buf); d->buf = NULL; }
static inline void dl_push(delay_line_t *d, float x) { d->buf[d->pos] = x; d->pos = (d->pos + 1) % d->size; }
/* Read `delay` samples back (fractional, linear). */
static inline float dl_read(const delay_line_t *d, float delay)
{
    float rp = (float)d->pos - 1.0f - delay;
    while (rp < 0) rp += d->size;
    uint32_t i = (uint32_t)rp;
    float f = rp - i;
    float a = d->buf[i % d->size], b = d->buf[(i + 1) % d->size];
    return a + f * (b - a);
}

/* ------------------------------------------------------------------ */
/*  The node frame: read the input, process it in place, end = input   */
/*  end + tail                                                         */
/* ------------------------------------------------------------------ */

enum { FX_REVERB, FX_DELAY, FX_CHORUS, FX_DRIVE, FX_EQ, FX_COMPRESS, FX_PUMP, FX_LIMIT, FX_DC, FX_SHIMMER };

typedef struct {
    int      kind;
    uint32_t extra;          /* tail frames past the input's end */
    float    f[8];
    double   d[5];
    uint32_t u[2];
    bool     b;
} fx_par;

static void fx_end(sinst *I)
{
    int64_t e = sinst_kid_end(I, 0);
    if (e >= 0) I->end = e + ((const fx_par *)I->n->par)->extra;
}

static void fx_drop(snode *n) { free(n->par); }

/* Build an effect node over s (consumed); eager mode renders it. */
static sound fx_node(sound s, const snode_ops *ops, fx_par *p)
{
    sound_marks *m = s.marks;
    s.marks = NULL;
    uint32_t len = s.length;
    snode *in = sound_node(&s);
    sound_free(&s);
    snode *n = in ? snode_new(ops, p, len, 1) : NULL;
    if (!n) { free(p); snode_unref(in); sound out = { 0 }; out.marks = m; return out; }
    n->kid[0] = in;
    shash h;
    shash_init(&h, ops->name);
    shash_u64(&h, (uint64_t)p->kind);
    shash_u64(&h, p->extra);
    for (int i = 0; i < 8; i++) shash_f32(&h, p->f[i]);
    for (int i = 0; i < 5; i++) shash_f64(&h, p->d[i]);
    shash_u64(&h, p->u[0]);
    shash_u64(&h, p->u[1]);
    shash_u64(&h, p->b);
    shash_done(&h, n);
    return sound_finish(sound_of_node(n, m));
}

static fx_par *par_new(int kind)
{
    fx_par *p = calloc(1, sizeof *p);
    if (p) p->kind = kind;
    return p;
}

static bool empty(const sound *s) { return !s->frames && !s->node; }

/* ------------------------------------------------------------------ */
/*  Reverb: 8-line feedback delay network                              */
/* ------------------------------------------------------------------ */

static const float rv_base_ms[8] = { 29.7f, 37.1f, 41.1f, 43.7f, 53.0f, 59.9f, 67.1f, 73.3f };
static const float rv_diff_ms[4] = { 4.7f, 3.6f, 12.7f, 9.3f };

typedef struct {
    delay_line_t line[8], diff[4], pre;
    float len[8], fb[8], lp[8];
    float damp, mix, lfo, lfo_inc;
} reverb_st;

static bool reverb_start(sinst *I, void *vst)
{
    reverb_st *st = vst;
    const fx_par *p = I->n->par;
    float size = p->f[0], decay = p->f[1];
    const float rate = (float)audio.rate;
    bool ok = dl_init(&st->pre, (uint32_t)(0.03f * rate) + 2);
    for (int i = 0; i < 8; i++) {
        st->len[i] = rv_base_ms[i] * (0.45f + 1.1f * size) * 0.001f * rate;
        ok &= dl_init(&st->line[i], (uint32_t)st->len[i] + 16);
        st->fb[i] = cm7_powf(10.0f, -3.0f * st->len[i] / (decay * rate));    /* -60 dB after `decay` */
    }
    for (int i = 0; i < 4; i++) ok &= dl_init(&st->diff[i], (uint32_t)(rv_diff_ms[i] * 0.001f * rate * (0.5f + size)) + 2);
    st->damp = clampf(p->f[2], 0, 0.95f);
    st->mix = p->f[3];
    st->lfo = 0;
    st->lfo_inc = 2.0f * (float)M_PI * 0.7f / rate;
    return ok;
}

static void reverb_stop(sinst *I, void *vst)
{
    (void)I;
    reverb_st *st = vst;
    dl_free(&st->pre);
    for (int i = 0; i < 8; i++) dl_free(&st->line[i]);
    for (int i = 0; i < 4; i++) dl_free(&st->diff[i]);
}

/* One sample through the network: in (mono) -> the wet left and right. */
static inline void reverb_tick(reverb_st *st, float in, float *wl, float *wr)
{
    const float damp = st->damp;
    dl_push(&st->pre, in);
    float x = dl_read(&st->pre, st->pre.size - 2.0f);

    /* input diffusion: 4 series all-passes */
    for (int i = 0; i < 4; i++) {
        float d = dl_read(&st->diff[i], st->diff[i].size - 2.0f);
        float v = x + 0.62f * d;
        dl_push(&st->diff[i], v);
        x = d - 0.62f * v;
    }

    /* read lines (two are gently modulated to avoid metallic ringing) */
    float o[8];
    st->lfo += st->lfo_inc;
    if (st->lfo > 2 * (float)M_PI) st->lfo -= 2 * (float)M_PI;
    for (int i = 0; i < 8; i++) {
        float mod = i == 1 ? cm7_sinf(st->lfo) * 6.0f : i == 6 ? cm7_cosf(st->lfo * 0.83f) * 5.0f : 0.0f;
        float y = dl_read(&st->line[i], st->len[i] + mod);
        st->lp[i] = y + damp * (st->lp[i] - y);                     /* damping */
        o[i] = st->lp[i];
    }
    /* Hadamard mix (fast Walsh-Hadamard, normalised) */
    for (int h = 1; h < 8; h <<= 1)
        for (int i = 0; i < 8; i += h << 1)
            for (int j = i; j < i + h; j++) {
                float a = o[j], b = o[j + h];
                o[j] = a + b; o[j + h] = a - b;
            }
    for (int i = 0; i < 8; i++)
        dl_push(&st->line[i], o[i] * 0.35355339f * st->fb[i] + (i & 1 ? -x : x) * 0.5f);

    const float *lp = st->lp;
    *wl = lp[0] + lp[2] + lp[4] + lp[6];
    *wr = lp[1] + lp[3] + lp[5] + lp[7];
}

static void reverb_run(sinst *I, void *vst, float *L, float *R, uint32_t frames)
{
    reverb_st *st = vst;
    sinst_read(I, 0, I->pos, frames, L, R);
    const float mix = st->mix;
    for (uint32_t n = 0; n < frames; n++) {
        float wl, wr;
        reverb_tick(st, (L[n] + R[n]) * 0.5f, &wl, &wr);
        L[n] = L[n] * (1.0f - mix) + wl * 0.5f * mix;
        R[n] = R[n] * (1.0f - mix) + wr * 0.5f * mix;
    }
    fx_end(I);
}

static const snode_ops reverb_ops = { "fx_reverb", sizeof(reverb_st), reverb_start, reverb_run, reverb_stop, fx_drop, 0, NULL };

/* ------------------------------------------------------------------ */
/*  Shimmer: a reverb whose tail climbs in octaves                     */
/* ------------------------------------------------------------------ */

/* The reverb's wet sound goes through an octave-up pitch shifter and back
 * into the reverb, so every trip round adds the octave above: the halo of
 * octaves of an ambient guitar or pad. The shifter reads a delay line
 * twice as fast as it is written, with two read heads half a window apart
 * crossfading (a sin^2 window each, summing to one). */
#define SHIM_WIN 2048
#define SHIM_BUF 4096

typedef struct {
    reverb_st rv;
    float buf[SHIM_BUF];
    uint32_t pos;
    float phase, fb, lp, a;
} shimmer_st;

static bool shimmer_start(sinst *I, void *vst)
{
    shimmer_st *st = vst;
    st->a = cm7_expf(-2.0f * (float)M_PI * 5000.0f / audio.rate);      /* the climbing octaves stay smooth */
    return reverb_start(I, &st->rv);
}

static void shimmer_stop(sinst *I, void *vst) { reverb_stop(I, &((shimmer_st *)vst)->rv); }

static void shimmer_run(sinst *I, void *vst, float *L, float *R, uint32_t frames)
{
    shimmer_st *st = vst;
    const fx_par *p = I->n->par;
    sinst_read(I, 0, I->pos, frames, L, R);
    const float mix = st->rv.mix, amount = p->f[4];
    for (uint32_t n = 0; n < frames; n++) {
        float wl, wr;
        reverb_tick(&st->rv, (L[n] + R[n]) * 0.5f + amount * st->fb, &wl, &wr);
        /* the octave up of the wet sound, for next time round */
        st->buf[st->pos] = (wl + wr) * 0.25f;
        float sh = 0;
        for (int h = 0; h < 2; h++) {
            float q = st->phase + 0.5f * h;
            if (q >= 1.0f) q -= 1.0f;
            float delay = (1.0f - q) * SHIM_WIN + 1.0f;
            float rp = (float)st->pos - delay;
            if (rp < 0) rp += SHIM_BUF;
            uint32_t i0 = (uint32_t)rp;
            float f = rp - (float)i0;
            float a = st->buf[i0 % SHIM_BUF], b = st->buf[(i0 + 1) % SHIM_BUF];
            float w = cm7_sinf((float)M_PI * q);
            sh += (a + f * (b - a)) * w * w;
        }
        st->pos = (st->pos + 1) % SHIM_BUF;
        st->phase += 1.0f / SHIM_WIN;
        if (st->phase >= 1.0f) st->phase -= 1.0f;
        st->lp = sh + st->a * (st->lp - sh);
        st->fb = cm7_tanhf(st->lp);                    /* what climbs back in stays bounded */
        L[n] = L[n] * (1.0f - mix) + wl * 0.5f * mix;
        R[n] = R[n] * (1.0f - mix) + wr * 0.5f * mix;
    }
    fx_end(I);
}

static const snode_ops shimmer_ops = { "fx_shimmer", sizeof(shimmer_st), shimmer_start, shimmer_run, shimmer_stop, fx_drop, 0, NULL };

sound fx_shimmer(sound s, float size, float decay, float shimmer, float mix)
{
    audio_fp_setup();
    if (empty(&s)) return s;
    fx_par *p = par_new(FX_SHIMMER);
    if (!p) return s;
    p->f[0] = clampf(size, 0, 1);
    p->f[1] = clampf(decay, 0.1f, 30.0f);
    p->f[2] = 0.35f;                               /* damping */
    p->f[3] = clampf(mix, 0, 1);
    /* a longer reverb has more gain round the loop: less climbs back in */
    p->f[4] = clampf(shimmer, 0, 0.85f) / (1.0f + 0.5f * p->f[1]);
    /* octaves keep climbing back in: a longer tail than the plain reverb */
    p->extra = (uint32_t)(p->f[1] * (1.1f + 2.0f * p->f[4]) * audio.rate);
    return fx_node(s, &shimmer_ops, p);
}

sound fx_reverb(sound s, float size, float decay, float damping, float mix)
{
    audio_fp_setup();
    if (empty(&s)) return s;
    fx_par *p = par_new(FX_REVERB);
    if (!p) return s;
    p->f[0] = clampf(size, 0, 1);
    p->f[1] = clampf(decay, 0.1f, 30.0f);
    p->f[2] = damping;
    p->f[3] = clampf(mix, 0, 1);
    p->extra = (uint32_t)(p->f[1] * 1.1f * audio.rate);
    return fx_node(s, &reverb_ops, p);
}

/* ------------------------------------------------------------------ */
/*  Delay                                                              */
/* ------------------------------------------------------------------ */

typedef struct { delay_line_t dl, dr; float zl, zr; } delay_st;

static bool delay_start(sinst *I, void *vst)
{
    delay_st *st = vst;
    const fx_par *p = I->n->par;
    return dl_init(&st->dl, p->u[0] + 2) && dl_init(&st->dr, p->u[0] + 2);
}

static void delay_stop(sinst *I, void *vst) { (void)I; delay_st *st = vst; dl_free(&st->dl); dl_free(&st->dr); }

static void delay_run(sinst *I, void *vst, float *L, float *R, uint32_t frames)
{
    delay_st *st = vst;
    const fx_par *p = I->n->par;
    sinst_read(I, 0, I->pos, frames, L, R);
    const float d = (float)p->u[0], feedback = p->f[0], mix = p->f[1], a = p->f[2];
    const bool ping_pong = p->b;
    for (uint32_t n = 0; n < frames; n++) {
        float yl = dl_read(&st->dl, d - 1.0f), yr = dl_read(&st->dr, d - 1.0f);
        st->zl = yl + a * (st->zl - yl);
        st->zr = yr + a * (st->zr - yr);
        float inl = L[n], inr = R[n];
        if (ping_pong) {
            dl_push(&st->dl, (inl + inr) * 0.5f + st->zr * feedback);
            dl_push(&st->dr, st->zl * feedback);
        } else {
            dl_push(&st->dl, inl + st->zl * feedback);
            dl_push(&st->dr, inr + st->zr * feedback);
        }
        L[n] = inl + st->zl * mix;
        R[n] = inr + st->zr * mix;
    }
    fx_end(I);
}

static const snode_ops delay_ops = { "fx_delay", sizeof(delay_st), delay_start, delay_run, delay_stop, fx_drop, 0, NULL };

sound fx_delay(sound s, uint32_t time_ticks, float feedback, float tone, float mix, bool ping_pong)
{
    audio_fp_setup();
    if (empty(&s)) return s;
    feedback = clampf(feedback, 0, 0.95f);
    mix = clampf(mix, 0, 1);
    float t = (float)ticks_to_seconds(time_ticks);
    if (t < 0.001f) return s;
    float repeats = feedback > 0.001f ? cm7_logf(0.001f) / cm7_logf(feedback) : 1.0f;
    fx_par *p = par_new(FX_DELAY);
    if (!p) return s;
    p->extra = (uint32_t)(fminf(t * (repeats + 1), 20.0f) * audio.rate);
    p->u[0] = (uint32_t)(t * audio.rate);
    float fc = 800.0f + 14000.0f * clampf(tone, 0, 1);
    p->f[0] = feedback;
    p->f[1] = mix;
    p->f[2] = cm7_expf(-2.0f * (float)M_PI * fc / audio.rate);
    p->b = ping_pong;
    return fx_node(s, &delay_ops, p);
}

/* ------------------------------------------------------------------ */
/*  Chorus                                                             */
/* ------------------------------------------------------------------ */

typedef struct { delay_line_t dl, dr; float ph; } chorus_st;

static bool chorus_start(sinst *I, void *vst)
{
    chorus_st *st = vst;
    const fx_par *p = I->n->par;
    uint32_t size = (uint32_t)(p->f[0] + p->f[1]) + 4;
    return dl_init(&st->dl, size) && dl_init(&st->dr, size);
}

static void chorus_stop(sinst *I, void *vst) { (void)I; chorus_st *st = vst; dl_free(&st->dl); dl_free(&st->dr); }

static void chorus_run(sinst *I, void *vst, float *L, float *R, uint32_t frames)
{
    chorus_st *st = vst;
    const fx_par *p = I->n->par;
    sinst_read(I, 0, I->pos, frames, L, R);
    const float base = p->f[0], depth = p->f[1], inc = p->f[2], mix = p->f[3];
    for (uint32_t n = 0; n < frames; n++) {
        dl_push(&st->dl, L[n]);
        dl_push(&st->dr, R[n]);
        float wl = 0, wr = 0;
        for (int v = 0; v < 2; v++) {   /* two voices per side, quadrature across sides */
            float o = v * (float)M_PI;
            wl += dl_read(&st->dl, base + depth * 0.5f * (1 + cm7_sinf(st->ph + o)));
            wr += dl_read(&st->dr, base + depth * 0.5f * (1 + cm7_sinf(st->ph + o + (float)M_PI / 2)));
        }
        st->ph += inc;
        if (st->ph > 2 * (float)M_PI) st->ph -= 2 * (float)M_PI;
        L[n] = L[n] * (1 - mix * 0.5f) + wl * 0.5f * mix;
        R[n] = R[n] * (1 - mix * 0.5f) + wr * 0.5f * mix;
    }
    fx_end(I);
}

static const snode_ops chorus_ops = { "fx_chorus", sizeof(chorus_st), chorus_start, chorus_run, chorus_stop, fx_drop, 0, NULL };

sound fx_chorus(sound s, float rate_hz, float depth_ms, float mix)
{
    if (empty(&s)) return s;
    const float rate = (float)audio.rate;
    fx_par *p = par_new(FX_CHORUS);
    if (!p) return s;
    p->f[0] = 0.012f * rate;
    p->f[1] = clampf(depth_ms, 0, 10) * 0.001f * rate;
    p->f[2] = 2.0f * (float)M_PI * rate_hz / rate;
    p->f[3] = clampf(mix, 0, 1);
    return fx_node(s, &chorus_ops, p);
}

/* ------------------------------------------------------------------ */
/*  Drive: tanh with first-order antiderivative anti-aliasing (ADAA)  */
/* ------------------------------------------------------------------ */

static inline double log_cosh(double x)
{
    double a = fabs(x);
    return a > 20 ? a - 0.69314718055994531 : cm7_log(cm7_cosh(x));
}

typedef struct { double x1[2], F1[2]; float z[2]; } drive_st;

static void drive_run(sinst *I, void *vst, float *L, float *R, uint32_t frames)
{
    drive_st *st = vst;
    const fx_par *p = I->n->par;
    sinst_read(I, 0, I->pos, frames, L, R);
    const float g = p->f[0], comp = p->f[1], a = p->f[2], mix = p->f[3];
    float *ch[2] = { L, R };
    for (int c = 0; c < 2; c++) {
        double x1 = st->x1[c], F1 = st->F1[c];
        float z = st->z[c];
        for (uint32_t n = 0; n < frames; n++) {
            double x = ch[c][n] * g;
            double F = log_cosh(x);
            double y = fabs(x - x1) > 1e-5 ? (F - F1) / (x - x1) : cm7_tanh(0.5 * (x + x1));
            x1 = x; F1 = F;
            z = (float)y + a * (z - (float)y);
            ch[c][n] = ch[c][n] * (1 - mix) + z * comp * mix;
        }
        st->x1[c] = x1; st->F1[c] = F1; st->z[c] = z;
    }
    fx_end(I);
}

static const snode_ops drive_ops = { "fx_drive", sizeof(drive_st), NULL, drive_run, NULL, fx_drop, 0, NULL };

sound fx_drive(sound s, float drive_db, float tone, float mix)
{
    if (empty(&s)) return s;
    fx_par *p = par_new(FX_DRIVE);
    if (!p) return s;
    float g = db_to_gain(drive_db);
    p->f[0] = g;
    p->f[1] = 1.0f / sqrtf(g);
    float fc = 1500.0f + 16000.0f * clampf(tone, 0, 1);
    p->f[2] = cm7_expf(-2.0f * (float)M_PI * fc / audio.rate);
    p->f[3] = clampf(mix, 0, 1);
    return fx_node(s, &drive_ops, p);
}

/* ------------------------------------------------------------------ */
/*  EQ: RBJ biquads                                                    */
/* ------------------------------------------------------------------ */

typedef struct { double z1[2], z2[2]; } eq_st;

static void eq_run(sinst *I, void *vst, float *L, float *R, uint32_t frames)
{
    eq_st *st = vst;
    const fx_par *p = I->n->par;
    sinst_read(I, 0, I->pos, frames, L, R);
    const double b0 = p->d[0], b1 = p->d[1], b2 = p->d[2], a1 = p->d[3], a2 = p->d[4];
    float *ch[2] = { L, R };
    for (int c = 0; c < 2; c++) {
        double z1 = st->z1[c], z2 = st->z2[c];      /* transposed direct form II */
        for (uint32_t n = 0; n < frames; n++) {
            double x = ch[c][n];
            double y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = b2 * x - a2 * y;
            ch[c][n] = (float)y;
        }
        st->z1[c] = z1; st->z2[c] = z2;
    }
    fx_end(I);
}

static const snode_ops eq_ops = { "fx_eq", sizeof(eq_st), NULL, eq_run, NULL, fx_drop, 0, NULL };

sound fx_eq(sound s, eq_kind kind, float freq, float gain_db, float q)
{
    if (empty(&s)) return s;
    double w = 2 * M_PI * clampf(freq, 10, audio.rate * 0.49f) / audio.rate;
    double cw = cm7_cos(w), sw = cm7_sin(w);
    if (q <= 0) q = 0.707f;
    double alpha = sw / (2 * q), A = cm7_pow(10, gain_db / 40.0);
    double b0, b1, b2, a0, a1, a2;
    switch (kind) {
    case EQ_HIGHPASS: b0 = (1 + cw) / 2; b1 = -(1 + cw); b2 = b0; a0 = 1 + alpha; a1 = -2 * cw; a2 = 1 - alpha; break;
    case EQ_BANDPASS: b0 = alpha; b1 = 0; b2 = -alpha; a0 = 1 + alpha; a1 = -2 * cw; a2 = 1 - alpha; break;
    case EQ_NOTCH:    b0 = 1; b1 = -2 * cw; b2 = 1; a0 = 1 + alpha; a1 = -2 * cw; a2 = 1 - alpha; break;
    case EQ_PEAK:
        b0 = 1 + alpha * A; b1 = -2 * cw; b2 = 1 - alpha * A;
        a0 = 1 + alpha / A; a1 = -2 * cw; a2 = 1 - alpha / A; break;
    case EQ_LOWSHELF: {
        double sa = 2 * sqrt(A) * alpha;
        b0 = A * ((A + 1) - (A - 1) * cw + sa); b1 = 2 * A * ((A - 1) - (A + 1) * cw);
        b2 = A * ((A + 1) - (A - 1) * cw - sa); a0 = (A + 1) + (A - 1) * cw + sa;
        a1 = -2 * ((A - 1) + (A + 1) * cw); a2 = (A + 1) + (A - 1) * cw - sa; break;
    }
    case EQ_HIGHSHELF: {
        double sa = 2 * sqrt(A) * alpha;
        b0 = A * ((A + 1) + (A - 1) * cw + sa); b1 = -2 * A * ((A - 1) + (A + 1) * cw);
        b2 = A * ((A + 1) + (A - 1) * cw - sa); a0 = (A + 1) - (A - 1) * cw + sa;
        a1 = 2 * ((A - 1) - (A + 1) * cw); a2 = (A + 1) - (A - 1) * cw - sa; break;
    }
    case EQ_LOWPASS:
    default:          b0 = (1 - cw) / 2; b1 = 1 - cw; b2 = b0; a0 = 1 + alpha; a1 = -2 * cw; a2 = 1 - alpha; break;
    }
    fx_par *p = par_new(FX_EQ);
    if (!p) return s;
    p->d[0] = b0 / a0; p->d[1] = b1 / a0; p->d[2] = b2 / a0; p->d[3] = a1 / a0; p->d[4] = a2 / a0;
    return fx_node(s, &eq_ops, p);
}

/* ------------------------------------------------------------------ */
/*  Dynamics                                                           */
/* ------------------------------------------------------------------ */

typedef struct { float gr; } comp_st;

static void compress_run(sinst *I, void *vst, float *L, float *R, uint32_t frames)
{
    comp_st *st = vst;
    const fx_par *p = I->n->par;
    sinst_read(I, 0, I->pos, frames, L, R);
    const float threshold_db = p->f[0], ratio = p->f[1], ca = p->f[2], cr = p->f[3], makeup = p->f[4], knee = 6.0f;
    float gr = st->gr;                              /* gain reduction in dB (>= 0) */
    for (uint32_t n = 0; n < frames; n++) {
        float peak = fmaxf(fabsf(L[n]), fabsf(R[n]));
        float lvl = 20.0f * cm7_log10f(peak + 1e-9f);
        float over = lvl - threshold_db, want;
        if (over <= -knee / 2)     want = 0;
        else if (over >= knee / 2) want = over * (1 - 1 / ratio);
        else { float x = over + knee / 2; want = (1 - 1 / ratio) * x * x / (2 * knee); }
        gr = want > gr ? want + (gr - want) * ca : want + (gr - want) * cr;
        float g = db_to_gain(-gr) * makeup;
        L[n] *= g; R[n] *= g;
    }
    st->gr = gr;
    fx_end(I);
}

static const snode_ops compress_ops = { "fx_compress", sizeof(comp_st), NULL, compress_run, NULL, fx_drop, 0, NULL };

sound fx_compress(sound s, float threshold_db, float ratio, float attack_ms,
                  float release_ms, float makeup_db)
{
    if (empty(&s)) return s;
    if (ratio < 1) ratio = 1;
    fx_par *p = par_new(FX_COMPRESS);
    if (!p) return s;
    p->f[0] = threshold_db;
    p->f[1] = ratio;
    p->f[2] = env_coef(fmaxf(attack_ms, 0.05f) * 0.001f, (float)audio.rate);
    p->f[3] = env_coef(fmaxf(release_ms, 1.0f) * 0.001f, (float)audio.rate);
    p->f[4] = db_to_gain(makeup_db);
    return fx_node(s, &compress_ops, p);
}

static void pump_run(sinst *I, void *vst, float *L, float *R, uint32_t frames)
{
    (void)vst;
    const fx_par *p = I->n->par;
    sinst_read(I, 0, I->pos, frames, L, R);
    const uint32_t period = p->u[0];
    const float depth = p->f[0], rel = p->f[1], dip = p->f[2];
    for (uint32_t i = 0; i < frames; i++) {
        uint64_t n = (uint64_t)I->pos + i;
        float t = (float)(uint32_t)(n % period);
        float g = t < dip ? 1.0f - depth * (t / dip)
                          : 1.0f - depth * cm7_expf(-4.0f * (t - dip) / rel);
        L[i] *= g; R[i] *= g;
    }
    fx_end(I);
}

static const snode_ops pump_ops = { "fx_pump", 0, NULL, pump_run, NULL, fx_drop, 0, NULL };

sound fx_pump(sound s, uint32_t every_ticks, float depth, float release)
{
    if (empty(&s) || !every_ticks) return s;
    fx_par *p = par_new(FX_PUMP);
    if (!p) return s;
    p->u[0] = ticks_to_frames(every_ticks);
    if (!p->u[0]) { free(p); return s; }               /* (eager: n % 0) */
    p->f[0] = clampf(depth, 0, 1);
    p->f[1] = fmaxf(release, 0.01f) * audio.rate;
    p->f[2] = 0.004f * audio.rate;                      /* 4 ms fade down */
    return fx_node(s, &pump_ops, p);
}

/* ------------------------------------------------------------------ */
/*  Limiter                                                            */
/* ------------------------------------------------------------------ */

/* Inter-sample ("true") peak between x[i] and x[i+1]: the waveform a DAC or
 * mp3 decoder reconstructs can overshoot the samples. Checked at 1/4, 1/2,
 * 3/4 with an 8-tap windowed sinc, like a 4x oversampled meter. */
static float tp_coef[3][8];
static float tp_bound;          /* largest sum of |taps| (>= 1) */

void fx_tables_init(void)
{
    for (int ph = 0; ph < 3; ph++) {
        double fr = (ph + 1) / 4.0, sum = 0;
        for (int k = 0; k < 8; k++) {
            double x = (k - 3) - fr;                    /* taps at i-3 .. i+4 */
            double sinc = cm7_sin(M_PI * x) / (M_PI * x);
            double w = 0.5 + 0.5 * cm7_cos(M_PI * x / 4.5);  /* Hann over the span */
            tp_coef[ph][k] = (float)(sinc * w);
            sum += tp_coef[ph][k];
        }
        for (int k = 0; k < 8; k++) tp_coef[ph][k] = (float)(tp_coef[ph][k] / sum);
    }
    /* An interpolated peak can't exceed (largest nearby sample) x (sum of
     * |taps|): blocks that stay under the ceiling by that bound need no
     * gain change, and skip the 4x interpolation (same result, faster). */
    float bound = 1.0f;
    for (int ph = 0; ph < 3; ph++) {
        float b = 0;
        for (int k = 0; k < 8; k++) b += fabsf(tp_coef[ph][k]);
        if (b > bound) bound = b;
    }
    tp_bound = bound;
}

/*
 * The limiter needs to see a little ahead: the gain at frame i is the
 * smallest gain needed anywhere in [i, i + la] (5 ms), smoothed. It reads
 * its input in order and keeps a short history in rings, and gives the
 * same numbers the whole-buffer version would (that one clamps its windows
 * at the end of the sound; reading silence there instead changes nothing:
 * silence needs no gain change and can't raise a peak). The 64-frame peak
 * check stays on a grid from frame 0.
 */
#define LIM_GRID 64
#define LIM_READ 1024

typedef struct {
    float   *xl, *xr;      /* input ring (by frame & mask) */
    float   *need;         /* raw need ring */
    float   *need2;        /* need, also limited by the left neighbour (a peak between them) */
    float   *gs;           /* smoothed gain ring */
    int64_t *dq;           /* window-minimum deque of frames (ring of size mask+1) */
    uint32_t mask;
    uint32_t la;
    float    ceil_g, cr;
    int64_t  in_pos;       /* input read: frames [0, in_pos) */
    int64_t  need_pos;     /* raw need known for [0, need_pos) (grid multiples) */
    int64_t  pushed;       /* need2 entered into the deque: [0, pushed) */
    uint64_t dqh, dqt;     /* deque head / tail counters */
    float    g;
    double   acc;
    float    tl[LIM_READ], tr[LIM_READ];
} lim_st;

static inline float ring(const float *x, uint32_t mask, int64_t f) { return f < 0 ? 0.0f : x[f & mask]; }

static float tp_at(const float *x, uint32_t mask, int64_t i)
{
    float p = fabsf(ring(x, mask, i));
    for (int ph = 0; ph < 3; ph++) {
        float acc = 0;
        for (int k = 0; k < 8; k++) {
            int64_t j = i + k - 3;
            if (j >= 0) acc += tp_coef[ph][k] * x[j & mask];
        }
        if (fabsf(acc) > p) p = fabsf(acc);
    }
    return p;
}

static bool lim_start(sinst *I, void *vst)
{
    lim_st *st = vst;
    const fx_par *p = I->n->par;
    st->ceil_g = p->f[0];
    st->la = p->u[0];
    st->cr = env_coef(0.08f, (float)audio.rate);
    st->g = 1.0f;
    uint32_t need = 2 * (st->la + 2 * LIM_GRID + 16) + LIM_READ, size = 1024;
    while (size < need) size *= 2;
    st->mask = size - 1;
    st->xl = calloc(size, sizeof(float));
    st->xr = calloc(size, sizeof(float));
    st->need = calloc(size, sizeof(float));
    st->need2 = calloc(size, sizeof(float));
    st->gs = calloc(size, sizeof(float));
    st->dq = calloc(size, sizeof(int64_t));
    return st->xl && st->xr && st->need && st->need2 && st->gs && st->dq;
}

static void lim_stop(sinst *I, void *vst)
{
    (void)I;
    lim_st *st = vst;
    free(st->xl); free(st->xr); free(st->need); free(st->need2); free(st->gs); free(st->dq);
}

/* Read input until frames [0, upto) are in the rings. */
static void lim_read(sinst *I, lim_st *st, int64_t upto)
{
    while (st->in_pos < upto) {
        uint32_t n = (uint32_t)(upto - st->in_pos);
        if (n > LIM_READ) n = LIM_READ;
        sinst_read(I, 0, st->in_pos, n, st->tl, st->tr);
        for (uint32_t i = 0; i < n; i++) {
            st->xl[(st->in_pos + i) & st->mask] = st->tl[i];
            st->xr[(st->in_pos + i) & st->mask] = st->tr[i];
        }
        st->in_pos += n;
    }
}

/* The raw need of the next grid block (reads up to 4 frames past it). */
static void lim_block(sinst *I, lim_st *st)
{
    int64_t b0 = st->need_pos, b1 = b0 + LIM_GRID;
    lim_read(I, st, b1 + 4);
    int64_t w0 = b0 >= 3 ? b0 - 3 : 0, w1 = b1 + 4;
    float m = 0;
    for (int64_t j = w0; j < w1; j++) {
        float a = fabsf(st->xl[j & st->mask]), c = fabsf(st->xr[j & st->mask]);
        if (a > m) m = a;
        if (c > m) m = c;
    }
    if (m * tp_bound <= st->ceil_g) {
        for (int64_t i = b0; i < b1; i++) st->need[i & st->mask] = 1.0f;
    } else {
        for (int64_t i = b0; i < b1; i++) {
            float p = fmaxf(tp_at(st->xl, st->mask, i), tp_at(st->xr, st->mask, i));
            st->need[i & st->mask] = p > st->ceil_g ? st->ceil_g / p : 1.0f;
        }
    }
    st->need_pos = b1;
}

static void lim_run(sinst *I, void *vst, float *L, float *R, uint32_t frames)
{
    lim_st *st = vst;
    const uint32_t mask = st->mask, la = st->la;
    for (uint32_t k = 0; k < frames; k++) {
        int64_t i = I->pos + k;
        /* the window [i, i + la] of need2 in the deque */
        while (st->pushed <= i + la) {
            int64_t j = st->pushed;
            while (st->need_pos <= j) lim_block(I, st);
            st->pushed++;
            /* past the input's end there is nothing to limit (and once a
             * frame past it has been read, the end is known) */
            int64_t e = sinst_kid_end(I, 0);
            if (e >= 0 && j >= e) continue;
            float nj = st->need[j & mask];
            if (j > 0) { float left = st->need[(j - 1) & mask]; if (left < nj) nj = left; }   /* a peak between j-1 and j */
            st->need2[j & mask] = nj;
            while (st->dqt > st->dqh && st->need2[st->dq[(st->dqt - 1) & mask] & mask] >= nj) st->dqt--;
            st->dq[st->dqt++ & mask] = j;
        }
        while (st->dqt > st->dqh && st->dq[st->dqh & mask] < i) st->dqh++;
        float gmin = st->dqt > st->dqh ? st->need2[st->dq[st->dqh & mask] & mask] : 1.0f;

        /* release smoothing (gain recovers slowly, falls instantly) */
        float g = st->g;
        g = gmin < g ? gmin : gmin + (g - gmin) * st->cr;
        st->g = g;
        st->gs[i & mask] = g;
        /* box-average over the look-ahead */
        st->acc += g;
        if (i >= la) st->acc -= st->gs[(i - la) & mask];
        float gain = (float)(st->acc / (i + 1 < la ? i + 1 : la));
        float gg = fminf(gain, 1.0f);
        float xl = st->xl[i & mask] * gg, xr = st->xr[i & mask] * gg;
        /* safety: true ceiling even with rounding */
        L[k] = clampf(xl, -st->ceil_g, st->ceil_g);
        R[k] = clampf(xr, -st->ceil_g, st->ceil_g);
    }
    fx_end(I);
}

static const snode_ops limit_ops = { "fx_limit", sizeof(lim_st), lim_start, lim_run, lim_stop, fx_drop, 1024, NULL };

sound fx_limit(sound s, float ceiling_db)
{
    dsp_tables_init();
    if (empty(&s)) return s;
    fx_par *p = par_new(FX_LIMIT);
    if (!p) return s;
    p->f[0] = db_to_gain(ceiling_db);
    uint32_t la = audio.rate / 200;                 /* 5 ms look-ahead */
    p->u[0] = la < 1 ? 1 : la;
    return fx_node(s, &limit_ops, p);
}

/* The limiter over a node (a stream's master): takes `in`. */
snode *snode_limit(snode *in, float ceiling_db)
{
    dsp_tables_init();
    fx_par *p = in ? par_new(FX_LIMIT) : NULL;
    if (!p) { snode_unref(in); return NULL; }
    p->f[0] = db_to_gain(ceiling_db);
    uint32_t la = audio.rate / 200;
    p->u[0] = la < 1 ? 1 : la;
    bool lazy = audio_lazy_on();
    audio_lazy(true);                            /* a recipe, whatever this thread's mode */
    sound out = fx_node(sound_of_node(in, NULL), &limit_ops, p);
    audio_lazy(lazy);
    snode *n = out.node;
    out.node = NULL;
    sound_free(&out);
    return n;
}

/* ------------------------------------------------------------------ */
/*  Convolution: a sound through an impulse response                   */
/* ------------------------------------------------------------------ */

/*
 * The mid of the input, (L + R) / 2, is convolved with the IR's left and
 * right channels (two mics on one source: a guitar body, a room, a
 * cabinet): out = dry * in + wet * (mid ⊗ ir). Uniformly partitioned
 * overlap-save in blocks of CV_B: the IR's left and right go into one
 * complex FFT (h_l + i h_r), and since the input is real, one forward and
 * one inverse FFT per block give both outputs (real part left, imaginary
 * right). The node reads a block ahead, so the output isn't delayed. Its
 * own FFT, twiddles from Cm7's maths and a fixed order of operations: the
 * same samples on any machine.
 */
#define CV_B 256
#define CV_N (2 * CV_B)

typedef struct {
    int      parts;
    float   *hre, *him;      /* parts x CV_N: the IR's spectrum, partition by partition */
    float    wet, dry;
    uint32_t irlen;
} conv_par;

static float cv_cos[CV_N / 2], cv_sin[CV_N / 2];
static uint16_t cv_rev[CV_N];
static pthread_once_t cv_once = PTHREAD_ONCE_INIT;

static void cv_tables(void)
{
    for (int k = 0; k < CV_N / 2; k++) {
        cv_cos[k] = (float)cm7_cos(2.0 * M_PI * k / CV_N);
        cv_sin[k] = (float)cm7_sin(2.0 * M_PI * k / CV_N);
    }
    int bits = 0;
    while ((1 << bits) < CV_N) bits++;
    for (int i = 0; i < CV_N; i++) {
        int r = 0;
        for (int b = 0; b < bits; b++) if (i & (1 << b)) r |= 1 << (bits - 1 - b);
        cv_rev[i] = (uint16_t)r;
    }
}

/* in place, radix 2; inverse: conjugate twiddles (the 1/N is the caller's) */
static void cv_fft(float *re, float *im, bool inverse)
{
    for (int i = 0; i < CV_N; i++) {
        int j = cv_rev[i];
        if (j > i) { float t = re[i]; re[i] = re[j]; re[j] = t; t = im[i]; im[i] = im[j]; im[j] = t; }
    }
    for (int len = 2; len <= CV_N; len <<= 1) {
        int half = len >> 1, step = CV_N / len;
        for (int i = 0; i < CV_N; i += len)
            for (int k = 0; k < half; k++) {
                float wr = cv_cos[k * step], wi = inverse ? cv_sin[k * step] : -cv_sin[k * step];
                int a = i + k, b = a + half;
                float xr = re[b] * wr - im[b] * wi, xi = re[b] * wi + im[b] * wr;
                re[b] = re[a] - xr; im[b] = im[a] - xi;
                re[a] += xr;        im[a] += xi;
            }
    }
}

typedef struct {
    float   *xre, *xim;      /* the input's spectra, the last `parts` blocks (a ring) */
    int      head;
    float    prev[CV_B];     /* the block before (overlap-save) */
    float    dl[CV_B], dr[CV_B], wl[CV_B], wr[CV_B];
    int64_t  block;          /* the block in dl..wr, or -1 */
} conv_st;

static bool conv_start(sinst *I, void *vst)
{
    conv_st *st = vst;
    const conv_par *p = I->n->par;
    st->xre = calloc((size_t)p->parts * CV_N, sizeof(float));
    st->xim = calloc((size_t)p->parts * CV_N, sizeof(float));
    st->block = -1;
    return st->xre && st->xim;
}

static void conv_stop(sinst *I, void *vst)
{
    (void)I;
    conv_st *st = vst;
    free(st->xre); free(st->xim);
    st->xre = st->xim = NULL;
}

static void conv_block(sinst *I, conv_st *st, const conv_par *p, int64_t b)
{
    sinst_read(I, 0, b * CV_B, CV_B, st->dl, st->dr);
    float re[CV_N], im[CV_N];
    for (int i = 0; i < CV_B; i++) { re[i] = st->prev[i]; re[CV_B + i] = 0.5f * (st->dl[i] + st->dr[i]); }
    memcpy(st->prev, re + CV_B, sizeof st->prev);
    memset(im, 0, sizeof im);
    cv_fft(re, im, false);
    st->head = (st->head + p->parts - 1) % p->parts;
    memcpy(st->xre + (size_t)st->head * CV_N, re, sizeof re);
    memcpy(st->xim + (size_t)st->head * CV_N, im, sizeof im);
    memset(re, 0, sizeof re);
    memset(im, 0, sizeof im);
    for (int q = 0; q < p->parts; q++) {
        size_t at = (size_t)((st->head + q) % p->parts) * CV_N;
        const float *xr = st->xre + at, *xi = st->xim + at;
        const float *hr = p->hre + (size_t)q * CV_N, *hi = p->him + (size_t)q * CV_N;
        for (int k = 0; k < CV_N; k++) {
            re[k] += xr[k] * hr[k] - xi[k] * hi[k];
            im[k] += xr[k] * hi[k] + xi[k] * hr[k];
        }
    }
    cv_fft(re, im, true);
    const float scale = 1.0f / CV_N;
    for (int i = 0; i < CV_B; i++) { st->wl[i] = re[CV_B + i] * scale; st->wr[i] = im[CV_B + i] * scale; }
    st->block = b;
}

static void conv_run(sinst *I, void *vst, float *L, float *R, uint32_t frames)
{
    conv_st *st = vst;
    const conv_par *p = I->n->par;
    for (uint32_t n = 0; n < frames; n++) {
        int64_t t = I->pos + n, b = t / CV_B;
        while (st->block < b) conv_block(I, st, p, st->block + 1);
        int i = (int)(t - b * CV_B);
        L[n] = p->dry * st->dl[i] + p->wet * st->wl[i];
        R[n] = p->dry * st->dr[i] + p->wet * st->wr[i];
    }
    int64_t e = sinst_kid_end(I, 0);
    if (e >= 0) I->end = e + p->irlen;
}

static void conv_par_free(conv_par *p)
{
    if (p) { free(p->hre); free(p->him); }
    free(p);
}
static void conv_drop(snode *n) { conv_par_free(n->par); }

static const snode_ops conv_ops = { "fx_convolve", sizeof(conv_st), conv_start, conv_run, conv_stop, conv_drop, CV_B, NULL };

sound fx_convolve(sound s, sound ir, float wet, float dry)
{
    audio_fp_setup();
    pthread_once(&cv_once, cv_tables);
    if (empty(&s) || !sound_materialize(&ir) || !ir.frames) { sound_free(&ir); return s; }
    conv_par *p = calloc(1, sizeof *p);
    if (!p) { sound_free(&ir); return s; }
    p->irlen = ir.frames;
    p->parts = (int)((ir.frames + CV_B - 1) / CV_B);
    p->wet = wet;
    p->dry = dry;
    p->hre = calloc((size_t)p->parts * CV_N, sizeof(float));
    p->him = calloc((size_t)p->parts * CV_N, sizeof(float));
    if (!p->hre || !p->him) { conv_par_free(p); sound_free(&ir); return s; }
    for (int q = 0; q < p->parts; q++) {
        float *re = p->hre + (size_t)q * CV_N, *im = p->him + (size_t)q * CV_N;
        for (int i = 0; i < CV_B; i++) {
            uint32_t k = (uint32_t)q * CV_B + (uint32_t)i;
            re[i] = k < ir.frames ? ir.l[k] : 0;
            im[i] = k < ir.frames ? ir.r[k] : 0;
        }
        cv_fft(re, im, false);
    }
    shash h;
    shash_init(&h, conv_ops.name);
    shash_f32(&h, wet);
    shash_f32(&h, dry);
    shash_u64(&h, ir.frames);
    shash_bytes(&h, ir.l, ir.frames * sizeof(float));
    shash_bytes(&h, ir.r, ir.frames * sizeof(float));
    sound_free(&ir);

    sound_marks *m = s.marks;
    s.marks = NULL;
    uint32_t len = s.length;
    snode *in = sound_node(&s);
    sound_free(&s);
    snode *n = in ? snode_new(&conv_ops, p, len, 1) : NULL;
    if (!n) { conv_par_free(p); snode_unref(in); sound out = { 0 }; out.marks = m; return out; }
    n->kid[0] = in;
    shash_done(&h, n);
    return sound_finish(sound_of_node(n, m));
}

/* ------------------------------------------------------------------ */
/*  Modes: an impulse response made of decaying sines                  */
/* ------------------------------------------------------------------ */

/* Every mode struck at once at time 0: mode k rings at hz[k] with quality
 * q[k] (it decays by e every q / (pi hz) seconds), and gl[k], gr[k] are
 * its peak gains (its height in the frequency response) at each side. The
 * direct parts are a click at time 0. The last fifth fades out. Bodies,
 * rooms' low ends, bells, plates: for fx_convolve. */
sound modal_ir(const modal_bank *b, float seconds)
{
    audio_fp_setup();
    if (!b || !(seconds > 0)) return (sound){ 0 };
    uint32_t n = (uint32_t)(seconds * audio.rate);
    sound s = sound_new(n ? n : 1);
    if (!s.l) return s;
    const double rate = audio.rate;
    int count = b->n < 0 ? 0 : b->n > MODAL_MAX ? MODAL_MAX : b->n;
    for (int k = 0; k < count; k++) {
        double hz = b->hz[k], q = b->q[k] > 0.5f ? b->q[k] : 0.5;
        if (!(hz > 0) || hz >= 0.45 * rate) continue;
        double sigma = M_PI * hz / (q * rate), w = 2 * M_PI * hz / rate, r = cm7_exp(-sigma);
        double cr = r * cm7_cos(w), ci = r * cm7_sin(w), zr = 1, zi = 0;
        double al = b->gl[k] * 2 * sigma, ar = b->gr[k] * 2 * sigma;
        for (uint32_t i = 1; i < s.frames; i++) {
            double t = zr * cr - zi * ci;
            zi = zr * ci + zi * cr;
            zr = t;
            s.l[i] += (float)(al * zi);
            s.r[i] += (float)(ar * zi);
        }
    }
    s.l[0] += b->direct_l;
    s.r[0] += b->direct_r;
    uint32_t from = s.frames - s.frames / 5;
    for (uint32_t i = from; i < s.frames; i++) {
        float g = (float)(0.5 + 0.5 * cm7_cos(M_PI * (double)(i - from) / (double)(s.frames - from)));
        s.l[i] *= g;
        s.r[i] *= g;
    }
    return s;
}
