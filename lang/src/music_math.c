/*
 * music_math.c — the wheels, distances, mirrors and chord moves (see the
 * "wheels" section of music.h). Everything is in steps of a tuning, so
 * 12-EDO is just the common case.
 */
#include "music.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int mod(int a, int n) { int r = a % n; return r < 0 ? r + n : r; }
static int gcd(int a, int b) { while (b) { int t = a % b; a = b; b = t; } return a < 0 ? -a : a; }

/* Middle C is a multiple of the octave in every tuning (60 in 12, 124 in
 * 31), so a note's class is just n mod edo: C = 0. */
static int pc_of(int n, int e) { return mod(n, e); }

/* Intervals of a tuning, from its fifth (chain-of-fifths spelling). */
static int major_third(int e, int f) { return 4 * f - 2 * e; }   /* 12: 4, 31: 10 */
static int minor_third(int e, int f) { return 2 * e - 3 * f; }   /* 12: 3, 31: 8  */
static int whole_tone(int e, int f)  { return 2 * f - e; }       /* 12: 2, 31: 5  */
static int semitone(int e, int f)    { return 3 * e - 5 * f; }   /* diatonic: E-F, 12: 1, 31: 3 */

static void sort_notes(chord *c)
{
    for (int i = 1; i < c->count; i++)
        for (int j = i; j > 0 && c->notes[j - 1] > c->notes[j]; j--) {
            note t = c->notes[j]; c->notes[j] = c->notes[j - 1]; c->notes[j - 1] = t;
        }
}

/* ------------------------------------------------------------------ */
/*  wheels                                                             */
/* ------------------------------------------------------------------ */

int wheel_size(wheel w, uint8_t edo)
{
    int e = edo_of(edo);
    return w == WHEEL_FIFTHS ? e / gcd(edo_fifth(edo), e) : e;
}

int wheel_pos(note n, wheel w, uint8_t edo)
{
    int e = edo_of(edo), pc = pc_of(n, e);
    if (w != WHEEL_FIFTHS)
        return pc;
    int f = edo_fifth(edo), size = wheel_size(w, edo);
    for (int p = 0; p < size; p++)
        if (mod(p * f, e) == pc)
            return p;
    return -1;
}

note wheel_note(int pos, wheel w, uint8_t edo)
{
    int e = edo_of(edo), size = wheel_size(w, edo);
    int pc = w == WHEEL_FIFTHS ? mod(mod(pos, size) * edo_fifth(edo), e) : mod(pos, e);
    return (note)(edo_c4(edo) + pc);
}

int wheel_way(note a, note b, wheel w, uint8_t edo)
{
    int pa = wheel_pos(a, w, edo), pb = wheel_pos(b, w, edo);
    if (pa < 0 || pb < 0) {                       /* off the wheel of fifths */
        w = WHEEL_CHROMATIC;
        pa = wheel_pos(a, w, edo);
        pb = wheel_pos(b, w, edo);
    }
    int size = wheel_size(w, edo), d = mod(pb - pa, size);
    return d > size / 2 ? d - size : d;
}

int note_distance(note a, note b, wheel w, uint8_t edo)
{
    return abs(wheel_way(a, b, w, edo));
}

/* The pitch of class pc nearest to n (ties up). */
static note nearest(int n, int pc, int e)
{
    int d = mod(pc - n, e);              /* steps up to the class */
    return (note)(d * 2 <= e ? n + d : n + d - e);
}

note wheel_turn(note n, int spots, wheel w, uint8_t edo)
{
    int e = edo_of(edo), pos = wheel_pos(n, w, edo);
    if (pos < 0) {                       /* off the wheel of fifths: keep the offset from the class below */
        int pc = pc_of(n, e), below = pc;
        while (wheel_pos((note)below, w, edo) < 0) below = mod(below - 1, e);
        int target = pc_of(wheel_note(wheel_pos((note)below, w, edo) + spots, w, edo), e);
        return nearest(n, mod(target + pc - below, e), e);
    }
    return nearest(n, pc_of(wheel_note(pos + spots, w, edo), e), e);
}

/* ------------------------------------------------------------------ */
/*  interval names                                                     */
/* ------------------------------------------------------------------ */

/* Chain-of-fifths position of an interval class (steps mod e), the one
 * nearest C, ties to the sharp side. INT_MIN when it isn't on the chain. */
