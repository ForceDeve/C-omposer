/*
 * music.h — the runtime music types of the language, and the C helpers
 * that give them their behaviour.
 *
 * (Enums are plain C enums, so they're int-sized; struct fields that hold
 * them are uint8_t to keep the structs byte-sized.)
 *
 * Design rules:
 *   - Everything that fits in a byte is a byte.
 *   - Nothing derived is stored. A chord stores its notes; its root and
 *     quality are computed from them, so editing one note renames the chord.
 *   - Stepping wraps where music wraps: mode_next(LOCRIAN) is IONIAN, and
 *     scale_degree() past the last degree continues in the next octave.
 *
 * The editor's autocomplete tables (editor/src/language.c) mirror these.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ------------------------------------------------------------------ */
/*  note                                                               */
/* ------------------------------------------------------------------ */

/* A pitch as a MIDI number: C4 = 60, A4 = 69. One byte, so n++ is a
 * semitone up, n += 7 a fifth up, and arrays of notes are plain bytes.
 * 0..127 is the MIDI range; 128..255 are valid (very high) pitches that
 * just can't be sent as MIDI. Arithmetic wraps like any uint8_t.
 * Loudness is not part of a note: it belongs to the event that plays it. */
typedef uint8_t note;

#define NOTE_C4 ((note)60)
#define NOTE_A4 ((note)69)

static inline uint8_t note_pitch_class(note n) { return n % 12; }  /* C=0 .. B=11 */
static inline int     note_octave(note n)      { return n / 12 - 1; } /* MIDI 0 is C-1 */

/* Frequency in Hz, 12-tone equal temperament, A4 = 440 Hz. */
double note_freq(note n);

/* "C4", "F#3", "Bb-1". buf needs 6 bytes. Returns buf. */
char *note_name(note n, char *buf, size_t size);

/* Name of a pitch class (0..11) without octave: "C", "C#", "Eb", ... */
const char *pitch_class_name(uint8_t pc);

/* ------------------------------------------------------------------ */
/*  tuning: equal divisions of the octave (EDO)                        */
/* ------------------------------------------------------------------ */

/* A tuning is one byte: the number of equal steps per octave. 12 is
 * standard; 31 gives near-pure thirds and a real harmonic seventh; 19, 22,
 * 24, 53 ... all work. 0 means 12, so zero-initialised structs are normal
 * 12-tone.
 *
 * Inside a tuning the note byte counts *steps of that tuning*: note++ is
 * one step (a semitone in 12-EDO, a diesis of ~39 cents in 31-EDO).
 * Middle C sits at edo_c4(): 60 in 12-EDO, so MIDI numbers still work,
 * and near the middle of the byte (124 in 31-EDO) otherwise, which gives
 * 256/edo octaves of range (about 8 in 31-EDO).
 *
 * Note names and scales are spelled on the chain of fifths, so in 31-EDO
 * C# and Db are different notes, as they should be. */

static inline uint8_t edo_of(uint8_t edo) { return edo ? edo : 12; }

note   edo_c4(uint8_t edo);          /* step number of middle C            */
double edo_c4_freq(void);            /* Hz of middle C in every tuning (A4=440 in 12-EDO) */
int    edo_fifth(uint8_t edo);       /* steps in the tuning's fifth: 12->7, 31->18, 53->31 */
int    edo_chromatic(uint8_t edo);   /* steps from C to C#: 12->1, 31->2, 19->1 */

/* A note spelled as a position on the chain of fifths (0 = C, 1 = G,
 * 2 = D, -1 = F, 6 = F#, -5 = Db, 7 = C#, ...) in a given octave.
 * edo_note(31, 6, 4) is F#4 in 31-EDO. */
note edo_note(uint8_t edo, int fifths, int octave);

/* Frequency and name of a note in a tuning. Steps that don't fall on the
 * chain of fifths (the in-between steps of 24-EDO, 36-EDO, ...) are named
 * with ups: "C^4" is one step above C4. */
double note_freq_edo(note n, uint8_t edo);
char  *note_name_edo(note n, uint8_t edo, char *buf, size_t size);

/* Cents between two notes in a tuning (1200 = an octave). */
double edo_cents(int steps, uint8_t edo);

