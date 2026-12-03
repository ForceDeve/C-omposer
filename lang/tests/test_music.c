/*
 * test_music.c — checks for the runtime music types.  Run: ctest, or
 * ./build/lang/test_music directly.
 */
#include "music.h"

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond, ...) do {                                    \
        checks++;                                                \
        if (!(cond)) {                                           \
            failures++;                                          \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);          \
            printf(__VA_ARGS__);                                 \
            printf("\n");                                        \
        }                                                        \
    } while (0)

/* MIDI numbers for octave 4 (and the next one up). */
enum { C4 = 60, Db4, D4, Eb4, E4, F4, Gb4, G4, Ab4, A4, Bb4, B4,
       C5, Db5, D5, Eb5, E5, F5, Gb5, G5, Ab5, A5, Bb5, B5 };

#define CHORD(...) chord_of_notes((const note[]){__VA_ARGS__}, \
                                  sizeof((const note[]){__VA_ARGS__}))
static chord chord_of_notes(const note *ns, size_t n)
{
    chord c = {0};
    for (size_t i = 0; i < n; i++) chord_add(&c, ns[i]);
    return c;
}

static void expect_name(chord c, const char *want, int line)
{
    char got[32];
    chord_name(&c, got, sizeof got);
    checks++;
    if (strcmp(got, want) != 0) {
        failures++;
        printf("FAIL line %d: chord named \"%s\", expected \"%s\"\n", line, got, want);
    }
}
#define NAME(c, want) expect_name((c), (want), __LINE__)

static void test_note(void)
{
    char buf[8];
    CHECK(sizeof(note) == 1, "note is %zu bytes", sizeof(note));
    CHECK(strcmp(note_name(C4, buf, sizeof buf), "C4") == 0, "C4 -> %s", buf);
    CHECK(strcmp(note_name(Bb4 - 12, buf, sizeof buf), "Bb3") == 0, "Bb3 -> %s", buf);
    CHECK(strcmp(note_name(0, buf, sizeof buf), "C-1") == 0, "0 -> %s", buf);
    CHECK(fabs(note_freq(A4) - 440.0) < 1e-9, "A4 = %f", note_freq(A4));
    CHECK(fabs(note_freq(C4) - 261.6256) < 1e-3, "C4 = %f", note_freq(C4));

    note n = B4;
    n++;
    CHECK(n == C5, "B4++ should be C5, got %d", n);
    n += 7;
    CHECK(n == G5, "C5 + 7 should be G5, got %d", n);
}

static void test_scale(void)
{
    char buf[32];
    scale s = { .root = C4, .mode = MAJOR, .kind = SCALE_MAJOR };
    CHECK(sizeof(scale) == 4, "scale is %zu bytes", sizeof(scale));

    const note c_major[] = { C4, D4, E4, F4, G4, A4, B4, C5, D5 };
    for (int d = 0; d < 9; d++)
        CHECK(scale_degree(&s, d) == c_major[d], "C major degree %d = %d", d, scale_degree(&s, d));
    CHECK(scale_degree(&s, -1) == B4 - 12, "degree -1 = %d", scale_degree(&s, -1));
    CHECK(scale_degree(&s, -7) == C4 - 12, "degree -7 = %d", scale_degree(&s, -7));

    /* mode++ wraps and keeps the root */
    s.mode = LOCRIAN;
    mode_next(&s);
    CHECK(s.mode == IONIAN, "LOCRIAN -> next should be IONIAN, got %d", s.mode);
    mode_prev(&s);
    CHECK(s.mode == LOCRIAN, "IONIAN -> prev should be LOCRIAN, got %d", s.mode);

    /* C dorian: C D Eb F G A Bb */
    s.mode = DORIAN;
    CHECK(scale_degree(&s, 2) == Eb4 && scale_degree(&s, 6) == Bb4, "C dorian is wrong");
    CHECK(strcmp(scale_mode_name(&s, buf, sizeof buf), "dorian") == 0, "%s", buf);

    /* A minor pentatonic = pentatonic mode 5 on A: A C D E G */
    scale p = { .root = A4 - 12, .mode = 4, .kind = SCALE_PENTATONIC };
    CHECK(scale_degree(&p, 1) == C4 && scale_degree(&p, 4) == G4, "A minor pentatonic is wrong");
    CHECK(strcmp(scale_mode_name(&p, buf, sizeof buf), "minor pentatonic") == 0, "%s", buf);
    mode_next(&p);
    CHECK(p.mode == 0, "pentatonic mode wraps after 5, got %d", p.mode);
}

