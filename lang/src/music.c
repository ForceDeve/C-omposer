/*
 * music.c — behaviour of the runtime music types (see music.h).
 */
#include "cm7math.h"
#include "music.h"

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/*  note                                                               */
/* ------------------------------------------------------------------ */

static const char *const pc_names[12] = {
    "C", "C#", "D", "Eb", "E", "F", "F#", "G", "Ab", "A", "Bb", "B"
};

const char *pitch_class_name(uint8_t pc) { return pc_names[pc % 12]; }

double note_freq(note n)
{
    return 440.0 * cm7_pow(2.0, ((int)n - 69) / 12.0);
}

char *note_name(note n, char *buf, size_t size)
{
    snprintf(buf, size, "%s%d", pc_names[note_pitch_class(n)], note_octave(n));
    return buf;
}

/* ------------------------------------------------------------------ */
/*  tuning (EDO)                                                       */
/* ------------------------------------------------------------------ */

static int mod(int a, int n) { int r = a % n; return r < 0 ? r + n : r; }
static int floor_div(int a, int n) { return (a - mod(a, n)) / n; }

note edo_c4(uint8_t edo)
{
    int e = edo_of(edo);
    return (note)(e == 12 ? 60 : e * (128 / e));
}

double edo_c4_freq(void) { return 440.0 * cm7_pow(2.0, -9.0 / 12.0); }

int edo_fifth(uint8_t edo)
{
    int e = edo_of(edo);
    return (int)(e * 0.58496250072115618 + 0.5);   /* log2(3/2) */
}

int edo_chromatic(uint8_t edo)
{
    return 7 * edo_fifth(edo) - 4 * edo_of(edo);
}

double edo_cents(int steps, uint8_t edo) { return steps * 1200.0 / edo_of(edo); }

/* Steps above C (same octave) of the natural letter that a chain-of-fifths
 * position belongs to, and how many sharps (+) / flats (-) it carries. */
static void split_fifths(int fifths, int *letter_fifths, int *accidentals)
{
    *letter_fifths = mod(fifths + 1, 7) - 1;          /* F=-1, C=0 .. B=5 */
    *accidentals = (fifths - *letter_fifths) / 7;
}

note edo_note(uint8_t edo, int fifths, int octave)
{
    int e = edo_of(edo), lf, acc;
    split_fifths(fifths, &lf, &acc);
    int letter = mod(lf * edo_fifth(edo), e);
    return (note)(edo_c4(edo) + (octave - 4) * e + letter + acc * edo_chromatic(edo));
}

double note_freq_edo(note n, uint8_t edo)
{
    return edo_c4_freq() * cm7_pow(2.0, ((int)n - edo_c4(edo)) / (double)edo_of(edo));
}

/* Chain-of-fifths position spelling pitch class pc (steps above C), with
 * at most two sharps/flats; fewest fifths from C wins. -100 = none. */
static int spell(int pc, uint8_t edo)
{
    int e = edo_of(edo), f = edo_fifth(edo);
    for (int d = 0; d <= 19; d++) {
        for (int sign = 1; sign >= -1; sign -= 2) {
            int k = d * sign, lf, acc;
            split_fifths(k, &lf, &acc);
            if (acc >= -2 && acc <= 2 && mod(k * f, e) == pc)
                return k;
            if (d == 0) break;
        }
    }
    return -100;
}

char *note_name_edo(note n, uint8_t edo, char *buf, size_t size)
{
    int e = edo_of(edo);
    if (e == 12)
        return note_name(n, buf, size);

    int rel = (int)n - edo_c4(edo);
    int pc = mod(rel, e);

    /* on the chain of fifths, or the nearest spelled note plus ups/downs */
    int k = spell(pc, edo), ups = 0;
    for (int d = 1; k == -100 && d <= e / 2; d++) {
        if ((k = spell(mod(pc - d, e), edo)) != -100) ups = d;
        else if ((k = spell(mod(pc + d, e), edo)) != -100) ups = -d;
    }
    if (k == -100) {                                   /* degenerate tuning */
        snprintf(buf, size, "%d", n);
        return buf;
    }

    int lf, acc;
    split_fifths(k, &lf, &acc);
    int base = edo_note(edo, k, 4) - edo_c4(edo) + ups;   /* offset of the spelling in octave 4 */
    int octave = 4 + floor_div(rel - base, e);

    char marks[16] = "";
    size_t m = 0;
    for (int i = 0; i < (acc > 0 ? acc : -acc) && m < 4; i++) marks[m++] = acc > 0 ? '#' : 'b';
    for (int i = 0; i < (ups > 0 ? ups : -ups) && m < 12; i++) marks[m++] = ups > 0 ? '^' : 'v';
    marks[m] = '\0';
    snprintf(buf, size, "%c%s%d", "FCGDAEB"[lf + 1], marks, octave);
    return buf;
}

/* ------------------------------------------------------------------ */
/*  scale                                                              */
/* ------------------------------------------------------------------ */

