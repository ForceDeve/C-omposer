/*
 * synth.c — the subtractive/FM synth and the drum synth.
 *
 * Quality notes:
 *   - oscillators are band-limited (PolyBLEP / PolyBLAMP), so high notes
 *     don't alias into inharmonic fizz
 *   - filters are zero-delay-feedback (topology-preserving transform), so
 *     they stay stable and in tune under fast modulation; the ladder has
 *     tanh saturation in its feedback loop and self-oscillates at
 *     resonance 1 without blowing up
 *   - envelopes are exponential with an analog-style attack overshoot
 *   - unison voices start at random phases and slowly drift
 */
#include "cm7math.h"
#include "synth_dsp.h"
#include "stream.h"

#include <stdlib.h>
#include <string.h>

float hb_coef[HB_TAPS];
static int   hb_ready;

void hb_init(void)
{
    if (hb_ready) return;
    const double beta = 8.0;
    double sum = 0;
    for (int n = 0; n < HB_TAPS; n++) {
        int m = n - HB_TAPS / 2;
        double x = m / 2.0;
        double sinc = m == 0 ? 1.0 : cm7_sin(M_PI * x) / (M_PI * x);
        double r = (double)m / (HB_TAPS / 2);
        double i0a = 1, t = 1, i0b = 1, u = 1, a = beta * sqrt(1 - r * r);
        for (int k = 1; k < 25; k++) {
            t *= (a / (2 * k)) * (a / (2 * k)); i0a += t;
            u *= (beta / (2 * k)) * (beta / (2 * k)); i0b += u;
        }
        hb_coef[n] = (float)(0.5 * sinc * i0a / i0b);
        sum += hb_coef[n];
    }
    for (int n = 0; n < HB_TAPS; n++) hb_coef[n] = (float)(hb_coef[n] / sum);
    hb_ready = 1;
}

/* ------------------------------------------------------------------ */
/*  One synth voice                                                    */
/* ------------------------------------------------------------------ */

void osc_voice_init(osc_voice *v, const osc_params *p, rng *r)
{
    v->n = p->unison < 1 ? 1 : p->unison > MAX_UNISON ? MAX_UNISON : p->unison;
    float norm = 1.0f / sqrtf((float)v->n);
    for (int i = 0; i < v->n; i++) {
        float pos = v->n > 1 ? (float)i / (v->n - 1) * 2.0f - 1.0f : 0.0f;   /* -1..1 */
        float cents = p->semitones * 100.0f + p->cents + pos * p->unison_detune * 0.5f;
        v->ratio[i] = cm7_pow(2.0, cents / 1200.0);
        v->phase[i] = v->n > 1 ? rng_float(r) : 0.0;
        float pan = pos * clampf(p->unison_width, 0, 1);
        float ang = (pan + 1.0f) * (float)M_PI / 4.0f;               /* equal power */
        v->gl[i] = cm7_cosf(ang) * norm * (float)M_SQRT2;
        v->gr[i] = cm7_sinf(ang) * norm * (float)M_SQRT2;
    }
}

static float note_hz(note n, uint8_t edo) { return (float)note_freq_edo(n, edo); }

void patch_voice_init(patch_voice_state *v, const synth_patch *p, note pitch, uint8_t edo,
                      uint8_t velocity, float from_hz, uint32_t at, uint32_t seed)
{
    hb_init();
    const float rate = 2.0f * (float)audio.rate;   /* internal, oversampled */
    memset(v, 0, sizeof *v);
    v->r = (rng){ seed * 2654435761u + 1 };

    v->hz = note_hz(pitch, edo);
    v->vel = velocity / 127.0f;
    float amp_vel = 1.0f - p->velocity_to_amp + p->velocity_to_amp * v->vel * v->vel;
    v->base_gain = db_to_gain(p->gain) * amp_vel * 0.5f;
    float pan = clampf(p->pan, -1, 1);
    v->pan_l = cm7_cosf((pan + 1) * (float)M_PI / 4) * (float)M_SQRT2;
    v->pan_r = cm7_sinf((pan + 1) * (float)M_PI / 4) * (float)M_SQRT2;

    for (int o = 0; o < 2; o++) osc_voice_init(&v->ov[o], &p->osc[o], &v->r);

    env_init(&v->amp, &p->amp_env, rate);
    env_init(&v->fenv, &p->filter_env, rate);

    v->key_oct = p->key_track * cm7_log2f(v->hz / 261.6256f);
    v->vel_oct = p->velocity_to_filter * v->vel;

    /* glide: start at the previous note's pitch and slide in */
    v->glide_oct = (p->glide > 0 && from_hz > 0) ? cm7_log2f(from_hz / v->hz) : 0.0f;
    v->glide_coef = p->glide > 0 ? env_coef(p->glide, rate) : 0.0f;

    /* analog drift: a static offset plus a slow wander */
    v->drift_static = rng_bipolar(&v->r) * p->drift * 0.5f;

    v->lfo_phase = frac((double)at / audio.rate * p->lfo_rate);
    v->lfo_inc = p->lfo_rate / rate;
}