static void test_chord_names(void)
{
    CHECK(sizeof(chord) == 10, "chord is %zu bytes", sizeof(chord));

    /* triads */
    NAME(CHORD(C4, E4, G4), "C");
    NAME(CHORD(C4, Eb4, G4), "Cm");
    NAME(CHORD(C4, Eb4, Gb4), "Cdim");
    NAME(CHORD(C4, E4, Ab4), "Caug");
    NAME(CHORD(C4, F4, G4), "Csus4");
    NAME(CHORD(C4, D4, G4), "Csus2");
    NAME(CHORD(C4, G4), "C5");
    NAME(CHORD(C4, E4, Gb4), "C(b5)");
    NAME(CHORD(C4), "C");
    NAME(CHORD(C4, C5), "C");

    /* sevenths and sixths */
    NAME(CHORD(C4, E4, G4, B4), "Cmaj7");
    NAME(CHORD(G4, B4, D5, F5), "G7");
    NAME(CHORD(A4, C5, E5, G5), "Am7");
    NAME(CHORD(C4, Eb4, G4, B4), "Cm(maj7)");
    NAME(CHORD(B4, D5, F5, A5), "Bm7b5");
    NAME(CHORD(B4, D5, F5, Ab5), "Bdim7");
    NAME(CHORD(C4, E4, G4, A4), "C6");
    NAME(CHORD(C4, Eb4, G4, A4), "Cm6");
    NAME(CHORD(G4, C5, D5, F5), "G7sus4");

    /* extensions and alterations */
    NAME(CHORD(C4, E4, G4, Bb4, D5), "C9");
    NAME(CHORD(C4, E4, G4, B4, D5), "Cmaj9");
    NAME(CHORD(A4 - 12, C4, E4, G4, B4), "Am9");
    NAME(CHORD(C4, E4, G4, Bb4, D5, A5), "C13");
    NAME(CHORD(C4, E4, G4, Bb4, Db5), "C7(b9)");
    NAME(CHORD(C4, E4, G4, Bb4, Eb5), "C7(#9)");
    NAME(CHORD(C4, E4, G4, B4, Gb5), "Cmaj7(#11)");
    NAME(CHORD(C4, E4, G4, D5), "Cadd9");
    NAME(CHORD(C4, E4, G4, A4, D5), "C6/9");
    NAME(CHORD(C4, F4, Gb4, B4), "Cmaj7sus4(b5)");

    /* inversions: the bass decides ties, and shows after a slash */
    NAME(CHORD(E4, G4, C5), "C/E");
    NAME(CHORD(G4, C5, E5), "C/G");
    NAME(CHORD(C4, E4, G4, A4 + 12), "C6");     /* bass C: C6, not Am7/C */
    NAME(CHORD(A4 - 12, C4, E4, G4), "Am7");    /* bass A: Am7, not C6/A */
}

static void test_chord_follows_notes(void)
{
    /* Change one note and the name follows. Nothing is stored. */
    chord c = CHORD(C4, E4, G4);
    NAME(c, "C");
    c.notes[1]--;                 /* E -> Eb */
    NAME(c, "Cm");
    c.notes[2]--;                 /* G -> Gb */
    NAME(c, "Cdim");
    chord_add(&c, A4);            /* add bb7 */
    NAME(c, "Cdim7");
    c.notes[3]++;                 /* A -> Bb */
    NAME(c, "Cm7b5");
    c.notes[1]++; c.notes[2]++;   /* back to E and G */
    NAME(c, "C7");

    /* transposing every note moves the root */
    for (int i = 0; i < c.count; i++) c.notes[i] += 2;
    NAME(c, "D7");
    CHECK(chord_root(&c) == 2, "root of D7 should be pitch class 2, got %d", chord_root(&c));
}

static void test_progressions(void)
{
    /* I - vi - IV - V in C as scale degrees */
    scale s = { .root = C4, .mode = MAJOR, .kind = SCALE_MAJOR };
    const int degrees[] = { 0, 5, 3, 4 };
    const char *triads[] = { "C", "Am", "F", "G" };
    const char *sevenths[] = { "Cmaj7", "Am7", "Fmaj7", "G7" };
    for (int i = 0; i < 4; i++) {
        NAME(chord_from_scale(&s, degrees[i], 3), triads[i]);
        NAME(chord_from_scale(&s, degrees[i], 4), sevenths[i]);
    }

    /* same degrees, mode++ to dorian: the progression changes colour */
    mode_next(&s);
    NAME(chord_from_scale(&s, 0, 3), "Cm");
    NAME(chord_from_scale(&s, 3, 3), "F");      /* the dorian major IV */
    NAME(chord_from_scale(&s, 6, 4), "Bbmaj7");

    /* diatonic sevenths in harmonic minor include dim7 and m(maj7) */
    scale h = { .root = A4 - 12, .mode = 0, .kind = SCALE_HARMONIC_MINOR };
    NAME(chord_from_scale(&h, 0, 4), "Am(maj7)");
    NAME(chord_from_scale(&h, 4, 4), "E7");
    NAME(chord_from_scale(&h, 6, 4), "Abdim7");  /* G#dim7; names use flats for now */
}

static void expect_degrees(uint8_t edo, uint8_t kind, uint8_t mode_, const int *want, int n, int line)
{
    scale s = { .root = edo_c4(edo), .mode = mode_, .kind = kind, .edo = edo };
    for (int d = 0; d < n; d++) {
        int got = scale_degree(&s, d) - s.root;
        checks++;
        if (got != want[d]) {
            failures++;
            printf("FAIL line %d: %d-EDO degree %d is %d steps, expected %d\n",
                   line, edo, d, got, want[d]);
        }
    }
}
#define DEGREES(edo, kind, mode_, ...) \
    expect_degrees(edo, kind, mode_, (const int[]){__VA_ARGS__}, \
                   (int)(sizeof((const int[]){__VA_ARGS__}) / sizeof(int)), __LINE__)