/* Each degree is spelled as a chain-of-fifths position (C=0, G=1, F=-1),
 * so the same scale lands correctly in any tuning: E is 4 fifths up,
 * which is 4 semitones in 12-EDO and 10 steps in 31-EDO. */
typedef struct {
    const char  *name;
    uint8_t      size;
    const int8_t fifths[12];
} scale_def;

static const scale_def scale_defs[SCALE_KIND_COUNT] = {
    /*                                         C  D  E  F  G  A  B           */
    [SCALE_MAJOR]          = { "major",          7, {0, 2, 4, -1, 1, 3, 5} },
    [SCALE_HARMONIC_MINOR] = { "harmonic minor", 7, {0, 2, -3, -1, 1, -4, 5} },
    [SCALE_MELODIC_MINOR]  = { "melodic minor",  7, {0, 2, -3, -1, 1, 3, 5} },
    [SCALE_PENTATONIC]     = { "pentatonic",     5, {0, 2, 4, 1, 3} },
    [SCALE_BLUES]          = { "blues",          6, {0, -3, -1, 6, 1, -2} },
    [SCALE_WHOLE_TONE]     = { "whole tone",     6, {0, 2, 4, 6, 8, 10} },
    [SCALE_CHROMATIC]      = { "chromatic",     12, {0, 7, 2, -3, 4, -1, 6, 1, -4, 3, -2, 5} },
    [SCALE_EDO_ALL]        = { "all steps",      0, {0} },     /* size = edo */
};

static const scale_def *def_of(const scale *s)
{
    return &scale_defs[s->kind < SCALE_KIND_COUNT ? s->kind : SCALE_CHROMATIC];
}

uint8_t scale_size(const scale *s)
{
    const scale_def *d = def_of(s);
    return d->size ? d->size : edo_of(s->edo);
}

void mode_next(scale *s) { s->mode = (uint8_t)((s->mode + 1) % scale_size(s)); }

void mode_prev(scale *s)
{
    uint8_t n = scale_size(s);
    s->mode = (uint8_t)((s->mode % n + n - 1) % n);
}

note scale_degree(const scale *s, int degree)
{
    const scale_def *d = def_of(s);
    int n = scale_size(s), e = edo_of(s->edo);
    int octave = floor_div(degree, n);
    int index = degree - octave * n;            /* 0 .. n-1 */
    int offset;
    if (!d->size) {
        offset = index;                         /* every step of the tuning */
    } else {
        int m = s->mode % n;
        int k = d->fifths[(m + index) % n] - d->fifths[m];
        offset = mod(k * edo_fifth(s->edo), e);
    }
    return (note)(s->root + e * octave + offset);
}

const char *scale_mode_name(const scale *s, char *buf, size_t size)
{
    static const char *const church[7] = {
        "ionian (major)", "dorian", "phrygian", "lydian",
        "mixolydian", "aeolian (minor)", "locrian"
    };
    const scale_def *d = def_of(s);
    uint8_t m = s->mode % scale_size(s);
    const char *special = NULL;
    int e = edo_of(s->edo);
    char tuning[16] = "";
    if (e != 12) snprintf(tuning, sizeof tuning, " (%d-EDO)", e);

    if (d == &scale_defs[SCALE_MAJOR])                     special = church[m];
    else if (d == &scale_defs[SCALE_PENTATONIC] && m == 4) special = "minor pentatonic";
    else if (d == &scale_defs[SCALE_HARMONIC_MINOR] && m == 4) special = "phrygian dominant";
    else if (d == &scale_defs[SCALE_MELODIC_MINOR] && m == 3)  special = "lydian dominant";
    else if (d == &scale_defs[SCALE_MELODIC_MINOR] && m == 6)  special = "altered";

    if (!d->size)      snprintf(buf, size, "%d-EDO all steps", e);
    else if (special)  snprintf(buf, size, "%s%s", special, tuning);
    else if (m == 0)   snprintf(buf, size, "%s%s", d->name, tuning);
    else               snprintf(buf, size, "%s mode %d%s", d->name, m + 1, tuning);
    return buf;
}

/* ------------------------------------------------------------------ */
/*  chord analysis                                                     */
/* ------------------------------------------------------------------ */

/* Extra bit beyond the public EXT_* ones: a b7 next to a maj7. */
#define EXT_ADD_FLAT7 (1 << 7)

/* A chord note as the nearest 12-tone MIDI pitch (identity in 12-EDO). */
static int as_12(const chord *c, int i)
{
    int e = edo_of(c->edo);
    if (e == 12) return c->notes[i];
    return 60 + (int)lround(((int)c->notes[i] - edo_c4(c->edo)) * 12.0 / e);
}

static uint16_t pc_mask(const chord *c)
{
    uint16_t m = 0;
    for (int i = 0; i < c->count && i < CHORD_MAX; i++)
        m |= (uint16_t)(1u << mod(as_12(c, i), 12));
    return m;
}