void patch_voice_tick(patch_voice_state *v, const synth_patch *p, bool gate, float *out_l, float *out_r)
{
    const float rate = 2.0f * (float)audio.rate;
    rng *r = &v->r;
    if (!gate && !v->released) { v->amp.stage = ENV_RELEASE; v->fenv.stage = ENV_RELEASE; v->released = true; }
    float a = env_tick(&v->amp);
    float fe = env_tick(&v->fenv);

    float lfo = cm7_sinf((float)(2.0 * M_PI * v->lfo_phase));
    v->lfo_phase = frac(v->lfo_phase + v->lfo_inc);

    if ((v->i & 4095) == 0) v->drift_target = rng_bipolar(r);
    v->i++;
    v->drift += (v->drift_target - v->drift) * 0.0002f;
    v->glide_oct *= v->glide_coef;

    float cents = v->drift_static + v->drift * p->drift + lfo * p->lfo_pitch;
    double f = v->hz * cm7_exp2((double)v->glide_oct + cents / 1200.0);

    float pw = clampf(p->osc[0].pulse_width + lfo * p->lfo_pulse_width, 0.05f, 0.95f);
    float pw2 = clampf(p->osc[1].pulse_width + lfo * p->lfo_pulse_width, 0.05f, 0.95f);

    /* osc 2 first: it can modulate osc 1 */
    osc_voice *ov = v->ov;
    float l = 0, rr = 0, mod = 0;
    for (int u = 0; u < ov[1].n; u++) {
        double dt = f * ov[1].ratio[u] / rate;
        float s = osc_wave(p->osc[1].wave, ov[1].phase[u], dt, pw2, r);
        if (u == 0) mod = s;
        l += s * ov[1].gl[u] * p->osc[1].level;
        rr += s * ov[1].gr[u] * p->osc[1].level;
        ov[1].phase[u] = frac(ov[1].phase[u] + dt);
    }
    float fm = p->fm * (1.0f - p->fm_env + p->fm_env * fe);
    for (int u = 0; u < ov[0].n; u++) {
        double dt = f * ov[0].ratio[u] / rate;
        double t = fm != 0 ? frac(ov[0].phase[u] + fm * mod / (2.0 * M_PI)) : ov[0].phase[u];
        float s = osc_wave(p->osc[0].wave, t, dt, pw, r);
        l += s * ov[0].gl[u] * p->osc[0].level;
        rr += s * ov[0].gr[u] * p->osc[0].level;
        ov[0].phase[u] = frac(ov[0].phase[u] + dt);
    }
    if (p->sub > 0) {
        float s = cm7_sinf((float)(2.0 * M_PI * v->sub_phase)) * p->sub;
        v->sub_phase = frac(v->sub_phase + f * ov[0].ratio[0] * 0.5 / rate);
        l += s; rr += s;
    }
    if (p->noise > 0) {
        float s = rng_bipolar(r) * p->noise;
        l += s; rr += s;
    }

    float drive = 1.0f + 4.0f * clampf(p->drive, 0, 1);
    if (p->filter != FILTER_OFF) {
        float oct = v->key_oct + v->vel_oct + fe * p->filter_env_amount + lfo * p->lfo_filter;
        float fc = clampf(p->cutoff * cm7_exp2f(oct), 16.0f, rate * 0.47f);
        float g = cm7_tanf((float)M_PI * fc / rate);
        if (p->filter == FILTER_LADDER) {
            float k_ladder = 4.0f * clampf(p->resonance, 0, 1);
            l = ladder_tick(&v->lad[0], l * drive * 0.5f, g, k_ladder) * 2.0f / sqrtf(drive);
            rr = ladder_tick(&v->lad[1], rr * drive * 0.5f, g, k_ladder) * 2.0f / sqrtf(drive);
        } else {
            float k_svf = 2.0f - 1.98f * clampf(p->resonance, 0, 1);
            if (p->drive > 0) { l = cm7_tanhf(l * drive) / drive * 1.5f; rr = cm7_tanhf(rr * drive) / drive * 1.5f; }
            l = svf_tick(&v->svf[0], l, g, k_svf, p->filter);
            rr = svf_tick(&v->svf[1], rr, g, k_svf, p->filter);
        }
    } else if (p->drive > 0) {
        l = cm7_tanhf(l * drive) / sqrtf(drive);
        rr = cm7_tanhf(rr * drive) / sqrtf(drive);
    }

    float g = a * v->base_gain;
    *out_l = l * g * v->pan_l;
    *out_r = rr * g * v->pan_r;
}

static int by_start(const void *a, const void *b)
{
    const note_event *x = a, *y = b;
    return (x->start > y->start) - (x->start < y->start);
}

/*
 * The synth as a node of the sound graph. Each note is its own voice from
 * its start to when it has rung out; a run of frames ticks every sounding
 * note in note order, so each frame gets the same sum, in the same order,
 * as rendering note after note into one buffer.
 */
typedef struct {
    note_event e;
    uint32_t at, gate, max_frames, seed;
    float    from_hz;
} synth_note_par;

typedef struct {
    synth_patch p;
    uint32_t    count, len, frames_alloc;
    synth_note_par *n;          /* by start */
} synth_par;

typedef struct {
    patch_voice_state v;
    halfband hb;
    uint32_t i, flush;          /* internal samples ticked; samples since the envelope ended */
} synth_voice;

typedef struct {
    synth_voice **voice;        /* by note; set while it sounds */
    uint32_t *active, nactive;  /* sounding notes, in note order */
    uint32_t next;              /* first note not started */
    int64_t  end;               /* furthest frame written: at + frames of each note */
} synth_st;

