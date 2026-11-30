/*
 * cm7.h — the language prelude: everything a song can use without
 * declaring it. Every song is built with this included.
 *
 *     int main(void) {
 *         tempo(120bpm);
 *         play(beep(C4, 1b));
 *         return 0;
 *     }
 *
 * main() takes no arguments: it play()s sections onto the song, one after
 * another, and the song is what gets rendered.
 */
#pragma once

#include "audio.h"
#include "music.h"
#include "voice.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- time ------------------------------------------------------- */

void     tempo(double bpm);               /* from here on               */
uint32_t cm7_ms(double ms);          /* ticks at the current tempo */
uint32_t cm7_seconds(double s);
#define MS(x)      cm7_ms(x)         /* 250ms -> MS(250)           */
#define SECONDS(x) cm7_seconds(x)    /* 2s    -> SECONDS(2)        */

/* ---- the song ---------------------------------------------------- */

void play(sound s);                       /* at the cursor, then move on */
void layer(sound s);                      /* at the cursor, stay put     */
void rest(uint32_t ticks);
void loop_count(int n);                   /* passes of loop() when compiled */
extern int cm7_loop_count;

/* ---- making sound ------------------------------------------------ */

sound beep(note n, uint32_t length);              /* a plain C-style beep */
sound beep_chord(chord c, uint32_t length);
sound beep_part(part p);                          /* consumes p */
/* synth(what, notes): play notes on a synth. `what` is any of
 *     PATCH_PLUCK           a preset
 *     my_patch              a synth_patch (patch(PATCH_...) with changes)
 *     organ                 your own voice function: float organ(voice v)
 *     my_instrument         an instrument (a voice + knobs, gain, tail)
 * Consumes the part. */
#define synth(what, p) _Generic((what),                                    \
    synth_patch: cm7_synth_patch, instrument: cm7_synth_instrument,         \
    voice_fn: cm7_synth_voice, voice_fn_stereo: cm7_synth_voice_stereo,     \
    default: cm7_synth_preset)((what), (p))
sound cm7_synth_preset(patch_preset preset, part p);
sound cm7_synth_patch(synth_patch patch, part p);
sound cm7_synth_instrument(instrument ins, part p);
sound cm7_synth_voice(voice_fn fn, part p);
sound cm7_synth_voice_stereo(voice_fn_stereo fn, part p);

/* A preset's settings, to change before playing: */
/*     synth_patch p = patch(PATCH_ACID_BASS);  p.cutoff = 500;  synth(p, notes) */
synth_patch patch(patch_preset preset);

/* An instrument from a voice function, so it can get knobs, gain, tail:
 *     instrument dark = instrument_of(organ);  dark.knob[0] = 300; */
#define instrument_of(fn) _Generic((fn),                                    \
    voice_fn: cm7_instrument_mono, voice_fn_stereo: cm7_instrument_stereo)(fn)
static inline instrument cm7_instrument_mono(voice_fn fn)          { return (instrument){ .voice = fn }; }
static inline instrument cm7_instrument_stereo(voice_fn_stereo fn) { return (instrument){ .voice_stereo = fn }; }
/* What a voice function plays when it is run on its own (the editor's ▶). */
part  cm7_audition(void);
sound drum_machine(kit_preset kit, part p);       /* consumes p */
sound load_sample(const char *path);              /* wav, mp3, flac, ... */

/* 16th-note step pattern: pattern("x...x...x...x...", KICK) */
part  pattern(const char *steps, note n);
/* A part with one note / one chord at the start. */
part  one_note(note n, uint32_t length);
part  one_chord(chord c, uint32_t length);

/* chord_of(3, C4, E4, G4) */
chord chord_of(int count, ...);

/* A chord from its name, the tuning optional (12 when left out):
 *     chord a = make_chord("Am7");
 *     chord b = make_chord("C7", 31);      31-EDO, spelled properly
 * Root in octave 4; chord_octave(c, -1) moves it. See chord_make() in
 * music.h for every spelling it reads. */
#define make_chord(...) cm7_make_chord_(__VA_ARGS__, 0, 0)
#define cm7_make_chord_(name, edo, ...) chord_make((name), (uint8_t)(edo))

/* ---- the same math on notes and chords ---------------------------
 *
 *   distance(a, b)                  how far apart, octaves ignored (0 .. 6 in 12-EDO)
 *   distance(a, b, WHEEL_FIFTHS)    ... counted in fifths: how related they are
 *   distance(a, b, w, 31)           notes in 31-EDO (a chord knows its tuning)
 *   transpose(x, steps)             exact steps up (negative: down)
 *   turn(x, spots[, w[, edo]])      round the wheel, staying in the same register
 *   mirror(x, a, b)                 flip so a and b swap: mirror(c, C4, G4) is negative harmony
 *
 * x, a and b are notes or chords (both the same kind). For chords,
 * distance is the voice-leading distance: the least total movement. */