/* Rotate a 12-bit pitch-class mask so `root` becomes bit 0. */
static uint16_t rotate_to(uint16_t m, int root)
{
    return (uint16_t)(((m >> root) | (m << (12 - root))) & 0xFFF);
}

#define HAS(rel, i) (((rel) >> (i)) & 1)

/* Read the intervals above one candidate root. Returns how "strange" the
 * reading is: lower = more conventional. Every interval present ends up
 * as the third, fifth, seventh or an extension, so nothing is dropped. */
static int read_intervals(uint16_t rel, chord_info *ci, uint16_t *triad, uint16_t *seventh)
{
    uint16_t used = 1;  /* the root */
    int cost = 0;

    /* third */
    if      (HAS(rel, 4)) { ci->third = THIRD_MAJOR; used |= 1 << 4; }
    else if (HAS(rel, 3)) { ci->third = THIRD_MINOR; used |= 1 << 3; }
    else if (HAS(rel, 5)) { ci->third = THIRD_SUS4;  used |= 1 << 5; cost += 2; }
    else if (HAS(rel, 2)) { ci->third = THIRD_SUS2;  used |= 1 << 2; cost += 2; }
    else                  { ci->third = THIRD_NONE; }

    /* fifth */
    if (HAS(rel, 7)) {
        ci->fifth = FIFTH_PERFECT; used |= 1 << 7;
    } else if (HAS(rel, 6)) {
        ci->fifth = FIFTH_FLAT; used |= 1 << 6;
        cost += ci->third == THIRD_MINOR ? 0 : 2;          /* dim is normal */
    } else if (HAS(rel, 8) && ci->third != THIRD_MINOR) {
        ci->fifth = FIFTH_SHARP; used |= 1 << 8;
        cost += ci->third == THIRD_MAJOR ? 1 : 2;          /* aug */
    } else {
        ci->fifth = FIFTH_NONE; cost += 1;
    }

    *triad = used;

    /* seventh (or sixth) */
    if      (HAS(rel, 11)) { ci->seventh = SEVENTH_MAJOR; used |= 1 << 11; }
    else if (HAS(rel, 10)) { ci->seventh = SEVENTH_MINOR; used |= 1 << 10; }
    else if (HAS(rel, 9)) {
        used |= 1 << 9;
        if (ci->third == THIRD_MINOR && ci->fifth == FIFTH_FLAT)
            ci->seventh = SEVENTH_DIM;
        else { ci->seventh = SEVENTH_SIXTH; cost += 1; }
    } else {
        ci->seventh = SEVENTH_NONE;
    }

    *seventh = used & (uint16_t)~*triad;

    /* whatever is left is an extension */
    static const struct { uint8_t interval, bit, cost; } exts[] = {
        { 1, EXT_FLAT9, 3 }, { 2, EXT_9, 1 }, { 3, EXT_SHARP9, 3 },
        { 5, EXT_11, 2 }, { 6, EXT_SHARP11, 2 },
        { 8, EXT_FLAT13, 3 }, { 9, EXT_13, 2 }, { 10, EXT_ADD_FLAT7, 4 },
    };
    ci->extensions = 0;
    for (size_t i = 0; i < sizeof exts / sizeof exts[0]; i++) {
        if (HAS(rel, exts[i].interval) && !HAS(used, exts[i].interval)) {
            ci->extensions |= exts[i].bit;
            cost += exts[i].cost;
        }
    }

    /* A bare third-less fifth is a power chord, not a missing third. */
    if (ci->third == THIRD_NONE)
        cost += (ci->fifth == FIFTH_PERFECT && ci->seventh == SEVENTH_NONE
                 && ci->extensions == 0) ? 0 : 3;
    return cost;
}

int chord_analyze(const chord *c, chord_info *out)
{
    uint16_t mask = pc_mask(c);
    if (!mask)
        return -1;

    int low = 1 << 30;
    for (int i = 0; i < c->count && i < CHORD_MAX; i++)
        if (as_12(c, i) < low) low = as_12(c, i);
    uint8_t bass = (uint8_t)mod(low, 12);

    int best_cost = 1 << 30;
    for (int r = 0; r < 12; r++) {
        if (!(mask >> r & 1))
            continue;
        chord_info ci = { .root = (uint8_t)r, .bass = bass };
        uint16_t triad, seventh;
        int cost = read_intervals(rotate_to(mask, r), &ci, &triad, &seventh);
        /* Inversions are less likely, and a bass on the 7th or on a
         * tension (C7b9 read as Bbdim7/C) is less likely still. */
        int bass_iv = (bass - r + 12) % 12;
        if (bass_iv != 0)
            cost += (triad >> bass_iv & 1) ? 1 : (seventh >> bass_iv & 1) ? 2 : 4;
        /* strictly better wins; on a tie the bass as root wins */
        if (cost < best_cost || (cost == best_cost && r == bass)) {
            best_cost = cost;
            *out = ci;
        }
    }
    return 0;
}