static void expect_note_name(note n, uint8_t edo, const char *want, int line)
{
    char got[16];
    note_name_edo(n, edo, got, sizeof got);
    checks++;
    if (strcmp(got, want) != 0) {
        failures++;
        printf("FAIL line %d: %d-EDO note %d named \"%s\", expected \"%s\"\n",
               line, edo, n, got, want);
    }
}
#define NOTE_NAME(n, edo, want) expect_note_name((note)(n), (edo), (want), __LINE__)

static void test_edo(void)
{
    /* the tuning's building blocks */
    CHECK(edo_fifth(0) == 7 && edo_fifth(12) == 7, "12-EDO fifth");
    CHECK(edo_fifth(31) == 18 && edo_chromatic(31) == 2, "31-EDO fifth/chromatic");
    CHECK(edo_fifth(19) == 11 && edo_fifth(53) == 31 && edo_fifth(22) == 13, "fifths");
    CHECK(edo_c4(12) == 60 && edo_c4(31) == 124, "middle C");

    /* 31-EDO intervals are close to pure ratios */
    CHECK(fabs(edo_cents(10, 31) - 386.31) < 1.0, "31-EDO major third %f", edo_cents(10, 31));
    CHECK(fabs(edo_cents(18, 31) - 701.96) < 6.0, "31-EDO fifth %f", edo_cents(18, 31));
    note a_sharp = edo_note(31, 10, 4);                       /* A#4: harmonic 7th */
    CHECK(fabs(edo_cents(a_sharp - edo_c4(31), 31) - 968.83) < 2.0, "31-EDO A# %d", a_sharp);
    CHECK(fabs(note_freq_edo(edo_c4(31), 31) - note_freq(C4)) < 1e-9, "C4 same in all tunings");
    CHECK(fabs(note_freq_edo(edo_c4(31) + 31, 31) / note_freq_edo(edo_c4(31), 31) - 2.0) < 1e-9,
          "31 steps is an octave");
    CHECK(fabs(note_freq_edo(A4, 0) - 440.0) < 1e-9, "12-EDO A4");

    /* spelled notes: C# and Db differ in 31-EDO, not in 12 */
    CHECK(edo_note(12, 6, 4) == 66 && edo_note(12, -5, 4) == 61, "12-EDO F#4 / Db4");
    CHECK(edo_note(31, 7, 4) == edo_c4(31) + 2, "31-EDO C#4");
    CHECK(edo_note(31, -5, 4) == edo_c4(31) + 3, "31-EDO Db4");
    CHECK(edo_note(31, 6, 4) == edo_c4(31) + 15, "31-EDO F#4");

    NOTE_NAME(edo_c4(31), 31, "C4");
    NOTE_NAME(edo_c4(31) + 2, 31, "C#4");
    NOTE_NAME(edo_c4(31) + 3, 31, "Db4");
    NOTE_NAME(edo_c4(31) + 1, 31, "Dbb4");      /* C half-sharp */
    NOTE_NAME(edo_c4(31) + 18, 31, "G4");
    NOTE_NAME(edo_c4(31) + 25, 31, "A#4");
    NOTE_NAME(edo_c4(31) + 31, 31, "C5");
    NOTE_NAME(edo_c4(31) - 1, 31, "B#3");       /* just below C4 */
    NOTE_NAME(edo_c4(31) - 2, 31, "Cb4");       /* still octave 4 */
    NOTE_NAME(edo_c4(24) + 1, 24, "C^4");       /* quarter tone up */
    NOTE_NAME(edo_c4(24) + 3, 24, "Db^4");
    NOTE_NAME(C4, 12, "C4");

    /* the same scale definition in different tunings */
    DEGREES(12, SCALE_MAJOR, 0, 0, 2, 4, 5, 7, 9, 11, 12);
    DEGREES(31, SCALE_MAJOR, 0, 0, 5, 10, 13, 18, 23, 28, 31);
    DEGREES(19, SCALE_MAJOR, 0, 0, 3, 6, 8, 11, 14, 17, 19);
    DEGREES(53, SCALE_MAJOR, 0, 0, 9, 18, 22, 31, 40, 49, 53);
    DEGREES(22, SCALE_MAJOR, 0, 0, 4, 8, 9, 13, 17, 21, 22);
    DEGREES(31, SCALE_MAJOR, DORIAN, 0, 5, 8, 13, 18, 23, 26, 31);
    DEGREES(31, SCALE_HARMONIC_MINOR, 0, 0, 5, 8, 13, 18, 21, 28, 31);
    DEGREES(31, SCALE_EDO_ALL, 0, 0, 1, 2, 3, 4, 5, 6);

    scale all = { .root = edo_c4(31), .kind = SCALE_EDO_ALL, .edo = 31 };
    CHECK(scale_size(&all) == 31, "31-EDO all steps has %d notes", scale_size(&all));
    CHECK(scale_degree(&all, 31) == all.root + 31 && scale_degree(&all, -1) == all.root - 1,
          "all-steps scale wraps by octave");
    char buf[32];
    scale m31 = { .root = edo_c4(31), .kind = SCALE_MAJOR, .edo = 31 };
    CHECK(strcmp(scale_mode_name(&m31, buf, sizeof buf), "ionian (major) (31-EDO)") == 0, "%s", buf);

    /* chords built in 31-EDO are named by their nearest 12-tone reading */
    NAME(chord_from_scale(&m31, 0, 3), "C");
    NAME(chord_from_scale(&m31, 0, 4), "Cmaj7");
    NAME(chord_from_scale(&m31, 4, 4), "G7");
    NAME(chord_from_scale(&m31, 5, 3), "Am");
    CHECK(chord_from_scale(&m31, 0, 3).notes[1] == edo_c4(31) + 10, "31-EDO third is 10 steps");
    chord harm7 = { .notes = { edo_c4(31), edo_c4(31) + 10, edo_c4(31) + 18, edo_c4(31) + 25 },
                    .count = 4, .edo = 31 };
    NAME(harm7, "C7");                          /* the harmonic seventh chord */
}