/* ------------------------------------------------------------------ */
/*  scale                                                              */
/* ------------------------------------------------------------------ */

/* The family of a scale. Its mode picks which degree it starts on, so
 * mode = DORIAN on SCALE_MAJOR gives the dorian mode; on SCALE_MELODIC_MINOR
 * mode 3 gives lydian dominant, and so on. */
typedef enum {
    SCALE_MAJOR,            /* diatonic: the 7 church modes             */
    SCALE_HARMONIC_MINOR,
    SCALE_MELODIC_MINOR,
    SCALE_PENTATONIC,       /* major pentatonic; mode 4 = minor pent.   */
    SCALE_BLUES,
    SCALE_WHOLE_TONE,
    SCALE_CHROMATIC,        /* the 12 named notes (also in other EDOs) */
    SCALE_EDO_ALL,          /* every step of the tuning: 31 notes in 31-EDO */
    SCALE_KIND_COUNT
} scale_kind;

/* Mode names for SCALE_MAJOR. Other kinds use the same numbers (0 = as
 * written, 1 = starting on the 2nd degree, ...). */
typedef enum {
    IONIAN, DORIAN, PHRYGIAN, LYDIAN, MIXOLYDIAN, AEOLIAN, LOCRIAN,
    MAJOR = IONIAN,
    MINOR = AEOLIAN,
} mode;

/* 4 bytes. The notes are computed with scale_degree(), not stored.
 * Set edo to play the same scale in another tuning: C major in 31-EDO
 * is { .root = edo_c4(31), .kind = SCALE_MAJOR, .edo = 31 }. */
typedef struct {
    note    root;
    uint8_t mode;   /* 0 .. scale_size()-1 */
    uint8_t kind;   /* scale_kind          */
    uint8_t edo;    /* tuning; 0 = 12      */
} scale;

/* Notes per octave (7 for major, 5 for pentatonic, edo for SCALE_EDO_ALL). */
uint8_t scale_size(const scale *s);

/* Next / previous mode, wrapping: LOCRIAN -> IONIAN. The root stays put. */
void mode_next(scale *s);
void mode_prev(scale *s);

/* The note at a scale degree. 0 = root, 1 = second, ...; degrees past the
 * top continue into the next octave and negative ones go down, so
 * scale_degree(s, d++) walks the scale forever. */
note scale_degree(const scale *s, int degree);

/* Name of the mode for display: "dorian", "harmonic minor mode 5", ... */
const char *scale_mode_name(const scale *s, char *buf, size_t size);

/* ------------------------------------------------------------------ */
/*  chord                                                              */
/* ------------------------------------------------------------------ */

#define CHORD_MAX 8

/* 10 bytes, no pointers. Only the notes (and their tuning) are stored,
 * lowest first by convention (order doesn't affect the name, only which
 * note is the bass). */
typedef struct {
    note    notes[CHORD_MAX];
    uint8_t count;
    uint8_t edo;    /* tuning of the notes; 0 = 12 */
} chord;

/* How a chord was read. Everything here is derived from the notes. */
typedef enum { THIRD_NONE, THIRD_MINOR, THIRD_MAJOR, THIRD_SUS2, THIRD_SUS4 } chord_third;
typedef enum { FIFTH_NONE, FIFTH_PERFECT, FIFTH_FLAT, FIFTH_SHARP } chord_fifth;
typedef enum { SEVENTH_NONE, SEVENTH_MAJOR, SEVENTH_MINOR, SEVENTH_DIM, SEVENTH_SIXTH } chord_seventh;

/* Bits for chord_info.extensions. */
enum {
    EXT_FLAT9  = 1 << 0, EXT_9  = 1 << 1, EXT_SHARP9  = 1 << 2,
    EXT_11     = 1 << 3, EXT_SHARP11 = 1 << 4,
    EXT_FLAT13 = 1 << 5, EXT_13 = 1 << 6,
};

typedef struct {
    uint8_t       root;        /* pitch class 0..11 */
    uint8_t       bass;        /* pitch class of the lowest note */
    uint8_t       third;       /* chord_third   */
    uint8_t       fifth;       /* chord_fifth   */
    uint8_t       seventh;     /* chord_seventh */
    uint8_t       extensions;  /* EXT_* bits */
} chord_info;

