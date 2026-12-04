/*
 * voice.h — synths written in the song itself.
 *
 * A voice is a function that makes ONE sample of ONE note. The engine
 * calls it for every sample of every note, 2x oversampled, and handles the
 * rest (polyphony, timing, anti-aliasing, when a note is finished):
 *
 *     float organ(voice v)
 *     {
 *         float s = saw(v->hz) + 0.5f * square(v->hz * 2);
 *         s = ladder(s, 400 + 3000 * adsr(0.001, 0.3, 0.2, 0.3), 0.4);
 *         return s * adsr(0.005, 0.2, 0.7, 0.4) * 0.3f;
 *     }
 *
 *     play(synth(organ, melody()));
 *
 * Return a float for mono, or a `stereo` for a stereo voice. ±1 is full
 * scale, and the notes of a chord add up, so keep one note around 0.2-0.3.
 *
 * The building blocks below (saw, ladder, adsr, ...) remember their state
 * from one sample to the next by the ORDER they are called in: the first
 * block called is block 1, the second block 2, ... So call the same blocks
 * in the same order every sample. Don't skip one behind an `if`: compute
 * it and choose afterwards (s = held ? a : b). Loops with a fixed count
 * are fine.
 *
 * To change a stock synth, put it in a voice: patch_voice(p) plays a
 * synth_patch, and p's filter, drive, levels, LFO amounts, ... can be
 * changed while the note plays.
 */
#pragma once

#include "audio.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct { float l, r; } stereo;

#define VOICE_KNOBS 8

/* What a voice knows about the note it is playing. */
typedef struct voice_state {
    float    hz;              /* the note's pitch in Hz (any tuning)           */
    float    vel;             /* velocity 0..1                                 */
    note     pitch;           /* the note itself                               */
    uint8_t  edo;             /* its tuning (0 = 12)                           */
    bool     gate;            /* true while the key is held                    */
    double   t;               /* seconds since the note started                */
    float    held;            /* seconds the key is held for                   */
    float    from_hz;         /* the previous note (0 for the first): glide    */
    uint32_t index;           /* which note of the part: 0, 1, 2, ... by start */
    uint32_t id;              /* ... and by where it was written in the part   */
    float    rate;            /* samples per second the voice runs at          */
    float    knob[VOICE_KNOBS]; /* the instrument's knobs                      */
    bool     done;            /* set it to end the note now                    */
    stereo   in;              /* an effect's input sample (effect_render)      */
    void    *user;            /* the instrument's user pointer (interpreters)  */

    /* the engine's */
    struct voice_slot *slot_;
    uint32_t slot_at_, slot_count_, slot_cap_;
    uint32_t seed_, rng_, frame_;
} voice_state;

typedef voice_state *voice;

typedef float  (*voice_fn)(voice v);
typedef stereo (*voice_fn_stereo)(voice v);

/* A playable synth made from a voice function (set one of the two). */
typedef struct {
    voice_fn        voice;
    voice_fn_stereo voice_stereo;
    float knob[VOICE_KNOBS];  /* handed to every note as v->knob[]            */
    float gain;               /* dB                                           */
    float tail;               /* longest a note may ring after release, s (0 = 10) */
    void *user;               /* handed to every note as v->user (for interpreters) */
} instrument;

sound instrument_render(const instrument *ins, const part *notes);
/* The voice as an effect on s (consumed): each sample of s is v->in, what
 * it returns is the output. Streams like any effect; see voice.c. */
sound effect_render(const instrument *ins, sound s);

/* ---- building blocks: only inside a voice function ------------------ */

/* Oscillators, band-limited (no aliasing fizz on high notes). hz may
 * change every sample: vibrato, sweeps and FM just work. */
float osc(waveform w, float hz);
float saw(float hz);
float square(float hz);
float pulse(float hz, float width);          /* width 0.05..0.95              */
float triangle(float hz);
float sine(float hz);
float noise(void);                           /* white, -1..1                  */
float lfo(float hz);                         /* slow sine, -1..1              */
float fm(float hz, float mod);               /* sine, phase pushed by mod (radians): fm(hz, 2 * sine(hz * 3)) */
/* Several detuned copies spread across the stereo field (a supersaw). */
stereo unison(waveform w, float hz, int voices, float detune_cents, float width);