static int interval_fifths(int steps, int e, int f)
{
    int reach = e < 12 ? 6 : e / 2 + 1;
    for (int d = 0; d <= reach; d++) {
        if (mod(d * f, e) == steps)  return d;
        if (mod(-d * f, e) == steps) return -d;
    }
    return INT_MIN;
}

char *interval_name(int steps, uint8_t edo, char *buf, size_t size)
{
    int e = edo_of(edo), f = edo_fifth(edo);
    const char *sign = steps < 0 ? "-" : "";
    steps = abs(steps);

    int ups = 0, k;
    while ((k = interval_fifths(mod(steps - ups, e), e, f)) == INT_MIN && ups < e)
        ups++;
    if (k == INT_MIN) {                 /* (can't happen: 0 is always on the chain) */
        snprintf(buf, size, "%s%d steps", sign, steps);
        return buf;
    }

    /* letter steps: a fifth is 4 of them (C -> G is C D E F G) */
    int letters = mod(4 * k, 7);
    /* whole octaves above the spelled interval class */
    int base = mod(steps - ups, e);
    int octaves = (steps - ups - base) / e;
    int number = letters + 1 + 7 * octaves;

    const char *q;
    char qbuf[8];
    bool perfect = letters == 0 || letters == 3 || letters == 4 || letters == 7;
    if (perfect) {
        if (k >= -1 && k <= 1)  q = "P";
        else if (k > 1)         { int n = (k - 1 + 6) / 7; memset(qbuf, 'A', n > 6 ? 6 : n); qbuf[n > 6 ? 6 : n] = 0; q = qbuf; }
        else                    { int n = (-k - 1 + 6) / 7; memset(qbuf, 'd', n > 6 ? 6 : n); qbuf[n > 6 ? 6 : n] = 0; q = qbuf; }
    } else {
        if (k >= 2 && k <= 5)        q = "M";
        else if (k >= -5 && k <= -2) q = "m";
        else if (k > 5)              { int n = (k - 5 + 6) / 7; memset(qbuf, 'A', n > 6 ? 6 : n); qbuf[n > 6 ? 6 : n] = 0; q = qbuf; }
        else                         { int n = (-k - 5 + 6) / 7; memset(qbuf, 'd', n > 6 ? 6 : n); qbuf[n > 6 ? 6 : n] = 0; q = qbuf; }
    }

    char upbuf[16] = "";
    for (int i = 0; i < ups && i < 15; i++) upbuf[i] = '^';
    snprintf(buf, size, "%s%s%s%d", sign, upbuf, q, number);
    return buf;
}

/* ------------------------------------------------------------------ */
/*  chords, note by note                                               */
/* ------------------------------------------------------------------ */

chord chord_transpose(chord c, int steps)
{
    for (int i = 0; i < c.count; i++) c.notes[i] = (note)(c.notes[i] + steps);
    return c;
}

chord chord_turn(chord c, int spots, wheel w)
{
    for (int i = 0; i < c.count; i++) c.notes[i] = wheel_turn(c.notes[i], spots, w, c.edo);
    sort_notes(&c);
    return c;
}

chord chord_mirror(chord c, note a, note b)
{
    for (int i = 0; i < c.count; i++) c.notes[i] = note_mirror(c.notes[i], a, b);
    sort_notes(&c);
    return c;
}

chord chord_inversion(chord c, int k)
{
    int e = edo_of(c.edo);
    if (c.count < 2) return c;
    sort_notes(&c);
    for (; k > 0; k--) { c.notes[0] = (note)(c.notes[0] + e); sort_notes(&c); }
    for (; k < 0; k++) { c.notes[c.count - 1] = (note)(c.notes[c.count - 1] - e); sort_notes(&c); }
    return c;
}

bool chord_has(const chord *c, note n)
{
    int e = edo_of(c->edo);
    for (int i = 0; i < c->count; i++)
        if (pc_of(c->notes[i], e) == pc_of(n, e)) return true;
    return false;
}

/* b in a's tuning */
static chord same_tuning(const chord *a, const chord *b)
{
    return edo_of(a->edo) == edo_of(b->edo) ? *b : chord_to_edo(*b, a->edo);
}

/* The chord's pitch classes, each once, in order of first appearance. */
static int classes(const chord *c, int *out)
{
    int e = edo_of(c->edo), n = 0;
    for (int i = 0; i < c->count; i++) {
        int pc = pc_of(c->notes[i], e), dup = 0;
        for (int j = 0; j < n; j++) dup |= out[j] == pc;
        if (!dup) out[n++] = pc;
    }
    return n;
}