static bool synth_start(sinst *I, void *vst)
{
    synth_st *st = vst;
    const synth_par *p = I->n->par;
    if (!p->count) { I->end = p->frames_alloc; return true; }
    st->voice = calloc(p->count, sizeof *st->voice);
    st->active = calloc(p->count, sizeof *st->active);
    return st->voice && st->active;
}

static void synth_stop(sinst *I, void *vst)
{
    synth_st *st = vst;
    const synth_par *p = I->n->par;
    for (uint32_t i = 0; st->voice && i < p->count; i++) free(st->voice[i]);
    free(st->voice);
    free(st->active);
}

/* Tick a note until its next output frame would be >= F (or it ends).
 * Returns false when it has ended. */
static bool synth_voice_run(synth_voice *sv, const synth_patch *patch, const synth_note_par *np,
                            int64_t pos, int64_t F, float *L, float *R)
{
    const uint32_t limit = 2 * np->max_frames;
    for (;;) {
        uint32_t i = sv->i;
        if (i >= limit) return false;
        if (!(i & 1) && (int64_t)np->at + (i >> 1) - HB_DELAY >= F) return true;
        float l, r;
        patch_voice_tick(&sv->v, patch, i < np->gate, &l, &r);
        if (sv->v.amp.stage == ENV_DONE && ++sv->flush > HB_TAPS + 2) return false;
        hb_push(&sv->hb, l, r);
        if (i & 1) {                                /* every 2nd: one output frame */
            int64_t o = (int64_t)np->at + (i >> 1) - HB_DELAY;
            if (o >= 0) {
                float yl, yr;
                hb_out(&sv->hb, &yl, &yr);
                L[o - pos] += yl;
                R[o - pos] += yr;
            }
        }
        sv->i = i + 1;
    }
}

typedef struct {
    synth_st *st;
    const synth_par *p;
    int64_t pos, F;
    uint32_t n;
    float *buf;             /* per sounding note: n frames left, then n right */
    bool  *alive;
} synth_job;

static void synth_note_job(void *ctx, int k)
{
    synth_job *j = ctx;
    uint32_t idx = j->st->active[k];
    float *L = j->buf + (size_t)k * 2 * j->n, *R = L + j->n;
    memset(L, 0, 2 * j->n * sizeof *L);
    j->alive[k] = synth_voice_run(j->st->voice[idx], &j->p->p, &j->p->n[idx], j->pos, j->F, L, R);
}

static void synth_run(sinst *I, void *vst, float *L, float *R, uint32_t n)
{
    synth_st *st = vst;
    const synth_par *p = I->n->par;
    const int64_t pos = I->pos, F = pos + n;
    memset(L, 0, n * sizeof *L);
    memset(R, 0, n * sizeof *R);
    if (!p->count) return;
    /* notes whose first output frame is in this run start sounding */
    while (st->next < p->count && (int64_t)p->n[st->next].at - HB_DELAY < F) {
        const synth_note_par *np = &p->n[st->next];
        synth_voice *sv = calloc(1, sizeof *sv);
        if (!sv) { st->next++; continue; }
        patch_voice_init(&sv->v, &p->p, np->e.pitch, np->e.edo, np->e.velocity, np->from_hz, np->at, np->seed);
        st->voice[st->next] = sv;
        st->active[st->nactive++] = st->next++;
    }
    /* every sounding note on its own core, into its own buffer; then added
     * in note order (the same sum per frame as one after another) */
    synth_job j = { st, p, pos, F, n, NULL, NULL };
    if (st->nactive > 1) {
        j.buf = malloc((size_t)st->nactive * 2 * n * sizeof *j.buf);
        j.alive = malloc(st->nactive * sizeof *j.alive);
        if (!j.buf || !j.alive) { free(j.buf); free(j.alive); j.buf = NULL; j.alive = NULL; }
    }
    if (j.buf) pool_for((int)st->nactive, synth_note_job, &j);
    uint32_t keep = 0;
    for (uint32_t k = 0; k < st->nactive; k++) {
        uint32_t idx = st->active[k];
        synth_voice *sv = st->voice[idx];
        bool alive;
        if (j.buf) {
            const float *bl = j.buf + (size_t)k * 2 * n, *br = bl + n;
            for (uint32_t i = 0; i < n; i++) { L[i] += bl[i]; R[i] += br[i]; }
            alive = j.alive[k];
        } else {
            alive = synth_voice_run(sv, &p->p, &p->n[idx], pos, F, L, R);
        }
        if (alive) { st->active[keep++] = idx; continue; }
        int64_t e = (int64_t)p->n[idx].at + sv->i / 2;
        if (e > st->end) st->end = e;
        free(sv);
        st->voice[idx] = NULL;
    }
    st->nactive = keep;
    free(j.buf);
    free(j.alive);
    if (st->next == p->count && st->nactive == 0)
        I->end = st->end > p->len ? st->end : p->frames_alloc;
}

static void synth_drop(snode *n) { synth_par *p = n->par; if (p) { free(p->n); free(p); } }
static const snode_ops synth_ops = { "synth", sizeof(synth_st), synth_start, synth_run, synth_stop, synth_drop, 0, NULL };

static void hash_env(shash *h, const envelope *e)
{
    shash_f32(h, e->attack); shash_f32(h, e->decay); shash_f32(h, e->sustain); shash_f32(h, e->release);
}