uint8_t chord_root(const chord *c)
{
    chord_info ci;
    return chord_analyze(c, &ci) == 0 ? ci.root : 0;
}

/* ------------------------------------------------------------------ */
/*  chord naming                                                       */
/* ------------------------------------------------------------------ */

typedef struct { char *buf; size_t size, len; } sbuf;

static void put(sbuf *b, const char *s)
{
    int n = snprintf(b->buf + b->len, b->len < b->size ? b->size - b->len : 0, "%s", s);
    if (n > 0) b->len += (size_t)n;
    if (b->len >= b->size) b->len = b->size ? b->size - 1 : 0;
}

char *chord_name(const chord *c, char *buf, size_t size)
{
    if (!size) return buf;
    buf[0] = '\0';
    chord_info ci;
    if (chord_analyze(c, &ci) != 0)
        return buf;

    sbuf b = { buf, size, 0 };
    put(&b, pitch_class_name(ci.root));

    uint16_t mask = pc_mask(c);
    if ((mask & (mask - 1)) == 0)            /* a single pitch class */
        return buf;

    const char *alts[8];
    int n_alts = 0;
    uint8_t ext = ci.extensions;
    bool has7 = ci.seventh == SEVENTH_MAJOR || ci.seventh == SEVENTH_MINOR;

    /* Power chord: root + fifth only. */
    if (ci.third == THIRD_NONE && ci.fifth == FIFTH_PERFECT
        && ci.seventh == SEVENTH_NONE && ext == 0) {
        put(&b, "5");
        return buf;
    }

    /* In a 7th chord the highest natural extension replaces the 7:
     * C7 + 9 = C9, + 13 = C13. Naturals below it are implied. */
    char num[4] = "7";
    if (has7) {
        if      (ext & EXT_13) strcpy(num, "13");
        else if (ext & EXT_11) strcpy(num, "11");
        else if (ext & EXT_9)  strcpy(num, "9");
        ext &= (uint8_t)~(EXT_9 | EXT_11 | EXT_13);
    }

    bool diminished = ci.third == THIRD_MINOR && ci.fifth == FIFTH_FLAT;

    if (diminished) {
        switch (ci.seventh) {
        case SEVENTH_DIM:   put(&b, "dim7"); break;
        case SEVENTH_MINOR: put(&b, "m"); put(&b, num); put(&b, "b5"); break;
        case SEVENTH_MAJOR: put(&b, "dim(maj"); put(&b, num); put(&b, ")"); break;
        default:            put(&b, "dim"); break;
        }
    } else {
        if (ci.third == THIRD_MINOR)
            put(&b, "m");
        bool aug = ci.third == THIRD_MAJOR && ci.fifth == FIFTH_SHARP
                   && ci.seventh == SEVENTH_NONE;
        if (aug)
            put(&b, "aug");

        switch (ci.seventh) {
        case SEVENTH_MAJOR:
            if (ci.third == THIRD_MINOR) { put(&b, "(maj"); put(&b, num); put(&b, ")"); }
            else                         { put(&b, "maj"); put(&b, num); }
            break;
        case SEVENTH_MINOR: put(&b, num); break;
        case SEVENTH_SIXTH:
            put(&b, (ext & EXT_9) ? "6/9" : "6");
            ext &= (uint8_t)~EXT_9;
            break;
        default: break;
        }

        if (ci.third == THIRD_SUS4) put(&b, "sus4");
        if (ci.third == THIRD_SUS2) put(&b, "sus2");

        if (ci.fifth == FIFTH_FLAT)             alts[n_alts++] = "b5";
        if (ci.fifth == FIFTH_SHARP && !aug)    alts[n_alts++] = "#5";
        if (ci.third == THIRD_NONE)             alts[n_alts++] = "no3";
    }

    /* Natural extensions without a 7th are "add" tones. */
    if (ext & EXT_9)  put(&b, "add9");
    if (ext & EXT_11) put(&b, "add11");
    if (ext & EXT_13) put(&b, "add13");

    if (ext & EXT_FLAT9)     alts[n_alts++] = "b9";
    if (ext & EXT_SHARP9)    alts[n_alts++] = "#9";
    if (ext & EXT_SHARP11)   alts[n_alts++] = "#11";
    if (ext & EXT_FLAT13)    alts[n_alts++] = "b13";
    if (ext & EXT_ADD_FLAT7) alts[n_alts++] = "add b7";

    if (n_alts) {
        put(&b, "(");
        for (int i = 0; i < n_alts; i++) {
            if (i) put(&b, ",");
            put(&b, alts[i]);
        }
        put(&b, ")");
    }

    if (ci.bass != ci.root) {
        put(&b, "/");
        put(&b, pitch_class_name(ci.bass));
    }
    return buf;
}

/* ------------------------------------------------------------------ */
/*  chord building                                                     */
/* ------------------------------------------------------------------ */

void chord_add(chord *c, note n)
{
    if (c->count < CHORD_MAX)
        c->notes[c->count++] = n;
}