int chord_common(const chord *a, const chord *b)
{
    chord bb = same_tuning(a, b);
    int pa[CHORD_MAX], pb[CHORD_MAX], na = classes(a, pa), nb = classes(&bb, pb), n = 0;
    for (int i = 0; i < na; i++)
        for (int j = 0; j < nb; j++) n += pa[i] == pb[j];
    return n;
}

/* Cheapest way to pair `from` items with `to` items so every item on both
 * sides has a partner (a minimum-cost edge cover). cost[i][j] is the price
 * of pairing i with j. Writes each from-item's partner set as a bitmask of
 * to-items into pick[] and returns the total. Sizes are at most CHORD_MAX,
 * so the subset DP is tiny. */
static int cover(int nf, int nt, int cost[CHORD_MAX][CHORD_MAX], unsigned pick[CHORD_MAX])
{
    int full = (1 << nt) - 1;
    static int dp[CHORD_MAX + 1][1 << CHORD_MAX];
    static unsigned char choice[CHORD_MAX + 1][1 << CHORD_MAX];
    for (int m = 0; m <= full; m++) dp[0][m] = INT_MAX;
    dp[0][0] = 0;
    for (int i = 0; i < nf; i++) {
        for (int m = 0; m <= full; m++) dp[i + 1][m] = INT_MAX;
        for (int m = 0; m <= full; m++) {
            if (dp[i][m] == INT_MAX) continue;
            for (int s = 1; s <= full; s++) {
                int c = dp[i][m];
                for (int j = 0; j < nt; j++) if (s >> j & 1) c += cost[i][j];
                if (c < dp[i + 1][m | s]) { dp[i + 1][m | s] = c; choice[i + 1][m | s] = (unsigned char)s; }
            }
        }
    }
    /* walk back: the state before i+1 is m without the bits i picked, but
     * which of them were already covered isn't stored, so search for it */
    int m = full;
    for (int i = nf; i > 0; i--) {
        unsigned s = choice[i][m];
        pick[i - 1] = s;
        int c = dp[i][m];
        for (int j = 0; j < nt; j++) if (s >> j & 1) c -= cost[i - 1][j];
        int prev = -1;
        for (int p = 0; p <= full && prev < 0; p++)
            if ((p | (int)s) == m && dp[i - 1][p] == c) prev = p;
        m = prev < 0 ? 0 : prev;
    }
    return dp[nf][full];
}

int chord_distance(const chord *a, const chord *b, wheel w)
{
    chord bb = same_tuning(a, b);
    int pa[CHORD_MAX], pb[CHORD_MAX], na = classes(a, pa), nb = classes(&bb, pb);
    if (na == 0 || nb == 0) return na == nb ? 0 : -1;
    int e = edo_of(a->edo), cost[CHORD_MAX][CHORD_MAX];
    unsigned pick[CHORD_MAX];
    for (int i = 0; i < na; i++)
        for (int j = 0; j < nb; j++)
            cost[i][j] = note_distance((note)pa[i], (note)pb[j], w, (uint8_t)e);
    return cover(na, nb, cost, pick);
}

chord chord_lead(chord from, chord to)
{
    if (from.count == 0) return to;
    chord tt = same_tuning(&from, &to);
    int pt[CHORD_MAX], nt = classes(&tt, pt), e = edo_of(from.edo);
    if (nt == 0) return tt;

    int cost[CHORD_MAX][CHORD_MAX];
    unsigned pick[CHORD_MAX];
    for (int i = 0; i < from.count; i++)
        for (int j = 0; j < nt; j++)
            cost[i][j] = abs(nearest(from.notes[i], pt[j], e) - from.notes[i]);
    cover(from.count, nt, cost, pick);

    chord out = { .edo = from.edo };
    for (int i = 0; i < from.count; i++)
        for (int j = 0; j < nt; j++) {
            if (!(pick[i] >> j & 1)) continue;
            note n = nearest(from.notes[i], pt[j], e);
            bool dup = false;
            for (int k = 0; k < out.count; k++) dup |= out.notes[k] == n;
            if (!dup && out.count < CHORD_MAX) out.notes[out.count++] = n;
        }
    sort_notes(&out);
    return out;
}