/* Chord names and analysis are 12-tone: in other tunings each note is
 * read as the nearest 12-tone pitch (so 31-EDO's harmonic seventh C-E-G-A#
 * reads as C7). Proper microtonal chord names are a later feature. */

/* Read a chord: picks the root that explains the notes with the fewest
 * alterations (the bass wins ties). Returns 0, or -1 for an empty chord. */
int chord_analyze(const chord *c, chord_info *out);

/* Pitch class of the root (0..11), computed from the notes. 0 if empty. */
uint8_t chord_root(const chord *c);

/* Chord symbol: "C", "Am7", "G7(b9)", "Bm7b5", "Cmaj7sus4(b5)", "C/E".
 * Any set of notes gets a name. Returns buf ("" for an empty chord). */
char *chord_name(const chord *c, char *buf, size_t size);

/* Add a note (ignored when the chord is full). */
void chord_add(chord *c, note n);

/* Build a chord by stacking thirds inside a scale (it takes the scale's
 * tuning): size 3 = triad,
 * 4 = seventh chord, ... from the given degree. So the I-vi-IV-V of a
 * scale is just degrees 0, 5, 3, 4. */
chord chord_from_scale(const scale *s, int degree, int size);

/* A chord from its symbol, in any tuning (edo 0 = 12), root in octave 4:
 *   chord_make("Am7", 0)       A C E G
 *   chord_make("C7", 31)       C E G Bb, with 31-EDO's own third and seventh
 *   chord_make("F#m7b5/C", 12) a slash chord: the bass goes underneath
 * Reads what chord_name() writes plus the usual spellings: maj7 M7 Δ7,
 * m min -, dim °, dim7, m7b5 ø, aug +, sus sus2 sus4, 5, 6, 6/9, 7, 9,
 * 11, 13, add9 add11 add13, alterations b5 #5 b9 #9 #11 b13 (bare or in
 * parentheses), no3 no5, /bass. Notes are spelled on the chain of fifths,
 * so in 31-EDO a diminished seventh is not a major sixth. An unreadable
 * name gives an empty chord (count 0) and a message on stderr. */
chord chord_make(const char *name, uint8_t edo);

/* The same chord in another tuning, by spelling rather than nearest pitch:
 * a 12-EDO chord is read first (root, third, fifth, ...) and each note is
 * rebuilt as that interval in the new tuning, so Cdim7's Bbb stays a
 * diminished seventh in 31-EDO. Notes of other tunings keep their
 * chain-of-fifths spelling; notes off the chain (quarter tones) go to the
 * nearest pitch. Octaves are kept. */
chord chord_to_edo(chord c, uint8_t edo);

/* Up (or down, negative) whole octaves, in the chord's own tuning. */
chord chord_octave(chord c, int octaves);

/* ------------------------------------------------------------------ */
/*  the wheels: distance, turning, mirroring                           */
/* ------------------------------------------------------------------ */

/* The pitch classes of a tuning laid around a clock face, C at 12 o'clock.
 * On the chromatic wheel neighbours are one step apart (C C# D ... B; 31
 * spots in 31-EDO); on the wheel of fifths they are a fifth apart
 * (C G D A E ...), so keys that share many notes sit side by side.
 * A wheel has no octaves: C4 and C2 are the same spot.
 *
 * Everything here works the same on a note and on a chord, and in every
 * tuning: a note's tuning is passed in (0 = 12), a chord carries its own. */
typedef enum { WHEEL_CHROMATIC, WHEEL_FIFTHS } wheel;

/* Spots on the wheel: edo for both in 12, 19, 31, 53 ... (24-EDO's wheel
 * of fifths has 12 spots: its quarter tones aren't on it). */
int  wheel_size(wheel w, uint8_t edo);

/* Where a note sits: 0 = C, then clockwise. On the wheel of fifths G = 1,
 * F = 11 (in 12-EDO). -1 for a note that isn't on that wheel. */
int  wheel_pos(note n, wheel w, uint8_t edo);