chord chord_from_scale(const scale *s, int degree, int size)
{
    chord c = { .edo = s->edo };
    if (size < 1) size = 1;
    if (size > CHORD_MAX) size = CHORD_MAX;
    for (int i = 0; i < size; i++)
        chord_add(&c, scale_degree(s, degree + 2 * i));
    return c;
}

/* ------------------------------------------------------------------ */
/*  chords from names, between tunings                                 */
/* ------------------------------------------------------------------ */

/* Intervals as chain-of-fifths positions above the root (C = 0): they
 * become the right number of steps in any tuning. */
enum {
    IV_b9 = -5, IV_9 = 2, IV_s9 = 9,  IV_m3 = -3, IV_M3 = 4, IV_4 = -1, IV_s11 = 6,
    IV_b5 = -6, IV_5 = 1, IV_s5 = 8,  IV_b13 = -4, IV_6 = 3, IV_bb7 = -9, IV_b7 = -2,
    IV_M7 = 5,  IV_NONE = 100,
};

/* What a chord symbol asks for. Extensions sit an octave up. */
typedef struct {
    int  third, fifth, seventh;   /* IV_* or IV_NONE */
    bool sixth;
    bool ext[3][3];               /* [9, 11, 13][flat, natural, sharp] */
    int  add[4], n_add;           /* "add" tones in the first octave */
} chord_spec;

/* A note name at s: letter + accidentals -> chain-of-fifths position. */
static int read_note_name(const char **s, int *fifths)
{
    static const char letters[] = "FCGDAEB";
    const char *l = strchr(letters, toupper((unsigned char)**s));
    if (!**s || !l) return -1;
    int f = (int)(l - letters) - 1;
    (*s)++;
    for (;;) {
        if (**s == '#')                         { f += 7;  (*s)++; }
        else if (**s == 'x')                    { f += 14; (*s)++; }
        else if (**s == 'b')                    { f -= 7;  (*s)++; }
        else if (!strncmp(*s, "♯", 3))     { f += 7;  *s += 3; }   /* ♯ */
        else if (!strncmp(*s, "♭", 3))     { f -= 7;  *s += 3; }   /* ♭ */
        else break;
    }
    *fifths = f;
    return 0;
}

static bool eat(const char **s, const char *word)
{
    size_t n = strlen(word);
    if (strncmp(*s, word, n)) return false;
    *s += n;
    return true;
}

/* A seventh-chord number: 7, 9, 11, 13 (and the naturals below it). */
static void set_number(chord_spec *sp, int num, int seventh)
{
    sp->seventh = seventh;
    if (num >= 9)  sp->ext[0][1] = true;
    if (num == 11) sp->ext[1][1] = true;
    if (num >= 13) sp->ext[2][1] = true;    /* 13 skips the 11, as players do */
}

static int read_int(const char **s)
{
    int v = 0;
    while (isdigit((unsigned char)**s)) v = v * 10 + (*(*s)++ - '0');
    return v;
}

/* b9 #11 b13 ... : an alteration replaces the natural tone. */
static bool read_alteration(const char **s, chord_spec *sp)
{
    const char *p = *s;
    int acc = 0;
    if (*p == 'b' || *p == '-') { acc = -1; p++; }
    else if (*p == '#' || *p == '+') { acc = 1; p++; }
    if (!acc || !isdigit((unsigned char)*p)) return false;
    int deg = read_int(&p);
    switch (deg) {
    case 5:  sp->fifth = acc < 0 ? IV_b5 : IV_s5; break;
    case 9:  sp->ext[0][1] = false; sp->ext[0][acc < 0 ? 0 : 2] = true; break;
    case 11: if (acc < 0) return false; sp->ext[1][1] = false; sp->ext[1][2] = true; break;
    case 13: if (acc > 0) return false; sp->ext[2][1] = false; sp->ext[2][0] = true; break;
    default: return false;
    }
    *s = p;
    return true;
}

/* add9 add11 add13 add2 add4 add6 add b7 ... */
static bool read_add(const char **s, chord_spec *sp)
{
    const char *p = *s;
    while (*p == ' ') p++;
    int acc = 0;
    if (*p == 'b') { acc = -1; p++; } else if (*p == '#') { acc = 1; p++; }
    if (!isdigit((unsigned char)*p)) return false;
    int deg = read_int(&p);
    switch (deg) {
    case 2:  sp->add[sp->n_add++] = acc < 0 ? IV_b9 : acc > 0 ? IV_s9 : IV_9; break;
    case 4:  sp->add[sp->n_add++] = acc > 0 ? IV_s11 : IV_4; break;
    case 6:  sp->sixth = true; break;
    case 7:  sp->add[sp->n_add++] = acc < 0 ? IV_b7 : IV_M7; break;
    case 9:  sp->ext[0][acc + 1] = true; break;
    case 11: sp->ext[1][acc > 0 ? 2 : 1] = true; break;
    case 13: sp->ext[2][acc < 0 ? 0 : 1] = true; break;
    default: return false;
    }
    if (sp->n_add > 3) sp->n_add = 3;
    *s = p;
    return true;
}

