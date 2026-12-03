/*
 * synth_dsp.h — the synth's building blocks, shared by the stock synth
 * (synth.c) and the voices songs write themselves (voice.c).
 *
 * Everything here runs at the oversampled rate (2 x audio.rate).
 */
#pragma once

#include "cm7math.h"
#include "audio_internal.h"

#include <stdbool.h>

/* ------------------------------------------------------------------ */
/*  Envelope                                                           */
/* ------------------------------------------------------------------ */

enum { ENV_ATTACK, ENV_DECAY, ENV_RELEASE, ENV_DONE };

typedef struct {
    int   stage;
    float level, ca, cd, cr, sustain;
} env_state;

static inline void env_init(env_state *e, const envelope *p, float rate)
{
    e->stage = ENV_ATTACK;
    e->level = 0;
    /* attack aims at 1.3 and stops at 1.0, like an analog envelope:
     * reaching 1.0 takes ln(1.3/0.3) = 1.466 time constants */
    float a = p->attack < 0.0005f ? 0.0005f : p->attack;
    e->ca = cm7_expf(-1.4663371f / (a * rate));
    e->cd = env_coef(p->decay, rate);
    e->cr = env_coef(p->release, rate);
    e->sustain = clampf(p->sustain, 0, 1);
}

static inline float env_tick(env_state *e)
{
    switch (e->stage) {
    case ENV_ATTACK:
        e->level = 1.3f + (e->level - 1.3f) * e->ca;
        if (e->level >= 1.0f) { e->level = 1.0f; e->stage = ENV_DECAY; }
        break;
    case ENV_DECAY:
        e->level = e->sustain + (e->level - e->sustain) * e->cd;
        break;
    case ENV_RELEASE:
        e->level *= e->cr;
        if (e->level < 1e-5f) { e->level = 0; e->stage = ENV_DONE; }
        break;
    default:
        e->level = 0;
    }
    return e->level;
}

/* ------------------------------------------------------------------ */
/*  Oscillators                                                        */
/* ------------------------------------------------------------------ */

/* PolyBLEP: removes the aliasing of a step discontinuity. */
static inline float blep(double t, double dt)
{
    if (t < dt)       { double x = t / dt;          return (float)(x + x - x * x - 1.0); }
    if (t > 1.0 - dt) { double x = (t - 1.0) / dt;  return (float)(x * x + x + x + 1.0); }
    return 0.0f;
}

/* PolyBLAMP: the same for a corner (slope discontinuity), for triangles. */
static inline float blamp(double t, double dt)
{
    if (t < dt)       { double x = t / dt - 1.0;       return (float)(-x * x * x / 3.0); }
    if (t > 1.0 - dt) { double x = (t - 1.0) / dt + 1.0; return (float)(x * x * x / 3.0); }
    return 0.0f;
}

static inline double frac(double x) { return x - floor(x); }

static inline float osc_wave(int wave, double t, double dt, float pw, rng *r)
{
    switch (wave) {
    case WAVE_SAW:
        return (float)(2.0 * t - 1.0) - blep(t, dt);
    case WAVE_SQUARE:
        return (t < pw ? 1.0f : -1.0f) + blep(t, dt) - blep(frac(t + 1.0 - pw), dt);
    case WAVE_TRIANGLE: {
        float y = (float)(4.0 * fabs(t - 0.5) - 1.0);
        /* corners at the peak (t=0) and trough (t=.5): the slope flips by
         * 8*dt per sample; blep() is scaled for a step of 2, so blamp()
         * is for a slope change of 2 per sample, hence 4*dt */
        return y + 4.0f * (float)dt * (blamp(frac(t + 0.5), dt) - blamp(t, dt));
    }
    case WAVE_SINE:
        return cm7_sinf((float)(2.0 * M_PI * t));
    case WAVE_NOISE:
        return rng_bipolar(r);
    }
    return 0.0f;
}

/* ------------------------------------------------------------------ */
/*  Filters (zero-delay feedback)                                      */
/* ------------------------------------------------------------------ */

typedef struct { float s[4]; } ladder_state;
typedef struct { float ic1, ic2; } svf_state;

/* 4-pole ladder (24 dB/oct). g = tan(pi fc / fs), k = 0..4. */
static inline float ladder_tick(ladder_state *f, float x, float g, float k)
{
    float G = g / (1.0f + g);
    float b = 1.0f - G;
    float S = b * (G * G * G * f->s[0] + G * G * f->s[1] + G * f->s[2] + f->s[3]);
    float u = (x * (1.0f + 0.45f * k) - k * S) / (1.0f + k * G * G * G * G);
    u = cm7_tanhf(u);                                  /* saturating feedback */
    for (int i = 0; i < 4; i++) {
        float v = (u - f->s[i]) * G;
        float y = v + f->s[i];
        f->s[i] = y + v;
        u = y;
    }
    return u;
}