static void hash_patch(shash *h, const synth_patch *p)
{
    for (int o = 0; o < 2; o++) {
        const osc_params *q = &p->osc[o];
        shash_u64(h, q->wave); shash_f32(h, q->level); shash_f32(h, q->semitones); shash_f32(h, q->cents);
        shash_f32(h, q->pulse_width); shash_u64(h, q->unison); shash_f32(h, q->unison_detune); shash_f32(h, q->unison_width);
    }
    shash_f32(h, p->sub); shash_f32(h, p->noise); shash_f32(h, p->fm); shash_f32(h, p->fm_env);
    shash_u64(h, p->filter); shash_f32(h, p->cutoff); shash_f32(h, p->resonance); shash_f32(h, p->drive);
    shash_f32(h, p->key_track); shash_f32(h, p->filter_env_amount); shash_f32(h, p->velocity_to_filter);
    hash_env(h, &p->amp_env); hash_env(h, &p->filter_env);
    shash_f32(h, p->lfo_rate); shash_f32(h, p->lfo_pitch); shash_f32(h, p->lfo_filter); shash_f32(h, p->lfo_pulse_width);
    shash_f32(h, p->glide); shash_f32(h, p->drift); shash_f32(h, p->velocity_to_amp); shash_f32(h, p->gain); shash_f32(h, p->pan);
}

sound synth_render(const synth_patch *patch, const part *notes)
{
    audio_fp_setup();
    dsp_tables_init();
    synth_par *p = calloc(1, sizeof *p);
    if (!p) return (sound){ 0 };
    p->p = *patch;
    p->len = ticks_to_frames(notes->length);
    p->frames_alloc = p->len ? p->len : 1;
    p->count = notes->count;
    if (notes->count) {
        note_event *ev = malloc(notes->count * sizeof *ev);
        p->n = calloc(notes->count, sizeof *p->n);
        if (!ev || !p->n) { free(ev); free(p->n); free(p); return (sound){ 0 }; }
        memcpy(ev, notes->events, notes->count * sizeof *ev);
        qsort(ev, notes->count, sizeof *ev, by_start);
        float prev_hz = 0;
        for (uint32_t i = 0; i < notes->count; i++) {
            synth_note_par *np = &p->n[i];
            np->e = ev[i];
            np->at = ticks_to_frames(ev[i].start);
            np->seed = i + ev[i].pitch * 977u + ev[i].start;
            np->from_hz = prev_hz;
            np->gate = 2 * ticks_to_frames(ev[i].length);              /* internal samples */
            if (np->gate < 2) np->gate = 2;
            np->max_frames = np->gate / 2 + (uint32_t)(patch->amp_env.release * 1.5f * audio.rate) + 64;
            if (np->at + np->max_frames > p->frames_alloc) p->frames_alloc = np->at + np->max_frames;
            prev_hz = note_hz(ev[i].pitch, ev[i].edo);
        }
        free(ev);
    }
    snode *n = snode_new(&synth_ops, p, p->len, 0);
    if (!n) { synth_drop(&(snode){ .par = p }); return (sound){ 0 }; }
    shash h;
    shash_init(&h, "synth");
    hash_patch(&h, &p->p);
    shash_u64(&h, p->len);
    shash_u64(&h, p->frames_alloc);
    shash_u64(&h, audio.rate);
    for (uint32_t i = 0; i < p->count; i++) {
        const synth_note_par *np = &p->n[i];
        shash_u64(&h, np->at); shash_u64(&h, np->gate); shash_u64(&h, np->max_frames); shash_u64(&h, np->seed);
        shash_f32(&h, np->from_hz);
        shash_u64(&h, (uint64_t)np->e.pitch << 16 | (uint64_t)np->e.velocity << 8 | np->e.edo);
    }
    shash_done(&h, n);
    sound out = sound_of_node(n, NULL);
    marks_from_part(&out, notes, MARK_NOTE);
    return sound_finish(out);
}

/* ------------------------------------------------------------------ */
/*  Presets                                                            */
/* ------------------------------------------------------------------ */

/* OSC() sets defaults that the extra arguments may override. */
#pragma GCC diagnostic ignored "-Woverride-init"
#define OSC(w, lvl, ...) { .wave = (w), .level = (lvl), .pulse_width = 0.5f, .unison = 1, __VA_ARGS__ }