/* The quality part of a symbol (after the root, before any /bass). */
static int read_quality(const char **s, chord_spec *sp)
{
    const char *p = *s;
    bool first = true;
    while (*p && *p != '/') {
        if (*p == '(' || *p == ')' || *p == ',' || *p == ' ') { p++; continue; }
        if (eat(&p, "maj") || eat(&p, "Maj") || eat(&p, "Δ") || eat(&p, "M")) {
            int num = isdigit((unsigned char)*p) ? read_int(&p) : 0;     /* "maj" alone = major */
            if (num) {
                if (num != 7 && num != 9 && num != 11 && num != 13) return -1;
                set_number(sp, num, IV_M7);
            }
        } else if (eat(&p, "dim7") || eat(&p, "°7")) {
            sp->third = IV_m3; sp->fifth = IV_b5; sp->seventh = IV_bb7;
        } else if (eat(&p, "dim") || eat(&p, "°")) {
            sp->third = IV_m3; sp->fifth = IV_b5;
        } else if (eat(&p, "ø")) {                                   /* ø, ø7 */
            sp->third = IV_m3; sp->fifth = IV_b5; sp->seventh = IV_b7;
            if (*p == '7') p++;
        } else if (eat(&p, "aug") || (first && eat(&p, "+"))) {
            sp->fifth = IV_s5;
        } else if (eat(&p, "min") || (first && (eat(&p, "m") || eat(&p, "-")))) {
            sp->third = IV_m3;
        } else if (eat(&p, "sus2")) {
            sp->third = IV_9;
        } else if (eat(&p, "sus4") || eat(&p, "sus")) {
            sp->third = IV_4;
        } else if (eat(&p, "add")) {
            if (!read_add(&p, sp)) return -1;
        } else if (eat(&p, "no3")) {
            sp->third = IV_NONE;
        } else if (eat(&p, "no5")) {
            sp->fifth = IV_NONE;
        } else if (eat(&p, "6/9") || eat(&p, "69")) {
            sp->sixth = true; sp->ext[0][1] = true;
        } else if (read_alteration(&p, sp)) {
            /* done */
        } else if (isdigit((unsigned char)*p)) {
            int num = read_int(&p);
            if (num == 5 && first)  { sp->third = IV_NONE; }               /* power chord */
            else if (num == 6)      { sp->sixth = true; }
            else if (num == 7 || num == 9 || num == 11 || num == 13)
                set_number(sp, num, sp->seventh == IV_NONE ? IV_b7 : sp->seventh);
            else return -1;
        } else {
            return -1;
        }
        first = false;
    }
    *s = p;
    return 0;
}

typedef struct { int fifths, octave; } spelled;

static int spelled_steps(spelled t, uint8_t edo)
{
    int e = edo_of(edo);
    return mod(t.fifths * edo_fifth(edo), e) + t.octave * e;
}

static int by_steps_edo;   /* (qsort has no context argument) */
static int compare_steps(const void *a, const void *b)
{
    return spelled_steps(*(const spelled *)a, (uint8_t)by_steps_edo)
         - spelled_steps(*(const spelled *)b, (uint8_t)by_steps_edo);
}

chord chord_make(const char *name, uint8_t edo)
{
    chord c = { .edo = edo };
    const char *s = name ? name : "";
    while (*s == ' ') s++;
    int root;
    chord_spec sp = { .third = IV_M3, .fifth = IV_5, .seventh = IV_NONE };
    int bass = IV_NONE;
    if (read_note_name(&s, &root) != 0 || read_quality(&s, &sp) != 0
        || (*s == '/' && (s++, read_note_name(&s, &bass) != 0)) || *s) {
        fprintf(stderr, "make_chord: can't read \"%s\"%s%s%s\n", name ? name : "(null)",
                *s ? " (at \"" : "", *s ? s : "", *s ? "\")" : "");
        return c;
    }

    /* the tones above the root, spelled, extensions an octave up */
    spelled t[16];
    int n = 0;
    t[n++] = (spelled){ 0, 0 };
    if (sp.third != IV_NONE)   t[n++] = (spelled){ sp.third, 0 };
    if (sp.fifth != IV_NONE)   t[n++] = (spelled){ sp.fifth, 0 };
    if (sp.sixth)              t[n++] = (spelled){ IV_6, 0 };
    if (sp.seventh != IV_NONE) t[n++] = (spelled){ sp.seventh, 0 };
    for (int i = 0; i < sp.n_add; i++) t[n++] = (spelled){ sp.add[i], 0 };
    static const int ext_fifths[3][3] = {
        { IV_b9, IV_9, IV_s9 }, { IV_NONE, IV_4, IV_s11 }, { IV_b13, IV_6, IV_NONE } };
    for (int d = 0; d < 3; d++)
        for (int a = 0; a < 3; a++)
            if (sp.ext[d][a] && ext_fifths[d][a] != IV_NONE) t[n++] = (spelled){ ext_fifths[d][a], 1 };

    /* too many for one chord: the fifth is the first to go, as in voicings */
    if (n + (bass != IV_NONE) > CHORD_MAX)
        for (int i = 1; i < n; i++)
            if (t[i].fifths == IV_5 && t[i].octave == 0) { t[i] = t[--n]; break; }
    by_steps_edo = edo;
    qsort(t, (size_t)n, sizeof *t, compare_steps);

    int e = edo_of(edo);
    note r = edo_note(edo, root, 4);
    if (bass != IV_NONE) {
        int b = mod((bass - root) * edo_fifth(edo), e);   /* steps above the root's pitch class */
        if (b != 0) {
            chord_add(&c, (note)(r + b - e));
            for (int i = 0; i < n; i++)                    /* the bass isn't doubled above */
                if (mod(spelled_steps(t[i], edo), e) == b) { memmove(&t[i], &t[i + 1], (size_t)(n - i - 1) * sizeof *t); n--; i--; }
        }
    }
    for (int i = 0; i < n && c.count < CHORD_MAX; i++)
        chord_add(&c, (note)(r + spelled_steps(t[i], edo)));
    return c;
}