static bool same_notes(chord a, const note *want, int n)
{
    if (a.count != n) return false;
    for (int i = 0; i < n; i++) if (a.notes[i] != want[i]) return false;
    return true;
}
#define NOTES(c, ...) same_notes((c), (const note[]){__VA_ARGS__}, \
                                 (int)(sizeof((const note[]){__VA_ARGS__}) / sizeof(note)))

static void test_chord_make(void)
{
    /* every name chord_name() writes reads back as the same chord name */
    static const char *names[] = {
        "C", "Cm", "C7", "Cm7", "Cmaj7", "Cm(maj7)", "Cdim", "Cdim7", "Cm7b5", "Caug",
        "Csus2", "Csus4", "C7sus4", "C5", "C6", "Cm6", "C6/9", "C9", "Cm9", "Cmaj9",
        "C11", "Cm11", "C13", "Cmaj13", "C7(b9)", "C7(#9)", "C7(#11)",
        "C7(b13)", "C7(b5)", "C7(#5)", "Cadd9", "Cmadd9", "C/E", "C/G",
        "F#m7b5", "Bb7", "Ebmaj7", "G7(b9)", "C#maj7", "C#m", "Abm", "Cmaj7sus4(b5)",
    };
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        chord c = chord_make(names[i], 0);
        char got[32];
        chord_name(&c, got, sizeof got);
        CHECK(!strcmp(got, names[i]), "chord_make(\"%s\") reads back as \"%s\"", names[i], got);
    }

    /* other spellings */
    NAME(chord_make("CM7", 0), "Cmaj7");
    NAME(chord_make("C\u03947", 0), "Cmaj7");
    NAME(chord_make("C-7", 0), "Cm7");
    NAME(chord_make("Cmin7", 0), "Cm7");
    NAME(chord_make("C\u00f8", 0), "Cm7b5");
    NAME(chord_make("C\u00b07", 0), "Cdim7");
    NAME(chord_make("C+", 0), "Caug");
    NAME(chord_make("Csus", 0), "Csus4");
    NAME(chord_make("C7b9", 0), "C7(b9)");
    NAME(chord_make("C69", 0), "C6/9");
    NAME(chord_make("Dbmaj7", 0), "C#maj7");     /* the namer writes sharps */
    /* same notes, read another way by the namer */
    CHECK(NOTES(chord_make("Am7/G", 0), G4, A4, C5, E5), "Am7/G: G just under the root");
    CHECK(NOTES(chord_make("C7(b9,#9)", 0), C4, E4, G4, Bb4, Db5, Eb5), "C7(b9,#9)");

    /* where the notes go: root in octave 4, extensions above, bass below */
    CHECK(NOTES(chord_make("C", 0), C4, E4, G4), "C");
    CHECK(NOTES(chord_make("Am7", 0), A4, C5, E5, G5), "Am7");
    CHECK(NOTES(chord_make("C9", 0), C4, E4, G4, Bb4, D5), "C9");
    CHECK(NOTES(chord_make("C/E", 0), E4 - 12, C4, G4), "C/E puts E underneath");
    CHECK(chord_make("C", 0).edo == 0 && chord_make("C", 31).edo == 31, "tuning is set");

    /* unreadable names: an empty chord */
    CHECK(chord_make("H7", 0).count == 0, "H7 is not a chord");
    CHECK(chord_make("Cfoo", 0).count == 0, "Cfoo is not a chord");
    CHECK(chord_make(NULL, 31).count == 0 && chord_make(NULL, 31).edo == 31, "NULL name");

    /* 31-EDO: real 31-EDO intervals, spelled */
    note c31 = edo_c4(31);
    CHECK(NOTES(chord_make("C7", 31), c31, c31 + 10, c31 + 18, c31 + 26), "C7 in 31-EDO: 0 10 18 26");
    CHECK(NOTES(chord_make("Cdim7", 31), c31, c31 + 8, c31 + 16, c31 + 24),
          "Cdim7 in 31-EDO: 0 8 16 24 (Bbb is 24, A would be 23)");
    CHECK(chord_make("C6", 31).notes[3] == c31 + 23, "C6 in 31-EDO: A is 23");
    CHECK(NOTES(chord_make("Cm", 31), c31, c31 + 8, c31 + 18), "Cm in 31-EDO");
    CHECK(chord_make("C#", 31).notes[0] != chord_make("Db", 31).notes[0], "C# and Db differ in 31-EDO");
    NAME(chord_make("Am7", 31), "Am7");
    NAME(chord_make("F#m7b5", 31), "F#m7b5");

    /* converting: 12 -> 31 spells, 31 -> 12 comes back */
    chord e12 = chord_make("E", 0), e31 = chord_to_edo(e12, 31);
    note E31 = edo_note(31, 4, 4);
    CHECK(NOTES(e31, E31, E31 + 10, E31 + 18), "E major -> 31-EDO: G# is a major third up");
    CHECK(e31.edo == 31, "converted chord is 31-EDO");
    chord db = chord_to_edo(chord_make("Dbmaj7", 0), 31);
    CHECK(same_notes(db, chord_make("Dbmaj7", 31).notes, 4), "Dbmaj7 -> 31-EDO is spelled Db F Ab C");
    chord cs = chord_to_edo(chord_make("C#m", 0), 31);
    CHECK(same_notes(cs, chord_make("C#m", 31).notes, 3), "C#m -> 31-EDO is spelled C# E G#");
    chord dim = chord_to_edo(chord_make("Cdim7", 0), 31);
    CHECK(same_notes(dim, chord_make("Cdim7", 31).notes, 4), "Cdim7 -> 31-EDO keeps the diminished seventh");
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        chord a = chord_make(names[i], 0);
        chord b = chord_to_edo(chord_to_edo(a, 31), 12);
        CHECK(same_notes(b, a.notes, a.count), "%s: 12 -> 31 -> 12 changed the notes", names[i]);
        chord m = chord_make(names[i], 31);
        /* 12-EDO can't tell C#maj7 from Dbmaj7 or Abm from G#m: converting
         * picks the simpler spelling (Dbmaj7, G#m) */
        if (strcmp(names[i], "C#maj7") && strcmp(names[i], "Abm"))
            CHECK(same_notes(chord_to_edo(a, 31), m.notes, m.count), "%s: converting = making it in 31-EDO", names[i]);
        chord n19 = chord_to_edo(chord_to_edo(a, 19), 12);
        CHECK(same_notes(n19, a.notes, a.count), "%s: 12 -> 19 -> 12 changed the notes", names[i]);
    }
    /* quarter tones (off the chain of fifths) go to the nearest pitch */
    chord q = { .notes = { edo_c4(24), edo_c4(24) + 7, edo_c4(24) + 14 }, .count = 3, .edo = 24 };
    chord q12 = chord_to_edo(q, 12);
    CHECK(q12.count == 3 && q12.notes[0] == C4 && q12.notes[2] == G4, "24-EDO C, neutral third, G -> 12");

    /* octaves */
    CHECK(NOTES(chord_octave(chord_make("C", 0), -1), C4 - 12, E4 - 12, G4 - 12), "C down an octave");
    CHECK(chord_octave(chord_make("C", 31), 1).notes[0] == c31 + 31, "31-EDO octave is 31 steps");
}