/* Envelopes and smoothing: 0..1 */
float adsr(float attack, float decay, float sustain, float release);   /* follows the key */
float glide(float seconds);                  /* Hz sliding from v->from_hz to v->hz */
float slew(float x, float seconds);          /* x, smoothed                   */

/* Filters: cutoff in Hz (may move every sample), res 0..1 (1 = it rings
 * on its own). x may be a float or a stereo. */
#define lowpass(x, hz, res)  _Generic((x), stereo: voice_svf_s, default: voice_svf_f)((x), (hz), (res), FILTER_LOWPASS)
#define highpass(x, hz, res) _Generic((x), stereo: voice_svf_s, default: voice_svf_f)((x), (hz), (res), FILTER_HIGHPASS)
#define bandpass(x, hz, res) _Generic((x), stereo: voice_svf_s, default: voice_svf_f)((x), (hz), (res), FILTER_BANDPASS)
#define ladder(x, hz, res)   _Generic((x), stereo: voice_ladder_s, default: voice_ladder_f)((x), (hz), (res))
/* Shaping, no state (so these may sit behind an if). amount 0..1 */
#define drive(x, amount)     _Generic((x), stereo: voice_drive_s, default: voice_drive_f)((x), (amount))
#define fold(x, amount)      _Generic((x), stereo: voice_fold_s, default: voice_fold_f)((x), (amount))

/* Feedback comb tuned to hz: a plucked string is comb(burst, v->hz, 0.996, 0.3)
 * with a short noise burst going in. damping 0..1 darkens each round trip. */
float comb(float x, float hz, float feedback, float damping);

/* Delay lines, for waveguides (strings, tubes), flangers, feedback loops:
 *     delay_line d = line(0.1);                 up to 0.1 s; a block
 *     float back = tap(d, 1.0 / v->hz);         read any delay (fractional), as often as you like
 *     feed(d, x + 0.99 * back);                 write this sample's input, once per sample
 * tap() before feed() reads exactly that many seconds back. */
typedef struct { struct voice_line *l; } delay_line;
delay_line line(float max_seconds);
float tap(delay_line d, float seconds);
void  feed(delay_line d, float x);

/* Per-note memory: `count` floats, zero when the note starts, kept from
 * one sample to the next. For anything worth working out once per note:
 *     float *m = memory(1);
 *     if (v->t == 0) m[0] = expensive(v->hz);
 * (The count is fixed by the first call.) */
float *memory(int count);

/* First-order allpass y = a*x + x[-1] - a*y[-1]: changes timing, not level.
 * a < 0 delays lows more than highs: in a string loop, that's stiffness. */
float allpass(float x, float a);
/* 6 dB/oct low-pass, gentle and exact: pole exp(-2 pi hz / v->rate). */
float onepole(float x, float hz);

/* A stock synth as a block: plays p on this note. */
stereo patch_voice(synth_patch p);

/* stereo helpers */
static inline stereo stereo_of(float l, float r)        { return (stereo){ l, r }; }
static inline stereo stereo_add(stereo a, stereo b)     { return (stereo){ a.l + b.l, a.r + b.r }; }
static inline stereo stereo_scale(stereo s, float g)    { return (stereo){ s.l * g, s.r * g }; }
stereo pan(float x, float where);            /* -1 left .. +1 right, equal power */

/* behind the macros */
float  voice_svf_f(float x, float hz, float res, int kind);
stereo voice_svf_s(stereo x, float hz, float res, int kind);
float  voice_ladder_f(float x, float hz, float res);
stereo voice_ladder_s(stereo x, float hz, float res);
float  voice_drive_f(float x, float amount);
stereo voice_drive_s(stereo x, float amount);
float  voice_fold_f(float x, float amount);
stereo voice_fold_s(stereo x, float amount);