/* ------------------------------------------------------------------ */
/*  neo-Riemannian P, L, R                                              */
/* ------------------------------------------------------------------ */

typedef struct { int root, third, fifth; bool major; } triad;

static bool read_triad(const chord *c, triad *t)
{
    int pcs[CHORD_MAX], n = classes(c, pcs), e = edo_of(c->edo), f = edo_fifth(c->edo);
    if (n != 3) return false;
    for (int r = 0; r < 3; r++) {
        int root = pcs[r];
        bool has5 = false, hasM = false, hasm = false;
        for (int i = 0; i < 3; i++) {
            int d = mod(pcs[i] - root, e);
            has5 |= d == f;
            hasM |= d == major_third(e, f);
            hasm |= d == minor_third(e, f);
        }
        if (has5 && (hasM || hasm)) {
            t->root = root;
            t->major = hasM;
            t->third = mod(root + (hasM ? major_third(e, f) : minor_third(e, f)), e);
            t->fifth = mod(root + f, e);
            return true;
        }
    }
    return false;
}

/* Move every note of class pc by `steps`. */
static chord shift_class(chord c, int pc, int steps)
{
    int e = edo_of(c.edo);
    for (int i = 0; i < c.count; i++)
        if (pc_of(c.notes[i], e) == pc) c.notes[i] = (note)(c.notes[i] + steps);
    sort_notes(&c);
    return c;
}

chord chord_P(chord c)
{
    triad t;
    if (!read_triad(&c, &t)) return c;
    int chroma = edo_chromatic(c.edo);
    return shift_class(c, t.third, t.major ? -chroma : chroma);
}

chord chord_L(chord c)
{
    triad t;
    if (!read_triad(&c, &t)) return c;
    int s = semitone(edo_of(c.edo), edo_fifth(c.edo));
    return t.major ? shift_class(c, t.root, -s) : shift_class(c, t.fifth, s);
}

chord chord_R(chord c)
{
    triad t;
    if (!read_triad(&c, &t)) return c;
    int T = whole_tone(edo_of(c.edo), edo_fifth(c.edo));
    return t.major ? shift_class(c, t.fifth, T) : shift_class(c, t.root, -T);
}

/* ------------------------------------------------------------------ */
/*  scales                                                             */
/* ------------------------------------------------------------------ */

bool scale_has(const scale *s, note n)
{
    int e = edo_of(s->edo), size = scale_size(s);
    for (int d = 0; d < size; d++)
        if (pc_of(scale_degree(s, d), e) == pc_of(n, e)) return true;
    return false;
}

note note_snap(note n, const scale *s)
{
    int e = edo_of(s->edo), size = scale_size(s), best = -1, best_d = INT_MAX;
    for (int d = 0; d < size; d++) {
        note x = nearest(n, pc_of(scale_degree(s, d), e), e);
        int dist = abs((int)x - (int)n);
        if (dist < best_d || (dist == best_d && x > best)) { best = x; best_d = dist; }
    }
    return best < 0 ? n : (note)best;
}

/* ------------------------------------------------------------------ */
/*  chord qualities: to_major, to_minor, to_sus, to_aug, to_dim        */
/* ------------------------------------------------------------------ */

/* A note's interval from the root as the nearest 12-tone semitone count
 * (the chord's analysis is 12-tone; its notes are moved in their own
 * tuning). */
static int semis_from(int steps, int e) { return mod((int)lround(steps * 12.0 / e), 12); }

/* Set the chord's third to `third` and (unless fifth < 0) its fifth to
 * `fifth`, both in steps of the chord's tuning above the root. Each note
 * moves within its own octave; the root, seventh and extensions stay. A
 * chord with no third (or no fifth) gets one, an octave's worth above the
 * root's lowest note. */