static const char *iname(int steps, uint8_t edo)
{
    static char buf[4][16];
    static int i;
    i = (i + 1) % 4;
    return interval_name(steps, edo, buf[i], sizeof buf[i]);
}

static void test_wheels(void)
{
    /* where notes sit */
    CHECK(wheel_size(WHEEL_CHROMATIC, 0) == 12 && wheel_size(WHEEL_FIFTHS, 0) == 12, "12 spots");
    CHECK(wheel_size(WHEEL_FIFTHS, 31) == 31, "31-EDO: one wheel of 31 fifths");
    CHECK(wheel_size(WHEEL_FIFTHS, 24) == 12, "24-EDO: quarter tones aren't on the wheel of fifths");
    CHECK(wheel_pos(G4, WHEEL_FIFTHS, 0) == 1 && wheel_pos(F4, WHEEL_FIFTHS, 0) == 11, "G = 1, F = 11");
    CHECK(wheel_pos(Gb4, WHEEL_FIFTHS, 0) == 6, "F# opposite C");
    CHECK(wheel_pos(E4 - 24, WHEEL_CHROMATIC, 0) == 4, "octaves don't matter");
    CHECK(wheel_note(-1, WHEEL_FIFTHS, 0) == F4 && wheel_note(2, WHEEL_FIFTHS, 0) == D4, "spots -> notes");
    CHECK(wheel_pos(edo_c4(24) + 1, WHEEL_FIFTHS, 24) == -1, "a quarter tone is off the wheel");

    /* ways and distances */
    CHECK(wheel_way(C4, B4, WHEEL_CHROMATIC, 0) == -1, "C to B: one step back");
    CHECK(wheel_way(C4, F4, WHEEL_FIFTHS, 0) == -1, "C to F: one fifth back");
    CHECK(wheel_way(C4, Gb4, WHEEL_FIFTHS, 0) == 6, "half way counts clockwise");
    CHECK(note_distance(C4, G4, WHEEL_CHROMATIC, 0) == 5, "C-G: 5 the short way");
    CHECK(note_distance(C4, G4, WHEEL_FIFTHS, 0) == 1, "C-G: neighbours on the fifths");
    CHECK(note_distance(C4, Db4, WHEEL_FIFTHS, 0) == 5, "C-Db: far on the fifths");
    note c31 = edo_c4(31), g31 = edo_note(31, 1, 4), fs31 = edo_note(31, 6, 4), gb31 = edo_note(31, -6, 4);
    CHECK(note_distance(c31, g31, WHEEL_FIFTHS, 31) == 1, "31-EDO: C-G one fifth");
    CHECK(note_distance(c31, fs31, WHEEL_FIFTHS, 31) == 6 && note_distance(c31, gb31, WHEEL_FIFTHS, 31) == 6,
          "31-EDO: F# and Gb both 6 fifths away, on different sides");
    CHECK(fs31 != gb31, "31-EDO: F# is not Gb");

    /* turning keeps the register */
    CHECK(wheel_turn(C4, 1, WHEEL_FIFTHS, 0) == G4 - 12, "C4 turned a fifth: G3");
    CHECK(wheel_turn(C4, 1, WHEEL_CHROMATIC, 0) == Db4, "C4 + 1 spot: C#4");
    CHECK(wheel_turn(C4, -2, WHEEL_FIFTHS, 0) == Bb4 - 12, "two fifths down from C: Bb3");
    CHECK(wheel_turn(c31, 1, WHEEL_FIFTHS, 31) == g31 - 31, "31-EDO turn");
    CHECK(wheel_turn(edo_c4(24) + 1, 1, WHEEL_FIFTHS, 24) == edo_c4(24) + 14 + 1 - 24,
          "24-EDO: a quarter tone turns with its neighbour");

    /* mirrors */
    CHECK(note_mirror(E4, C4, G4) == Eb4 && note_mirror(C4, C4, G4) == G4, "negative harmony: E <-> Eb, C <-> G");

    /* interval names */
    CHECK(!strcmp(iname(7, 0), "P5") && !strcmp(iname(4, 0), "M3") && !strcmp(iname(3, 0), "m3"), "P5 M3 m3");
    CHECK(!strcmp(iname(6, 0), "A4") && !strcmp(iname(1, 0), "m2") && !strcmp(iname(10, 0), "m7"), "A4 m2 m7");
    CHECK(!strcmp(iname(12, 0), "P8") && !strcmp(iname(16, 0), "M10") && !strcmp(iname(0, 0), "P1"), "P8 M10 P1");
    CHECK(!strcmp(iname(-3, 0), "-m3"), "down: -m3 (got %s)", iname(-3, 0));
    CHECK(!strcmp(iname(18, 31), "P5") && !strcmp(iname(10, 31), "M3") && !strcmp(iname(8, 31), "m3"), "31: P5 M3 m3");
    CHECK(!strcmp(iname(7, 31), "A2") && !strcmp(iname(6, 31), "d3") && !strcmp(iname(2, 31), "A1"),
          "31: A2 d3 A1 (got %s %s %s)", iname(7, 31), iname(6, 31), iname(2, 31));
    CHECK(!strcmp(iname(25, 31), "A6"), "31: harmonic seventh is A6 (got %s)", iname(25, 31));
    CHECK(iname(9, 24)[0] == '^', "24: 9 steps is a quarter tone above something (got %s)", iname(9, 24));
}