/* The note at a spot, in octave 4. Spots wrap: -1 is the last one. */
note wheel_note(int pos, wheel w, uint8_t edo);

/* Signed shortest way round from a to b: + is clockwise. In 12-EDO
 * wheel_way(C, B, WHEEL_CHROMATIC) = -1, wheel_way(C, F, WHEEL_FIFTHS) = -1,
 * wheel_way(C, F#, ...) = +6 (half way: either way, counted clockwise).
 * Notes off the wheel of fifths are measured on the chromatic wheel. */
int  wheel_way(note a, note b, wheel w, uint8_t edo);

/* How far apart two notes are on a wheel, octaves ignored: 0 .. size/2.
 * On the chromatic wheel this is the interval class (C to G = 5, it's
 * shorter downwards); on the wheel of fifths it's how related they are
 * (C to G = 1, C to F# = 6, the farthest). */
int  note_distance(note a, note b, wheel w, uint8_t edo);

/* Move a note `spots` round the wheel, keeping its register: the result is
 * the pitch of the new class nearest to n (ties go up). turn(C4, 1,
 * WHEEL_FIFTHS) is G3, a fourth down, not G4. For exact steps use n + k. */
note wheel_turn(note n, int spots, wheel w, uint8_t edo);

/* Mirror image: a and b swap places and everything else flips around the
 * point half way between them (note_mirror(E4, C4, G4) = Eb4). Mirroring
 * around C and G is negative harmony in C. */
static inline note note_mirror(note n, note a, note b) { return (note)(a + b - n); }

/* "P5", "M3", "m7", "A4", "P8", "M10", "-m3" (down). In other tunings the
 * interval is spelled on the chain of fifths, so 31-EDO's 7 steps is "A2"
 * and 6 steps "d3", next to its "m3" of 8; steps off the chain get a "^" for
 * each step up ("^M3"). Returns buf. */
char *interval_name(int steps, uint8_t edo, char *buf, size_t size);

/* ---- chords: the same ideas, note by note ------------------------- */

chord chord_transpose(chord c, int steps);                   /* every note + steps */
chord chord_turn(chord c, int spots, wheel w);              /* every note turned  */
chord chord_mirror(chord c, note a, note b);                /* every note mirrored, re-sorted */

/* Inversions: 1 = first (the lowest note goes up an octave), 2 = second,
 * ...; negative takes the top note down instead. */
chord chord_inversion(chord c, int k);

/* Is the note's pitch class in the chord (any octave)? */
bool  chord_has(const chord *c, note n);

/* Pitch classes the two chords share (C and Am share 2: C, E). */
int   chord_common(const chord *a, const chord *b);

/* Voice-leading distance: the least total movement, in spots of the
 * wheel, that turns one chord's pitch classes into the other's (every note
 * goes somewhere, every target is reached; octaves ignored). C -> Am is
 * 2 (G up a whole tone), C -> G is 3, C -> F# is 6 on the chromatic wheel.
 * A chord in another tuning is converted to a's first. -1 if one is empty. */
int   chord_distance(const chord *a, const chord *b, wheel w);

/* `to`, voiced as close as possible to `from`: every voice of `from` moves
 * the shortest way to a note of `to` and every note of `to` is played.
 * chord_lead(C major, F major) keeps C and moves E->F, G->A. */
chord chord_lead(chord from, chord to);

/* The neo-Riemannian moves on a major or minor triad (anything else comes
 * back unchanged). Each moves one note, the least it can:
 *   P (parallel)      C  <-> Cm    the third, by a chromatic semitone
 *   L (leading tone)  C  <-> Em    C down a semitone to B
 *   R (relative)      C  <-> Am    G up a whole tone to A
 * Compose them: chord_L(chord_P(c)). Work in every tuning. */
chord chord_P(chord c);
chord chord_L(chord c);
chord chord_R(chord c);

/* ---- scales -------------------------------------------------------- */

/* Is the note's pitch class in the scale (any octave)? */
bool  scale_has(const scale *s, note n);

/* The nearest note of the scale (ties go up). snap(C#4, C major) = D4. */
note  note_snap(note n, const scale *s);

/* ---- chord qualities ----------------------------------------------- */