#define distance(...)  cm7_distance_(__VA_ARGS__, 0, 0, 0)
#define turn(...)      cm7_turn_(__VA_ARGS__, 0, 0, 0)
#define transpose(x, steps) _Generic((x), chord: chord_transpose, default: cm7_transpose_note)((x), (steps))
#define mirror(x, a, b)     _Generic((x), chord: chord_mirror, default: cm7_mirror_note)((x), (a), (b))

#define cm7_distance_(a, b, w, edo, ...) \
    _Generic((a), chord: cm7_distance_chord, default: cm7_distance_note)((a), (b), (w), (edo))
#define cm7_turn_(x, spots, w, edo, ...) \
    _Generic((x), chord: cm7_turn_chord, default: cm7_turn_note)((x), (spots), (w), (edo))

static inline int   cm7_distance_note(int a, int b, int w, int edo)
{ return note_distance((note)a, (note)b, (wheel)w, (uint8_t)edo); }
static inline int   cm7_distance_chord(chord a, chord b, int w, int edo)
{ (void)edo; return chord_distance(&a, &b, (wheel)w); }
static inline note  cm7_turn_note(int n, int spots, int w, int edo)
{ return wheel_turn((note)n, spots, (wheel)w, (uint8_t)edo); }
static inline chord cm7_turn_chord(chord c, int spots, int w, int edo)
{ (void)edo; return chord_turn(c, spots, (wheel)w); }
static inline note  cm7_transpose_note(int n, int steps) { return (note)(n + steps); }
static inline note  cm7_mirror_note(int n, int a, int b) { return note_mirror((note)n, (note)a, (note)b); }

static inline sound mix(sound a, sound b) { return sound_mix(a, b); }
static inline sound then(sound a, sound b) { return sound_then(a, b); }
static inline sound repeat(sound s, int times) { return sound_repeat(s, times); }

/* ---- //show: the translator adds cm7_show_(line, "x", x) to the line --- */

void cm7_show_note(int line, const char *name, unsigned char n);   /* note = uint8_t */
void cm7_show_chord(int line, const char *name, chord c);
void cm7_show_scale(int line, const char *name, scale s);
void cm7_show_part(int line, const char *name, part p);
void cm7_show_sound(int line, const char *name, sound s);
void cm7_show_patch(int line, const char *name, synth_patch p);
void cm7_show_stereo(int line, const char *name, stereo s);
void cm7_show_instrument(int line, const char *name, instrument ins);
void cm7_show_int(int line, const char *name, long long v);
void cm7_show_uint(int line, const char *name, unsigned long long v);
void cm7_show_double(int line, const char *name, double v);
void cm7_show_bool(int line, const char *name, bool v);
void cm7_show_str(int line, const char *name, const char *v);
void cm7_show_other(int line, const char *name, ...);

#define cm7_show_(line, name, x) _Generic((x),                                  \
    unsigned char: cm7_show_note,  chord: cm7_show_chord, scale: cm7_show_scale,  \
    part: cm7_show_part, sound: cm7_show_sound, synth_patch: cm7_show_patch,      \
    stereo: cm7_show_stereo, instrument: cm7_show_instrument,                     \
    signed char: cm7_show_int, short: cm7_show_int, int: cm7_show_int,            \
    long: cm7_show_int, long long: cm7_show_int,                                  \
    unsigned short: cm7_show_uint, unsigned int: cm7_show_uint,                   \
    unsigned long: cm7_show_uint, unsigned long long: cm7_show_uint,              \
    float: cm7_show_double, double: cm7_show_double, bool: cm7_show_bool,         \
    char *: cm7_show_str, const char *: cm7_show_str,                             \
    default: cm7_show_other)((line), (name), (x))

/* ---- used by the generated runner -------------------------------- */

typedef struct {
    const char *name;
    sound (*call)(void);
} cm7_entry;

note  cm7_default_note(void);        /* C4, for functions taking a note   */
chord cm7_default_chord(void);       /* C major, for functions taking one */
sound cm7_take_song(void);           /* what play() collected            */
void  cm7_show_text(int line, const char *name, const char *text);   /* a //show value */
void  cm7_write_info(const char *prefix, const sound *s);           /* <prefix>.notes/.show */
int   cm7_run(int argc, char **argv, const cm7_entry *entries, int n);