static void test_chord_math(void)
{
    chord C = chord_make("C", 0), Am = chord_make("Am", 0), F = chord_make("F", 0), G = chord_make("G", 0);
    chord Em = chord_make("Em", 0), Cm = chord_make("Cm", 0);
    char a[32], b[32];

    CHECK(NOTES(chord_transpose(C, 2), D4, Gb4, A4), "C up a tone: D");
    CHECK(NOTES(chord_inversion(C, 1), E4, G4, C5), "first inversion");
    CHECK(NOTES(chord_inversion(C, 2), G4, C5, E5), "second inversion");
    CHECK(NOTES(chord_inversion(C, -1), G4 - 12, C4, E4), "top note down");
    CHECK(NOTES(chord_mirror(C, C4, G4), C4, Eb4, G4), "negative C is Cm (mirrored around C-G)");
    CHECK(NOTES(chord_turn(C, 1, WHEEL_FIFTHS), G4 - 12, B4 - 12, D4), "C turned a fifth: G, kept low");

    CHECK(chord_has(&C, E4 + 24) && !chord_has(&C, F4), "has: any octave");
    CHECK(chord_common(&C, &Am) == 2 && chord_common(&C, &G) == 1 && chord_common(&C, &C) == 3, "common tones");

    CHECK(chord_distance(&C, &C, WHEEL_CHROMATIC) == 0, "no move");
    CHECK(chord_distance(&C, &Am, WHEEL_CHROMATIC) == 2, "C -> Am: G up a tone (got %d)", chord_distance(&C, &Am, WHEEL_CHROMATIC));
    CHECK(chord_distance(&C, &Em, WHEEL_CHROMATIC) == 1, "C -> Em: C down a semitone");
    CHECK(chord_distance(&C, &G, WHEEL_CHROMATIC) == 3, "C -> G: 3 (got %d)", chord_distance(&C, &G, WHEEL_CHROMATIC));
    CHECK(chord_distance(&C, &Cm, WHEEL_CHROMATIC) == 1, "C -> Cm: 1");
    chord C7 = chord_make("C7", 0), Fs = chord_make("F#", 0);
    CHECK(chord_distance(&C, &C7, WHEEL_CHROMATIC) == 2, "C -> C7: a voice splits off to Bb (got %d)",
          chord_distance(&C, &C7, WHEEL_CHROMATIC));
    CHECK(chord_distance(&C7, &C, WHEEL_CHROMATIC) == 2, "and back: symmetric");
    CHECK(chord_distance(&C, &Fs, WHEEL_CHROMATIC) == 6, "C -> F#: 6");
    CHECK(chord_distance(&C, &G, WHEEL_FIFTHS) < chord_distance(&C, &Fs, WHEEL_FIFTHS), "on the fifths, G is near and F# far");
    chord empty = {0};
    CHECK(chord_distance(&C, &empty, WHEEL_CHROMATIC) == -1, "empty: -1");

    CHECK(NOTES(chord_lead(C, F), C4, F4, A4), "C -> F: C stays, E->F, G->A (got %s)", chord_name(&C, a, sizeof a));
    CHECK(NOTES(chord_lead(C, G), B4 - 12, D4, G4), "C -> G: B3 D4 G4");
    chord led = chord_lead(C, C7);
    CHECK(led.count == 4 && chord_has(&led, Bb4), "C -> C7 gains a voice: %s", chord_name(&led, b, sizeof b));

    CHECK(NOTES(chord_P(C), C4, Eb4, G4) && NOTES(chord_P(Cm), C4, E4, G4), "P: C <-> Cm");
    CHECK(NOTES(chord_L(C), B4 - 12, E4, G4), "L: C -> Em (B under)");
    CHECK(NOTES(chord_L(chord_L(C)), C4, E4, G4), "L twice: back");
    CHECK(NOTES(chord_R(C), C4, E4, A4), "R: C -> Am");
    CHECK(NOTES(chord_R(chord_R(C)), C4, E4, G4), "R twice: back");
    CHECK(NOTES(chord_R(C7), C4, E4, G4, Bb4), "a seventh chord comes back as is");
    chord C31 = chord_make("C", 31), Cm31 = chord_make("Cm", 31), Am31 = chord_make("Am", 31);
    CHECK(chord_common(&C31, &Am31) == 2, "31-EDO: C and Am share 2");
    CHECK(!memcmp(chord_P(C31).notes, Cm31.notes, 3), "31-EDO P: C -> Cm");
    chord r31 = chord_R(C31);
    CHECK(chord_common(&r31, &Am31) == 3, "31-EDO R: C -> Am");
    chord ch = chord_make("Am", 0), ch31 = chord_to_edo(ch, 31);
    CHECK(chord_distance(&C31, &ch, WHEEL_CHROMATIC) == chord_distance(&C31, &ch31, WHEEL_CHROMATIC),
          "a 12-EDO chord is converted to the other's tuning");

    scale Cmaj = { .root = C4, .kind = SCALE_MAJOR };
    CHECK(scale_has(&Cmaj, E4 + 12) && !scale_has(&Cmaj, Eb4), "scale_has");
    CHECK(note_snap(Db4, &Cmaj) == D4 && note_snap(Bb4, &Cmaj) == B4 && note_snap(G4, &Cmaj) == G4, "snap: ties go up");
}