/* State-variable filter (12 dB/oct). Returns the chosen output. */
static inline float svf_tick(svf_state *f, float x, float g, float k, int kind)
{
    float a1 = 1.0f / (1.0f + g * (g + k));
    float a2 = g * a1, a3 = g * a2;
    float v3 = x - f->ic2;
    float v1 = a1 * f->ic1 + a2 * v3;
    float v2 = f->ic2 + a2 * f->ic1 + a3 * v3;
    f->ic1 = 2.0f * v1 - f->ic1;
    f->ic2 = 2.0f * v2 - f->ic2;
    switch (kind) {
    case FILTER_BANDPASS: return v1 * k;           /* unity gain at the peak */
    case FILTER_HIGHPASS: return x - k * v1 - v2;
    default:              return v2;
    }
}

/* ------------------------------------------------------------------ */
/*  2x oversampling: voices run at twice the sample rate and come back */
/*  down through a half-band low-pass, so oscillator and saturation    */
/*  harmonics above the audible band don't fold back into it.          */
/* ------------------------------------------------------------------ */

#define HB_TAPS  63
#define HB_DELAY 15                 /* output frames of latency to compensate */

extern float hb_coef[HB_TAPS];
void hb_init(void);                 /* once; cheap after the first call */

/* Each sample is stored twice so the last HB_TAPS samples are always one
 * contiguous run (no wrap-around in the inner loop). */
typedef struct { float x[2][2 * HB_TAPS]; int pos; } halfband;

static inline void hb_push(halfband *h, float l, float r)
{
    h->x[0][h->pos] = h->x[0][h->pos + HB_TAPS] = l;
    h->x[1][h->pos] = h->x[1][h->pos + HB_TAPS] = r;
    h->pos = (h->pos + 1) % HB_TAPS;
}

static inline void hb_out(const halfband *h, float *l, float *r)
{
    const float *a = h->x[0] + h->pos, *b = h->x[1] + h->pos;    /* oldest first */
    const int c = HB_TAPS / 2;
    float sl = hb_coef[c] * a[c], sr = hb_coef[c] * b[c];
    /* half-band: every other tap is zero, and the rest are symmetric */
    for (int k = 1; k <= c; k += 2) {
        sl += hb_coef[c + k] * (a[c + k] + a[c - k]);
        sr += hb_coef[c + k] * (b[c + k] + b[c - k]);
    }
    *l = sl; *r = sr;
}


/* ------------------------------------------------------------------ */
/*  Unison oscillator bank                                             */
/* ------------------------------------------------------------------ */

#define MAX_UNISON 7

typedef struct {
    double ratio[MAX_UNISON];   /* frequency multiplier of each unison voice */
    double phase[MAX_UNISON];
    float  gl[MAX_UNISON], gr[MAX_UNISON];
    int    n;
} osc_voice;

void osc_voice_init(osc_voice *v, const osc_params *p, rng *r);

/* ------------------------------------------------------------------ */
/*  The stock synth voice (synth_patch), one oversampled sample a call */
/* ------------------------------------------------------------------ */

typedef struct {
    rng      r;
    float    hz, vel, base_gain, pan_l, pan_r;
    osc_voice ov[2];
    double   sub_phase;
    env_state amp, fenv;
    ladder_state lad[2];
    svf_state svf[2];
    float    key_oct, vel_oct;
    float    glide_oct, glide_coef;
    float    drift_static, drift, drift_target;
    double   lfo_phase, lfo_inc;
    uint32_t i;                 /* samples ticked so far */
    bool     released;
} patch_voice_state;

/* Start a note. Oscillator tuning/unison and envelope times are read here;
 * everything else is read from the patch on every tick, so it can move.
 * from_hz: the previous note (for glide), 0 = none. at: the note's start
 * in output frames (the LFO runs in song time). */
void patch_voice_init(patch_voice_state *v, const synth_patch *p, note pitch, uint8_t edo,
                      uint8_t velocity, float from_hz, uint32_t at, uint32_t seed);
/* One sample at 2x audio.rate. gate false = key released. */
void patch_voice_tick(patch_voice_state *v, const synth_patch *p, bool gate, float *l, float *r);
