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

/* ---- making sound ------------------------------------------------ */

sound beep(note n, uint32_t length);              /* a plain C-style beep */
sound beep_chord(chord c, uint32_t length);
sound beep_part(part p);                          /* consumes p */
sound synth(patch_preset preset, part p);         /* consumes p */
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
void cm7_show_int(int line, const char *name, long long v);
void cm7_show_uint(int line, const char *name, unsigned long long v);
void cm7_show_double(int line, const char *name, double v);
void cm7_show_bool(int line, const char *name, bool v);
void cm7_show_str(int line, const char *name, const char *v);
void cm7_show_other(int line, const char *name, ...);

#define cm7_show_(line, name, x) _Generic((x),                                  \
    unsigned char: cm7_show_note,  chord: cm7_show_chord, scale: cm7_show_scale,  \
    part: cm7_show_part, sound: cm7_show_sound, synth_patch: cm7_show_patch,      \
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
int   cm7_run(int argc, char **argv, const cm7_entry *entries, int n);