/* How a 12-tone interval above the root is spelled in this chord. */
static int interval_fifths(int semis, const chord_info *ci)
{
    switch (semis) {
    case 0:  return 0;
    case 1:  return IV_b9;
    case 2:  return IV_9;
    case 3:  return ci->third == THIRD_MAJOR ? IV_s9 : IV_m3;
    case 4:  return IV_M3;
    case 5:  return IV_4;
    case 6:  return ci->fifth == FIFTH_FLAT ? IV_b5 : IV_s11;
    case 7:  return IV_5;
    case 8:  return ci->fifth == FIFTH_SHARP ? IV_s5 : IV_b13;
    case 9:  return ci->seventh == SEVENTH_DIM ? IV_bb7 : IV_6;
    case 10: return IV_b7;
    default: return IV_M7;
    }
}

chord chord_to_edo(chord c, uint8_t edo)
{
    int src = edo_of(c.edo), dst = edo_of(edo);
    chord out = { .edo = edo };
    if (src == dst) { out = c; out.edo = edo; return out; }

    chord_info ci;
    bool from_12 = src == 12 && chord_analyze(&c, &ci) == 0;
    int intervals[CHORD_MAX], root_f = 0;
    if (from_12) {
        for (int i = 0; i < c.count && i < CHORD_MAX; i++)
            intervals[i] = interval_fifths(mod(c.notes[i] - ci.root, 12), &ci);
        /* spell the root (C# or Db?) so the whole chord needs the fewest
         * sharps and flats: Db major is Db F Ab, C# minor is C# E G# */
        static const int8_t pc_fifths[12] = { 0, -5, 2, -3, 4, -1, 6, 1, -4, 3, -2, 5 };
        int best = 1 << 30;
        for (int cand = pc_fifths[ci.root] - 12; cand <= pc_fifths[ci.root] + 12; cand += 12) {
            int cost, lf, acc;
            split_fifths(cand, &lf, &acc);
            cost = 2 * (acc < 0 ? -acc : acc);              /* a plain root wins ties (Cdim7, not B#dim7) */
            for (int i = 0; i < c.count && i < CHORD_MAX; i++) {
                split_fifths(cand + intervals[i], &lf, &acc);
                cost += acc < 0 ? -acc : acc;
            }
            if (cost < best || (cost == best && abs(cand) < abs(root_f))) { best = cost; root_f = cand; }
        }
    }

    for (int i = 0; i < c.count && i < CHORD_MAX; i++) {
        int n = c.notes[i], rel = n - edo_c4(c.edo), f;
        if (from_12) f = root_f + intervals[i];
        else         f = spell(mod(rel, src), c.edo);
        if (f == -100) {                                   /* off the chain: nearest pitch */
            chord_add(&out, (note)(edo_c4(edo) + lround(rel * (double)dst / src)));
            continue;
        }
        int base = edo_note(c.edo, f, 4) - edo_c4(c.edo);  /* where that spelling sits in octave 4 */
        int octave = 4 + floor_div(rel - base, src);
        chord_add(&out, edo_note(edo, f, octave));
    }
    return out;
}

chord chord_octave(chord c, int octaves)
{
    for (int i = 0; i < c.count && i < CHORD_MAX; i++)
        c.notes[i] = (note)(c.notes[i] + octaves * edo_of(c.edo));
    return c;
}

/* ------------------------------------------------------------------ */
/*  just intonation: chords from frequency ratios                      */
/* ------------------------------------------------------------------ */

int ratio_steps(int num, int den, uint8_t edo)
{
    if (num <= 0 || den <= 0) return 0;
    return (int)lround(edo_of(edo) * cm7_log2((double)num / den));
}