synth_patch synth_preset(patch_preset preset)
{
    synth_patch p = {
        .osc = { OSC(WAVE_SAW, 1.0f), OSC(WAVE_SAW, 0.0f) },
        .filter = FILTER_LADDER, .cutoff = 2000, .resonance = 0.2f,
        .amp_env = { 0.005f, 0.3f, 0.8f, 0.3f },
        .filter_env = { 0.005f, 0.3f, 0.5f, 0.3f },
        .velocity_to_amp = 0.5f, .drift = 2.0f, .gain = -10,
    };
    switch (preset) {
    case PATCH_SUPERSAW:
        p.osc[0] = (osc_params)OSC(WAVE_SAW, 1.0f, .unison = 7, .unison_detune = 38, .unison_width = 1.0f);
        p.osc[1] = (osc_params)OSC(WAVE_SAW, 0.35f, .semitones = -12, .unison = 5, .unison_detune = 22, .unison_width = 0.7f);
        p.filter = FILTER_LOWPASS; p.cutoff = 5200; p.resonance = 0.12f; p.key_track = 0.3f;
        p.filter_env_amount = 0.8f; p.filter_env = (envelope){ 0.002f, 0.35f, 0.3f, 0.4f };
        p.amp_env = (envelope){ 0.006f, 0.4f, 0.85f, 0.35f };
        p.drift = 3; p.gain = -13;
        break;
    case PATCH_WARM_PAD:
        p.osc[0] = (osc_params)OSC(WAVE_SAW, 0.9f, .unison = 5, .unison_detune = 18, .unison_width = 0.8f);
        p.osc[1] = (osc_params)OSC(WAVE_SQUARE, 0.5f, .semitones = -12, .pulse_width = 0.4f, .unison = 3, .unison_detune = 12, .unison_width = 0.6f);
        p.filter = FILTER_LADDER; p.cutoff = 900; p.resonance = 0.25f; p.key_track = 0.4f;
        p.filter_env_amount = 1.3f; p.filter_env = (envelope){ 1.2f, 2.0f, 0.4f, 2.0f };
        p.amp_env = (envelope){ 0.9f, 1.0f, 0.85f, 2.2f };
        p.lfo_rate = 0.3f; p.lfo_filter = 0.3f; p.lfo_pulse_width = 0.15f;
        p.drift = 4; p.velocity_to_amp = 0.2f; p.gain = -14;
        break;
    case PATCH_ACID_BASS:
        p.osc[0] = (osc_params)OSC(WAVE_SAW, 1.0f);
        p.filter = FILTER_LADDER; p.cutoff = 280; p.resonance = 0.82f; p.drive = 0.55f;
        p.filter_env_amount = 3.4f; p.filter_env = (envelope){ 0.001f, 0.22f, 0.0f, 0.1f };
        p.velocity_to_filter = 1.6f;
        p.amp_env = (envelope){ 0.001f, 0.3f, 0.9f, 0.06f };
        p.glide = 0.06f; p.drift = 1; p.gain = -9;
        break;
    case PATCH_SUB_BASS:
        p.osc[0] = (osc_params)OSC(WAVE_SINE, 1.0f);
        p.osc[1] = (osc_params)OSC(WAVE_TRIANGLE, 0.2f, .semitones = 12);
        p.filter = FILTER_LADDER; p.cutoff = 700; p.resonance = 0.0f; p.drive = 0.2f;
        p.amp_env = (envelope){ 0.004f, 0.2f, 1.0f, 0.12f };
        p.drift = 0.5f; p.velocity_to_amp = 0.3f; p.gain = -5;
        break;
    case PATCH_REESE:
        p.osc[0] = (osc_params)OSC(WAVE_SAW, 0.8f, .unison = 3, .unison_detune = 24, .unison_width = 0.5f);
        p.osc[1] = (osc_params)OSC(WAVE_SAW, 0.8f, .cents = -9, .unison = 3, .unison_detune = 31, .unison_width = 0.5f);
        p.sub = 0.45f;
        p.filter = FILTER_LADDER; p.cutoff = 650; p.resonance = 0.35f; p.drive = 0.6f;
        p.lfo_rate = 0.25f; p.lfo_filter = 0.6f;
        p.amp_env = (envelope){ 0.005f, 0.2f, 1.0f, 0.15f };
        p.velocity_to_amp = 0.2f; p.gain = -13;
        break;
    case PATCH_PLUCK:
        p.osc[0] = (osc_params)OSC(WAVE_SAW, 1.0f, .unison = 3, .unison_detune = 12, .unison_width = 0.6f);
        p.osc[1] = (osc_params)OSC(WAVE_SQUARE, 0.3f, .semitones = 12, .pulse_width = 0.3f);
        p.filter = FILTER_LADDER; p.cutoff = 380; p.resonance = 0.35f; p.key_track = 0.5f;
        p.filter_env_amount = 4.5f; p.filter_env = (envelope){ 0.001f, 0.18f, 0.0f, 0.15f };
        p.velocity_to_filter = 1.0f;
        p.amp_env = (envelope){ 0.001f, 0.5f, 0.0f, 0.3f };
        p.gain = -10;
        break;
    case PATCH_LEAD:
        p.osc[0] = (osc_params)OSC(WAVE_SAW, 0.9f, .unison = 3, .unison_detune = 10, .unison_width = 0.4f);
        p.osc[1] = (osc_params)OSC(WAVE_SQUARE, 0.6f, .cents = 6, .pulse_width = 0.45f);
        p.filter = FILTER_LADDER; p.cutoff = 2000; p.resonance = 0.3f; p.key_track = 0.5f;
        p.filter_env_amount = 1.5f; p.filter_env = (envelope){ 0.01f, 0.4f, 0.3f, 0.3f };
        p.amp_env = (envelope){ 0.004f, 0.2f, 0.85f, 0.25f };
        p.lfo_rate = 5.5f; p.lfo_pitch = 12;
        p.glide = 0.08f; p.gain = -12;
        break;
    case PATCH_FM_KEYS:
        p.osc[0] = (osc_params)OSC(WAVE_SINE, 1.0f);
        p.osc[1] = (osc_params)OSC(WAVE_SINE, 0.0f);         /* modulator only */
        p.fm = 2.4f; p.fm_env = 0.85f;
        p.filter = FILTER_OFF;
        p.filter_env = (envelope){ 0.001f, 1.1f, 0.12f, 0.5f };
        p.amp_env = (envelope){ 0.002f, 2.8f, 0.2f, 0.5f };
        p.velocity_to_amp = 0.7f; p.drift = 1; p.gain = -8;
        break;
    case PATCH_BRASS:
        p.osc[0] = (osc_params)OSC(WAVE_SAW, 0.9f, .unison = 3, .unison_detune = 8, .unison_width = 0.5f);
        p.osc[1] = (osc_params)OSC(WAVE_SAW, 0.7f, .cents = 7);
        p.filter = FILTER_LADDER; p.cutoff = 480; p.resonance = 0.15f; p.key_track = 0.5f;
        p.filter_env_amount = 2.6f; p.filter_env = (envelope){ 0.08f, 0.5f, 0.55f, 0.2f };
        p.velocity_to_filter = 1.2f;
        p.amp_env = (envelope){ 0.04f, 0.3f, 0.85f, 0.2f };
        p.lfo_rate = 5.0f; p.lfo_pitch = 6; p.gain = -12;
        break;
    default:
        break;
    }
    return p;
}