static void test_qualities_and_micro(void)
{
    /* qualities, 12-EDO */
    NAME(chord_to_minor(chord_make("C", 0)), "Cm");
    NAME(chord_to_major(chord_make("Am", 0)), "A");
    NAME(chord_to_dim(chord_make("Cm7", 0)), "Cm7b5");
    NAME(chord_to_dim(chord_make("C", 0)), "Cdim");
    NAME(chord_to_aug(chord_make("Am", 0)), "Aaug");
    NAME(chord_to_sus4(chord_make("C7", 0)), "C7sus4");
    NAME(chord_to_sus2(chord_make("G", 0)), "Gsus2");
    NAME(chord_to_major(chord_make("Csus4", 0)), "C");
    NAME(chord_to_minor(chord_make("Cmaj7", 0)), "Cm(maj7)");
    NAME(chord_to_major(chord_make("C5", 0)), "C");                 /* a power chord gets its third */
    NAME(chord_to_minor(chord_make("C/E", 0)), "Cm/Eb");            /* the voicing stays */
    /* 31-EDO: the tuning's own intervals, same as spelling the chord there */
    chord m31 = chord_to_minor(chord_make("C", 31)), want = chord_make("Cm", 31);
    CHECK(m31.count == want.count && !memcmp(m31.notes, want.notes, want.count), "to_minor in 31-EDO is 31-EDO's Cm");
    chord d31 = chord_to_dim(chord_make("C", 31)), wd = chord_make("Cdim", 31);
    CHECK(d31.count == wd.count && !memcmp(d31.notes, wd.notes, wd.count), "to_dim in 31-EDO is 31-EDO's Cdim");

    /* just intonation */
    CHECK(ratio_steps(3, 2, 0) == 7 && ratio_steps(3, 2, 31) == 18 && ratio_steps(7, 4, 31) == 25, "ratio steps");
    CHECK(fabs(ratio_error(5, 4, 0) - 13.686) < 0.01, "12-EDO's major third is 13.7 cents sharp of 5/4: %f", ratio_error(5, 4, 0));
    CHECK(fabs(ratio_error(5, 4, 31)) < 1.0, "31-EDO's is within a cent: %f", ratio_error(5, 4, 31));
    chord h = micro_chord("C harm7", 31);
    note c4 = edo_c4(31);
    CHECK(h.count == 4 && h.edo == 31 && h.notes[0] == c4 && h.notes[1] == c4 + 10 && h.notes[2] == c4 + 18 && h.notes[3] == c4 + 25,
          "C harm7 in 31-EDO is 0 10 18 25 steps");
    chord n24 = micro_chord("D neutral", 24);
    CHECK(n24.count == 3 && n24.notes[1] - n24.notes[0] == 7 && n24.notes[2] - n24.notes[0] == 14, "neutral triad in 24-EDO: 7 and 14 steps");
    chord j = chord_just(60, "4:5:6:7", 0);
    NAME(j, "C7");                                                    /* 12-EDO's nearest: a plain C7 */
    chord bad = micro_chord("C nothing", 31);
    CHECK(bad.count == 0, "unknown microtonal chord: empty");

    /* walks on the Tonnetz */
    {
        chord C = chord_make("C", 0), w;
        bool closes = true;
        w = chord_walk_ex(C, "PL", NULL, false, 6, true);
        closes = !memcmp(w.notes, C.notes, 3) && w.count == 3;
        CHECK(closes, "PL six times: back on C, same register");
        NAME(chord_walk(C, "PL"), "Ab/C");
        w = chord_walk_ex(chord_walk(C, "PL"), "PL", NULL, false, -2, true);
        CHECK(!memcmp(w.notes, C.notes, 3), "two steps back undo PL");
        NAME(chord_walk(C, "S"), "C#m");
        NAME(chord_walk(C, "N"), "Fm/C");
        chord h = chord_walk(C, "H");
        CHECK(chord_root(&h) == 8, "H: C -> Abm");
        NAME(chord_walk(C, "-(PL)"), "E/B");
        chord c7 = chord_walk(chord_make("C7", 0), "P");
        NAME(c7, "Cm7");
        NAME(chord_walk(chord_make("C7", 0), "S"), "C#m7");
        chord c24 = chord_walk_ex(chord_make("C7", 0), "LR", NULL, false, 24, true);
        CHECK(c24.count == 4 && chord_root(&c24) == 0 && c24.notes[0] >= 55 && c24.notes[3] <= 72,
              "C7 round the circle of fifths: C7 again, in its register");
        int lo = 255, hi = 0;
        for (int i = 0; i <= 240; i++) {
            chord x = chord_walk_ex(C, "LR", NULL, false, i, true);
            if (x.notes[0] < lo) lo = x.notes[0];
            if (x.notes[x.count - 1] > hi) hi = x.notes[x.count - 1];
        }
        CHECK(lo >= 53 && hi <= 67, "LR ten times round never climbs (%d..%d)", lo, hi);
        chord m9 = chord_make("Cmaj9", 0), m9w = chord_walk_ex(m9, "PL", NULL, false, 6, true);
        CHECK(m9w.count == m9.count && !memcmp(m9w.notes, m9.notes, m9.count), "Cmaj9 round PL: home exactly");
        scale key = { .root = 60, .mode = IONIAN, .kind = SCALE_MAJOR };
        chord sp = chord_walk_ex(C, "P", &key, true, 0, false);
        NAME(sp, "Em/B");
        NAME(chord_walk_ex(C, "P", &key, false, 0, false), "Cm");
        CHECK(note_walk_ex(60, "5", 0, NULL, false, 12, true) == 60, "twelve fifths: back on C4");
        CHECK(note_walk(60, "5", 0) == 55, "a fifth up folds to G3 (within half an octave)");
        CHECK(note_walk(60, "-(5 M -m)", 0) == 64, "backwards note walk");
        CHECK(note_walk(60, "2(5)", 0) == 62 && note_walk(60, "5 5", 0) == 62, "two fifths: D4");
        CHECK(chord_walk(C, "PQ").count == 3 && note_walk(60, "25", 0) == 60, "bad move strings change nothing");
    }

    /* microtonal qualities: rebuilt on the chord's own root */
    chord t7 = chord_to_micro(chord_make("C7", 31), "harm7"), w7 = micro_chord("C harm7", 31);
    CHECK(t7.count == w7.count && !memcmp(t7.notes, w7.notes, w7.count), "to_harm7(C7, 31-EDO) is C harm7");
    chord tn = chord_to_micro(chord_make("Am/C", 24), "neutral"), wn = micro_chord("A neutral", 24);
    CHECK(tn.count == wn.count && tn.notes[1] - tn.notes[0] == wn.notes[1] - wn.notes[0], "to_neutral keeps the root A");

    /* shimmer: bass, open spread, the 3rd and 4th harmonics on top */
    chord s = chord_shimmer(chord_make("C", 0));
    const note want_s[] = { 60, 67, 76, 79, 84 };
    CHECK(s.count == 5 && !memcmp(s.notes, want_s, 5), "C shimmer voicing: C4 G4 E5 G5 C6");
}
int main(void)
{
    test_note();
    test_qualities_and_micro();
    test_scale();
    test_chord_names();
    test_chord_follows_notes();
    test_progressions();
    test_edo();
    test_chord_make();
    test_wheels();
    test_chord_math();
    printf("%d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
