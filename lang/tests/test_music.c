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

int main(void)
{
    test_note();
    test_scale();
    test_chord_names();
    test_chord_follows_notes();
    test_progressions();
    test_edo();
    test_chord_make();
    printf("%d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