/* ------------------------------------------------------------------ */
/*  Drum synth                                                         */
/* ------------------------------------------------------------------ */

drum_kit drums_preset(kit_preset preset)
{
    switch (preset) {
    case KIT_PUNCHY:
        return (drum_kit){ 57, 0.85f, 0.38f, 0.5f, 205, 0.75f, 0.17f, 0.045f, 0.8f, -4 };
    case KIT_LOFI:
        return (drum_kit){ 52, 0.5f, 0.45f, 0.35f, 170, 0.5f, 0.2f, 0.07f, 0.3f, -4 };
    case KIT_808:
    default:
        return (drum_kit){ 47, 0.6f, 0.9f, 0.2f, 185, 0.65f, 0.22f, 0.06f, 0.6f, -4 };
    }
}

/* 808-style metallic partials for hats and cymbals. */
static const float metal_hz[6] = { 205.3f, 304.4f, 369.6f, 522.7f, 540.0f, 800.0f };

static float metal(double t, const float *hz, float scale)
{
    float s = 0;
    for (int i = 0; i < 6; i++) {
        double ph = frac(t * hz[i] * scale);
        double dt = hz[i] * scale / audio.rate;
        s += (ph < 0.5 ? 1.0f : -1.0f) + blep(ph, dt) - blep(frac(ph + 0.5), dt);
    }
    return s / 6.0f;
}

/* One drum hit's length in frames (0: not a drum). */
static uint32_t hit_frames(const drum_kit *k, int which)
{
    const float rate = (float)audio.rate;
    float len_s;
    switch (which) {
    case KICK: case TOM_LOW: case TOM_HIGH: len_s = (which == KICK ? k->kick_decay : 0.45f) * 1.2f + 0.05f; break;
    case SNARE: len_s = k->snare_decay * 1.3f + 0.05f; break;
    case CLAP:  len_s = 0.45f; break;
    case HAT:   len_s = k->hat_decay * 1.4f + 0.02f; break;
    case OPEN_HAT: len_s = k->hat_decay * 7.0f + 0.05f; break;
    case CRASH: len_s = 2.2f; break;
    case RIM:   len_s = 0.06f; break;
    default: return 0;
    }
    return (uint32_t)(len_s * rate);
}

/* One drum hit, sounding: its state from one run to the next. */
typedef struct {
    int which;
    rng r;
    svf_state f1, f2;
    double phase;
    uint32_t i, n;          /* frames made, of n */
    float gain, g_hp, g_hat, g_hat_bp, g_clap, g_rim, g_crash, kick_drive;
} drum_hit;

static void hit_init(drum_hit *h, const drum_kit *k, int which, float vel, uint32_t seed, uint32_t n)
{
    const float rate = (float)audio.rate;
    memset(h, 0, sizeof *h);
    h->which = which;
    h->n = n;
    h->r = (rng){ seed * 2246822519u + 7 };
    h->gain = db_to_gain(k->gain) * cm7_powf(vel, 1.3f);
    h->g_hp = cm7_tanf((float)M_PI * clampf(1500.0f + 5000.0f * k->tone, 20, rate * 0.45f) / rate);
    h->g_hat = cm7_tanf((float)M_PI * 7500.0f / rate);
    h->g_hat_bp = cm7_tanf((float)M_PI * clampf(9000.0f + 3000.0f * k->tone, 20, rate * 0.45f) / rate);
    h->g_clap = cm7_tanf((float)M_PI * 1150.0f / rate);
    h->g_rim = cm7_tanf((float)M_PI * 1700.0f / rate);
    h->g_crash = cm7_tanf((float)M_PI * 4500.0f / rate);
    h->kick_drive = 1.0f + 5.0f * k->kick_drive;
}