double ratio_error(int num, int den, uint8_t edo)
{
    if (num <= 0 || den <= 0) return 0;
    return edo_cents(ratio_steps(num, den, edo), edo) - 1200.0 * cm7_log2((double)num / den);
}

/* "4:5:6:7" (or "4 5 6 7"): at most CHORD_MAX numbers. Returns how many. */
static int read_ratios(const char *s, int *out)
{
    int n = 0;
    while (s && *s && n < CHORD_MAX) {
        while (*s == ':' || *s == ' ' || *s == ',') s++;
        if (!isdigit((unsigned char)*s)) break;
        int v = 0;
        while (isdigit((unsigned char)*s)) v = v * 10 + (*s++ - '0');
        if (v > 0) out[n++] = v;
    }
    return s && *s ? -1 : n;
}

chord chord_just(note root, const char *ratios, uint8_t edo)
{
    chord c = { .edo = edo };
    int r[CHORD_MAX], n = read_ratios(ratios, r);
    if (n <= 0) {
        fprintf(stderr, "just_chord: can't read the ratios \"%s\" (like \"4:5:6:7\")\n", ratios ? ratios : "(null)");
        return c;
    }
    for (int i = 0; i < n; i++) chord_add(&c, (note)(root + ratio_steps(r[i], r[0], edo)));
    return c;
}

/* The chords of just intonation, by name: whole-number frequency ratios,
 * which is why they sound settled (their partials line up). Each note is
 * the tuning's nearest step to its ratio. */
static const struct { const char *name, *ratios; } micro_chords[] = {
    { "harm7",        "4:5:6:7" },          /* harmonic seventh: the barbershop 7th            */
    { "harm9",        "4:5:6:7:9" },
    { "harm11",       "4:5:6:7:9:11" },
    { "harm13",       "4:5:6:7:9:11:13" },
    { "otonal",       "4:5:6:7" },
    { "utonal",       "60:70:84:105" },     /* 1/7:1/6:1/5:1/4, the harmonic 7th upside down   */
    { "subminor",     "6:7:9" },            /* 7/6 third: darker than minor                    */
    { "subminor7",    "12:14:18:21" },
    { "supermajor",   "14:18:21" },         /* 9/7 third: brighter than major                  */
    { "neutral",      "18:22:27" },         /* 11/9 third, between minor and major             */
    { "neutral7",     "18:22:27:33" },
    { "septimal_dim", "5:6:7" },
    { "undecimal",    "8:11:12" },          /* 11/8: a fourth that leans up                    */
    { "just",         "4:5:6" },            /* 5-limit major, beatless                         */
    { "just_minor",   "10:12:15" },
    { "just_maj7",    "8:10:12:15" },
    { "just_m7",      "10:12:15:18" },
    { "just_sus2",    "8:9:12" },
    { "just_sus4",    "6:8:9" },
};

chord micro_chord(const char *name, uint8_t edo)
{
    chord c = { .edo = edo };
    const char *s = name ? name : "";
    while (*s == ' ') s++;
    int fifths;
    if (read_note_name(&s, &fifths) == 0) {
        while (*s == ' ' || *s == '-') s++;
        for (size_t i = 0; i < sizeof micro_chords / sizeof *micro_chords; i++)
            if (!strcmp(s, micro_chords[i].name))
                return chord_just(edo_note(edo, fifths, 4), micro_chords[i].ratios, edo);
    }
    fprintf(stderr, "micro_chord: can't read \"%s\": a root and one of", name ? name : "(null)");
    for (size_t i = 0; i < sizeof micro_chords / sizeof *micro_chords; i++) fprintf(stderr, " %s", micro_chords[i].name);
    fprintf(stderr, " (\"C harm7\")\n");
    return c;
}

/* The chord rebuilt as a named just chord (micro_chord's names) on its own
 * root, in its own tuning and the root's octave: to_harm7(C7 in 31-EDO) is
 * C's 4:5:6:7. The root is read as chord_analyze() reads it (else the bass). */
chord chord_to_micro(chord c, const char *kind)
{
    if (!c.count) return c;
    int e = edo_of(c.edo);
    chord_info ci;
    int root = -1;
    if (chord_analyze(&c, &ci) == 0)
        for (int i = 0; i < c.count; i++) {
            int pc = mod(c.notes[i], e);
            if (mod((int)lround(pc * 12.0 / e), 12) == ci.root && (root < 0 || c.notes[i] < root)) root = c.notes[i];
        }
    if (root < 0) {                               /* no reading: the bass */
        root = c.notes[0];
        for (int i = 1; i < c.count; i++) if (c.notes[i] < root) root = c.notes[i];
    }
    for (size_t i = 0; i < sizeof micro_chords / sizeof *micro_chords; i++)
        if (kind && !strcmp(kind, micro_chords[i].name)) return chord_just((note)root, micro_chords[i].ratios, c.edo);
    fprintf(stderr, "to_micro: no chord \"%s\"\n", kind ? kind : "(null)");
    return c;
}