/* Change a chord's quality, keeping its root, voicing, seventh and
 * extensions: the third (and for aug/dim the fifth) move, each in its own
 * octave, spelled on the chain of fifths of the chord's tuning (31-EDO's
 * major third stays its pure-ish 10 steps). A chord without a third or a
 * fifth gets one. C -> to_minor -> Cm; Cm7 -> to_dim -> Cm7b5; C7 ->
 * to_sus4 -> C7sus4; Am -> to_aug -> A+. */
chord chord_to_major(chord c);
chord chord_to_minor(chord c);
chord chord_to_sus2(chord c);
chord chord_to_sus4(chord c);
chord chord_to_aug(chord c);
chord chord_to_dim(chord c);

/* A shimmer voicing: the bass, the rest of the chord spread open over the
 * octave and a half above it, and the bass's 3rd and 4th harmonics on top
 * (an octave and a fifth, two octaves up). Bright and ringing, like a
 * shimmer reverb's octaves; lovely with fx_shimmer(). */
chord chord_shimmer(chord c);

/* ---- just intonation and microtonal chords -------------------------- */

/* Nearest step of a tuning to a frequency ratio (3/2 -> 7 in 12-EDO, 18
 * in 31), and how far off it is in cents (12-EDO's 5/4: +13.7; 31-EDO's:
 * +0.8). A tuning suits a chord when its ratios' errors are small. */
int    ratio_steps(int num, int den, uint8_t edo);
double ratio_error(int num, int den, uint8_t edo);

/* A chord from frequency ratios above root: chord_just(C4, "4:5:6:7", 31)
 * is the harmonic seventh in 31-EDO. Up to CHORD_MAX ratios. */
chord chord_just(note root, const char *ratios, uint8_t edo);

/* Microtonal chords by name, root in octave 4: micro_chord("C harm7", 31).
 *   harm7 harm9 harm11 harm13 (otonal): the harmonic series, 4:5:6:7...
 *   utonal: 1/4:1/5:1/6:1/7, the harmonic seventh upside down
 *   subminor (6:7:9) subminor7, supermajor (14:18:21), neutral (18:22:27)
 *   neutral7, septimal_dim (5:6:7), undecimal (8:11:12)
 *   just (4:5:6) just_minor (10:12:15) just_maj7 just_m7 just_sus2 just_sus4
 * Pick a tuning that has the ratios: 7ths want 31, 22, 41, 53 or 72-EDO;
 * 11ths and neutral thirds want 24, 22, 41 or 72; 5-limit wants 31, 53, 72.
 * An unknown name gives an empty chord and the list on stderr. */
chord micro_chord(const char *name, uint8_t edo);

/* The chord rebuilt as one of micro_chord()'s kinds on its own root, in
 * its own tuning (and its root's octave): chord_to_micro(c, "harm7").
 * The prelude has a to_<kind>() for each: to_harm9, to_neutral, to_utonal... */
chord chord_to_micro(chord c, const char *kind);

/* Walks on the Tonnetz. A move string:
 *   chords: P L R (neo-Riemannian), S (slide, C->C#m), N (C->Fm), H (C->Abm)
 *   notes:  5 (a fifth), M (a major third), m (a minor third)
 *   "3R" repeats, "(PL)" groups, "-x" goes backwards, spaces are ignored.
 * Chord moves act on the major or minor triad in the chord (extensions
 * ride along) and move only the voices that must, so walks never climb;
 * notes stay within half an octave of where they started.
 * With a key, a chord is first put in the key's tuning; safe walks stay in
 * the key (a chord move that would leave it goes to the key's chord nearest
 * to where it was heading, never staying put; a note snaps to the key).
 * stepped: stop after `steps` moves of the string repeated round
 * (negative: backwards), which is the pass-by-pass form for loop(). */
chord chord_walk(chord c, const char *moves);
chord chord_walk_ex(chord c, const char *moves, const scale *key, bool safe, int steps, bool stepped);
note  note_walk(note n, const char *moves, uint8_t edo);
note  note_walk_ex(note n, const char *moves, uint8_t edo, const scale *key, bool safe, int steps, bool stepped);