/* Frames [h->i, upto) of the hit, added at L[at + i - pos]. */
static void hit_run(drum_hit *h, const drum_kit *k, uint32_t upto, float *L, float *R, int64_t base)
{
    const float rate = (float)audio.rate;
    const int which = h->which;
    rng r = h->r;
    svf_state f1 = h->f1, f2 = h->f2;
    double phase = h->phase;
    const float gain = h->gain, g_hp = h->g_hp, g_hat = h->g_hat, g_hat_bp = h->g_hat_bp, g_clap = h->g_clap,
                g_rim = h->g_rim, g_crash = h->g_crash, kick_drive = h->kick_drive;
    for (uint32_t i = h->i; i < upto; i++) {
        float t = i / rate, s = 0;
        switch (which) {
        case KICK: case TOM_LOW: case TOM_HIGH: {
            float base = which == KICK ? k->kick_tune : which == TOM_LOW ? 105.0f : 165.0f;
            float punch = which == KICK ? k->kick_punch : 0.35f;
            float decay = which == KICK ? k->kick_decay : 0.4f;
            float f = base * (1.0f + punch * 5.0f * cm7_expf(-t / 0.028f));
            phase = frac(phase + f / rate);
            float body = cm7_sinf((float)(2.0 * M_PI * phase)) * cm7_expf(-6.9f * t / decay);
            float click = rng_bipolar(&r) * cm7_expf(-t / 0.0018f) * 0.35f * (0.4f + k->tone);
            s = body + click;
            if (which == KICK) s = cm7_tanhf(s * kick_drive) / cm7_tanhf(kick_drive);
            else s *= 0.8f;
            break;
        }
        case SNARE: {
            float f = k->snare_tune * (1.0f + 0.4f * cm7_expf(-t / 0.012f));
            phase = frac(phase + f / rate);
            float body = (cm7_sinf((float)(2.0 * M_PI * phase)) + 0.45f * cm7_sinf((float)(2.0 * M_PI * phase * 1.62)))
                         * cm7_expf(-t / 0.045f) * (1.0f - 0.5f * k->snare_snap);
            float nz = svf_tick(&f1, rng_bipolar(&r), g_hp, 1.2f, FILTER_HIGHPASS);
            nz *= cm7_expf(-6.9f * t / k->snare_decay) * k->snare_snap * 1.3f;
            s = body * 0.8f + nz;
            break;
        }
        case CLAP: {
            float env = 0;
            for (int b = 0; b < 3; b++) {
                float tb = t - b * 0.011f;
                if (tb >= 0) env += cm7_expf(-tb / 0.0035f);
            }
            if (t > 0.03f) env += 0.6f * cm7_expf(-6.9f * (t - 0.03f) / 0.28f);
            s = svf_tick(&f1, rng_bipolar(&r), g_clap, 0.7f, FILTER_BANDPASS) * env * 1.4f;
            break;
        }
        case HAT: case OPEN_HAT: case CRASH: {
            float m = metal(t, metal_hz, which == CRASH ? 1.4f : 1.0f) + rng_bipolar(&r) * 0.35f;
            float decay = which == HAT ? k->hat_decay : which == OPEN_HAT ? k->hat_decay * 6.0f : 1.8f;
            float x = svf_tick(&f1, m, which == CRASH ? g_crash : g_hat_bp, 1.0f, FILTER_BANDPASS);
            x = svf_tick(&f2, x, g_hat, 1.4f, FILTER_HIGHPASS);
            s = x * cm7_expf(-6.9f * t / decay) * (which == CRASH ? 0.9f : 1.2f);
            break;
        }
        case RIM: {
            phase = frac(phase + 1700.0 / rate);
            s = (cm7_sinf((float)(2.0 * M_PI * phase)) * 0.6f
                 + svf_tick(&f1, rng_bipolar(&r), g_rim, 0.8f, FILTER_BANDPASS)) * cm7_expf(-t / 0.009f);
            break;
        }
        }
        s *= gain;
        /* tiny stereo placement so the kit isn't a mono point */
        float pan = which == HAT || which == OPEN_HAT ? 0.25f : which == TOM_HIGH ? -0.3f
                  : which == TOM_LOW ? 0.3f : which == CRASH ? -0.2f : 0.0f;
        L[i - base] += s * (pan > 0 ? 1.0f - pan : 1.0f);
        R[i - base] += s * (pan < 0 ? 1.0f + pan : 1.0f);
    }
    h->i = upto;
    h->r = r;
    h->f1 = f1;
    h->f2 = f2;
    h->phase = phase;
}

/*
 * The drum machine as a node: hits sound from their start for their
 * length, added in the part's order (as rendering hit after hit into one
 * buffer does), then the kit's tone filter runs over everything.
 */
typedef struct { int which; float vel; uint32_t at, n, seed; } drum_hit_par;

typedef struct {
    drum_kit k;
    uint32_t count, len, frames;     /* frames: the whole length, known up front */
    float    a;                      /* tone filter */
    drum_hit_par *h;                 /* in the part's order */
    uint32_t *by_at;                 /* hit indexes by start */
} drums_par;

typedef struct {
    drum_hit **hit;                  /* by hit index, while sounding */
    uint32_t *active, nactive;       /* sounding hits, in hit order */
    uint32_t next;                   /* in by_at */
    float yl, yr;
} drums_st;

static bool drums_start(sinst *I, void *vst)
{
    drums_st *st = vst;
    const drums_par *p = I->n->par;
    I->end = p->frames;
    if (!p->count) return true;
    st->hit = calloc(p->count, sizeof *st->hit);
    st->active = calloc(p->count, sizeof *st->active);
    return st->hit && st->active;
}

static void drums_stop(sinst *I, void *vst)
{
    drums_st *st = vst;
    const drums_par *p = I->n->par;
    for (uint32_t i = 0; st->hit && i < p->count; i++) free(st->hit[i]);
    free(st->hit);
    free(st->active);
}