static chord set_quality(chord c, int third, int fifth, bool need_fifth)
{
    if (!c.count) return c;
    int e = edo_of(c.edo);
    chord_info ci;
    if (chord_analyze(&c, &ci) != 0) return c;
    /* the root's pitch class in the chord's tuning, and its lowest note */
    int root = -1, low = -1;
    for (int i = 0; i < c.count; i++)
        if (semis_from(pc_of(c.notes[i], e), e) == ci.root) {
            if (root < 0) root = pc_of(c.notes[i], e);
            if (low < 0 || c.notes[i] < low) low = c.notes[i];
        }
    if (root < 0) return c;
    bool got3 = false, got5 = false;
    chord out = c;
    out.count = 0;
    for (int i = 0; i < c.count; i++) {
        int n = c.notes[i], d = mod(n - root, e), s = semis_from(d, e);
        bool is3 = (ci.third == THIRD_MAJOR && s == 4) || (ci.third == THIRD_MINOR && s == 3)
                || (ci.third == THIRD_SUS2 && s == 2) || (ci.third == THIRD_SUS4 && s == 5);
        bool is5 = fifth >= 0 && ((ci.fifth == FIFTH_PERFECT && s == 7) || (ci.fifth == FIFTH_FLAT && s == 6)
                || (ci.fifth == FIFTH_SHARP && s == 8));
        if (is3) { n = n - d + third; got3 = true; }
        else if (is5) { n = n - d + fifth; got5 = true; }
        bool dup = false;
        for (int k = 0; k < out.count; k++) dup |= out.notes[k] == (note)n;
        if (!dup && out.count < CHORD_MAX) out.notes[out.count++] = (note)n;
    }
    if (!got3 && out.count < CHORD_MAX) out.notes[out.count++] = (note)(low + third);
    if (!got5 && fifth >= 0 && (need_fifth || ci.fifth == FIFTH_NONE) && out.count < CHORD_MAX)
        out.notes[out.count++] = (note)(low + fifth);
    sort_notes(&out);
    return out;
}

/* intervals above the root, on the chain of fifths of the tuning */
static int p5(uint8_t edo)  { return edo_fifth(edo); }
static int d5(uint8_t edo)  { return 4 * edo_of(edo) - 6 * edo_fifth(edo); }   /* 6 fifths down */
static int a5(uint8_t edo)  { return 8 * edo_fifth(edo) - 4 * edo_of(edo); }   /* 8 fifths up   */

chord chord_to_major(chord c) { int e = edo_of(c.edo); return set_quality(c, major_third(e, edo_fifth(c.edo)), p5(c.edo), false); }
chord chord_to_minor(chord c) { int e = edo_of(c.edo); return set_quality(c, minor_third(e, edo_fifth(c.edo)), p5(c.edo), false); }
chord chord_to_sus2(chord c)  { int e = edo_of(c.edo); return set_quality(c, whole_tone(e, edo_fifth(c.edo)), p5(c.edo), false); }
chord chord_to_sus4(chord c)  { return set_quality(c, edo_of(c.edo) - edo_fifth(c.edo), p5(c.edo), false); }
chord chord_to_aug(chord c)   { int e = edo_of(c.edo); return set_quality(c, major_third(e, edo_fifth(c.edo)), a5(c.edo), true); }
chord chord_to_dim(chord c)   { int e = edo_of(c.edo); return set_quality(c, minor_third(e, edo_fifth(c.edo)), d5(c.edo), true); }

/* ------------------------------------------------------------------ */
/*  shimmer voicing                                                    */
/* ------------------------------------------------------------------ */

/* The bass stays; the other pitch classes spread over the next octave
 * and a half (an open voicing, no seconds crowding the middle); on top
 * the bass's 3rd and 4th harmonics (an octave and a fifth, two octaves
 * up), which ring like a shimmer reverb's octaves. Up to CHORD_MAX notes. */
chord chord_shimmer(chord c)
{
    if (!c.count) return c;
    int e = edo_of(c.edo);
    sort_notes(&c);
    int bass = c.notes[0];
    chord out = { .edo = c.edo };
    out.notes[out.count++] = (note)bass;
    int top = bass;
    for (int i = 1; i < c.count && out.count < CHORD_MAX - 2; i++) {
        int pc = mod(c.notes[i] - bass, e);
        if (!pc) continue;
        /* the lower notes of the chord go up an octave: spread, not clustered */
        int n = bass + pc + (pc < e / 2 ? e : 0);
        bool dup = false;
        for (int k = 0; k < out.count; k++) dup |= mod(out.notes[k] - n, e) == 0;
        if (dup) continue;
        out.notes[out.count++] = (note)n;
        if (n > top) top = n;
    }
    int twelfth = bass + e + edo_fifth(c.edo), double_oct = bass + 2 * e;
    if (twelfth > top && out.count < CHORD_MAX) out.notes[out.count++] = (note)twelfth;
    if (double_oct > top && out.count < CHORD_MAX) out.notes[out.count++] = (note)double_oct;
    sort_notes(&out);
    return out;
}