static void drums_run(sinst *I, void *vst, float *L, float *R, uint32_t n)
{
    drums_st *st = vst;
    const drums_par *p = I->n->par;
    const int64_t pos = I->pos, F = pos + n;
    memset(L, 0, n * sizeof *L);
    memset(R, 0, n * sizeof *R);
    /* hits starting in this run join the sounding ones, kept in hit order */
    while (st->next < p->count && p->h[p->by_at[st->next]].at < F) {
        uint32_t idx = p->by_at[st->next++];
        const drum_hit_par *hp = &p->h[idx];
        if (!hp->n) continue;
        drum_hit *h = malloc(sizeof *h);
        if (!h) continue;
        hit_init(h, &p->k, hp->which, hp->vel, hp->seed, hp->n);
        st->hit[idx] = h;
        uint32_t k = st->nactive++;
        while (k > 0 && st->active[k - 1] > idx) { st->active[k] = st->active[k - 1]; k--; }
        st->active[k] = idx;
    }
    uint32_t keep = 0;
    for (uint32_t k = 0; k < st->nactive; k++) {
        uint32_t idx = st->active[k];
        const drum_hit_par *hp = &p->h[idx];
        drum_hit *h = st->hit[idx];
        int64_t upto = F - hp->at;                           /* hit frames before the run's end */
        if (upto > hp->n) upto = hp->n;
        hit_run(h, &p->k, (uint32_t)upto, L, R, pos - hp->at);
        if (h->i < hp->n) { st->active[keep++] = idx; continue; }
        free(h);
        st->hit[idx] = NULL;
    }
    st->nactive = keep;
    /* overall tone: gentle one-pole low-pass */
    const float a = p->a;
    float yl = st->yl, yr = st->yr;
    for (uint32_t i = 0; i < n; i++) {
        yl = L[i] + a * (yl - L[i]);
        yr = R[i] + a * (yr - R[i]);
        L[i] = yl; R[i] = yr;
    }
    st->yl = yl;
    st->yr = yr;
}

static void drums_drop(snode *n) { drums_par *p = n->par; if (p) { free(p->h); free(p->by_at); free(p); } }
static const snode_ops drums_ops = { "drums", sizeof(drums_st), drums_start, drums_run, drums_stop, drums_drop, 0, NULL };

static const drum_hit_par *sort_hits;
static int by_hit_start(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    if (sort_hits[x].at != sort_hits[y].at) return sort_hits[x].at < sort_hits[y].at ? -1 : 1;
    return x < y ? -1 : x > y;
}

sound drums_render(const drum_kit *k, const part *hits)
{
    audio_fp_setup();
    drums_par *p = calloc(1, sizeof *p);
    if (!p) return (sound){ 0 };
    p->k = *k;
    p->len = ticks_to_frames(hits->length);
    p->frames = p->len ? p->len : 1;
    p->count = hits->count;
    float fc = 3000.0f + 17000.0f * k->tone;
    p->a = cm7_expf(-2.0f * (float)M_PI * fc / audio.rate);
    if (hits->count) {
        p->h = calloc(hits->count, sizeof *p->h);
        p->by_at = malloc(hits->count * sizeof *p->by_at);
        if (!p->h || !p->by_at) { drums_drop(&(snode){ .par = p }); return (sound){ 0 }; }
    }
    for (uint32_t i = 0; i < hits->count; i++) {
        const note_event *e = &hits->events[i];
        drum_hit_par *hp = &p->h[i];
        hp->which = e->pitch;
        hp->vel = e->velocity / 127.0f;
        hp->at = ticks_to_frames(e->start);
        hp->n = hit_frames(k, e->pitch);
        hp->seed = i * 31u + e->start;
        if (hp->n && hp->at + hp->n > p->frames) p->frames = hp->at + hp->n;
        p->by_at[i] = i;
    }
    if (hits->count) {
        static pthread_mutex_t sort_lock = PTHREAD_MUTEX_INITIALIZER;
        pthread_mutex_lock(&sort_lock);
        sort_hits = p->h;
        qsort(p->by_at, hits->count, sizeof *p->by_at, by_hit_start);
        pthread_mutex_unlock(&sort_lock);
    }
    snode *n = snode_new(&drums_ops, p, p->len, 0);
    if (!n) { drums_drop(&(snode){ .par = p }); return (sound){ 0 }; }
    shash h;
    shash_init(&h, "drums");
    shash_f32(&h, k->kick_tune); shash_f32(&h, k->kick_punch); shash_f32(&h, k->kick_decay); shash_f32(&h, k->kick_drive);
    shash_f32(&h, k->snare_tune); shash_f32(&h, k->snare_snap); shash_f32(&h, k->snare_decay); shash_f32(&h, k->hat_decay);
    shash_f32(&h, k->tone); shash_f32(&h, k->gain);
    shash_u64(&h, p->len); shash_u64(&h, p->frames); shash_u64(&h, audio.rate);
    for (uint32_t i = 0; i < p->count; i++) {
        const drum_hit_par *hp = &p->h[i];
        shash_u64(&h, (uint64_t)(uint32_t)hp->which); shash_f32(&h, hp->vel);
        shash_u64(&h, hp->at); shash_u64(&h, hp->n); shash_u64(&h, hp->seed);
    }
    shash_done(&h, n);
    sound out = sound_of_node(n, NULL);
    marks_from_part(&out, hits, MARK_DRUM);
    return sound_finish(out);
}
