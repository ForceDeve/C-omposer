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

/* ------------------------------------------------------------------ */
/*  walks: chord and note paths on the Tonnetz                         */
/* ------------------------------------------------------------------ */
/* A move string is read once into a flat list of steps:
 *
 *   chords:  P L R  (S = LPR slide, N = RLP, H = LPL hexatonic pole)
 *   notes:   5 (fifth)  M (major third)  m (minor third)
 *   both:    "3R" repeat, "(PL)" group, "-x" backwards, spaces ignored
 *
 * Backwards reverses a group's order and, for notes, flips each step's
 * direction; P, L, R, S, N and H undo themselves, so "-P" is "P". */

#define WALK_MAX 4096

typedef struct { char kind; signed char dir; } walk_step;
typedef struct { const char *src, *at; bool notes; walk_step *out; int n; bool bad; } walk_reader;

static void walk_error(walk_reader *r, const char *what)
{
    if (!r->bad) fprintf(stderr, "walk: %s in \"%s\" (at \"%s\")\n", what, r->src, r->at);
    r->bad = true;
}

static void walk_skip(walk_reader *r)
{
    while (*r->at == ' ' || *r->at == ',' || *r->at == '|' || *r->at == '\t') r->at++;
}

static void walk_seq(walk_reader *r, bool inner);

static void walk_item(walk_reader *r)
{
    bool back = false;
    if (*r->at == '-') { back = true; r->at++; }
    int count = 1;
    if (*r->at >= '0' && *r->at <= '9') {
        const char *d = r->at;
        int v = 0;
        while (*r->at >= '0' && *r->at <= '9' && v < 100000) v = v * 10 + (*r->at++ - '0');
        bool counted = *r->at == '(' || (*r->at && strchr(r->notes ? "Mm" : "PLRSNHplrsnh", *r->at));
        if (!counted) {                               /* a bare number: only "5", the fifth */
            if (!r->notes || r->at - d != 1 || *d != '5') {
                r->at = d;
                walk_error(r, r->notes ? "a count must come right before a move or a group (two fifths: \"5 5\" or \"2(5)\")"
                                       : "a count must come right before a move or a group");
                return;
            }
            if (r->n >= WALK_MAX) { walk_error(r, "too many steps"); return; }
            r->out[r->n++] = (walk_step){ '5', (signed char)(back ? -1 : 1) };
            return;
        }
        count = v;
    }
    int from = r->n;
    if (*r->at == '(') {
        r->at++;
        walk_seq(r, true);
        if (r->bad) return;
        if (*r->at != ')') { walk_error(r, "missing ')'"); return; }
        r->at++;
    } else {
        char k = *r->at;
        if (!r->notes && k >= 'a' && k <= 'z') k = (char)(k - 'a' + 'A');
        if (!k || !strchr(r->notes ? "Mm" : "PLRSNH", k)) {
            walk_error(r, r->notes ? "a note move is 5, M or m" : "a chord move is P, L, R, S, N or H");
            return;
        }
        r->at++;
        if (r->n >= WALK_MAX) { walk_error(r, "too many steps"); return; }
        r->out[r->n++] = (walk_step){ k, 1 };
    }
    if (back)                                         /* reversed, each step flipped */
        for (int i = from, j = r->n - 1; i <= j; i++, j--) {
            walk_step t = r->out[i];
            r->out[i] = r->out[j];
            r->out[j] = t;
            r->out[i].dir = (signed char)-r->out[i].dir;
            if (i != j) r->out[j].dir = (signed char)-r->out[j].dir;
        }
    int len = r->n - from;
    if (count == 0) { r->n = from; return; }
    if ((long)len * count > WALK_MAX - from) { walk_error(r, "too many steps"); return; }
    for (int k = 1; k < count; k++)
        for (int i = 0; i < len; i++) r->out[r->n++] = r->out[from + i];
}

static void walk_seq(walk_reader *r, bool inner)
{
    for (walk_skip(r); *r->at && !(inner && *r->at == ')') && !r->bad; walk_skip(r)) {
        if (*r->at == ')') { walk_error(r, "')' without '('"); return; }
        walk_item(r);
    }
}

static int walk_read(const char *moves, bool notes, walk_step *out)
{
    walk_reader r = { .src = moves ? moves : "", .at = moves ? moves : "", .notes = notes, .out = out };
    walk_seq(&r, false);
    return r.bad ? -1 : r.n;
}

/* The triad inside a chord: the chord itself if it is one, else the first
 * note (from the bass) with a perfect fifth and a major or minor third
 * above it, so C7's triad is C E G and its Bb rides along. */
static bool walk_triad(const chord *c, triad *t)
{
    if (read_triad(c, t)) return true;
    int pcs[CHORD_MAX], n = classes(c, pcs), e = edo_of(c->edo), f = edo_fifth(c->edo);
    int M = major_third(e, f), m = minor_third(e, f);
    for (int i = 0; i < c->count; i++) {
        int root = pc_of(c->notes[i], e);
        bool has5 = false, hasM = false, hasm = false;
        for (int j = 0; j < n; j++) {
            int d = mod(pcs[j] - root, e);
            has5 |= d == f;
            hasM |= d == M;
            hasm |= d == m;
        }
        if (has5 && (hasM || hasm)) {
            t->root = root;
            t->major = hasM;
            t->third = mod(root + (hasM ? M : m), e);
            t->fifth = mod(root + f, e);
            return true;
        }
    }
    return false;
}

static chord triad_move(chord c, const triad *t, char k)
{
    int e = edo_of(c.edo), f = edo_fifth(c.edo);
    switch (k) {
    case 'P': return shift_class(c, t->third, t->major ? -edo_chromatic(c.edo) : edo_chromatic(c.edo));
    case 'L': return t->major ? shift_class(c, t->root, -semitone(e, f)) : shift_class(c, t->fifth, semitone(e, f));
    case 'R': return t->major ? shift_class(c, t->fifth, whole_tone(e, f)) : shift_class(c, t->root, -whole_tone(e, f));
    }
    return c;
}

static chord walk_PLR(chord c, char k)
{
    triad t;
    if (!read_triad(&c, &t)) return c;               /* not a major or minor triad: stays */
    return triad_move(c, &t, k);
}

/* The root of three notes stacked in thirds (major, minor, diminished ...):
 * the one the others sit closest above. */
static int stack_root(const chord *c)
{
    int e = edo_of(c->edo), best = -1, best_span = INT_MAX;
    for (int i = 0; i < c->count; i++) {
        int r = pc_of(c->notes[i], e), span = 0;
        for (int j = 0; j < c->count; j++) { int d = mod(c->notes[j] - r, e); if (d > span) span = d; }
        if (span < best_span) { best_span = span; best = r; }
    }
    return best;
}

static chord walk_move(chord c, char k)
{
    switch (k) {
    case 'S': return walk_PLR(walk_PLR(walk_PLR(c, 'L'), 'P'), 'R');
    case 'N': return walk_PLR(walk_PLR(walk_PLR(c, 'R'), 'L'), 'P');
    case 'H': return walk_PLR(walk_PLR(walk_PLR(c, 'L'), 'P'), 'L');
    }
    return walk_PLR(c, k);
}

static bool same_classes(const chord *a, const chord *b)
{
    int pa[CHORD_MAX], pb[CHORD_MAX], na = classes(a, pa), nb = classes(b, pb);
    if (na != nb) return false;
    for (int i = 0; i < na; i++) {
        bool found = false;
        for (int j = 0; j < nb; j++) found |= pa[i] == pb[j];
        if (!found) return false;
    }
    return true;
}

static bool in_key(const chord *c, const scale *key)
{
    for (int i = 0; i < c->count; i++) if (!scale_has(key, c->notes[i])) return false;
    return true;
}

/* walk_safe's step: the move if it stays in the key; else the key's chord
 * (same size, stacked in thirds) nearest to where the move was heading,
 * never the chord it started from; ties go to the smaller voice motion. */
static chord safe_move(chord c, char k, const scale *key)
{
    chord want = walk_move(c, k);
    if (in_key(&want, key) && !same_classes(&want, &c)) return want;
    int pcs[CHORD_MAX], size = classes(&want, pcs), degrees = scale_size(key);
    if (size < 3) size = 3;
    if (size > degrees) size = degrees;
    chord best = c;
    int best_d = INT_MAX, best_m = INT_MAX;
    for (int d = 0; d < degrees; d++) {
        chord cand = chord_from_scale(key, d, size);
        if (same_classes(&cand, &c)) continue;
        int dist = chord_distance(&want, &cand, WHEEL_CHROMATIC);
        int motion = chord_distance(&c, &cand, WHEEL_CHROMATIC);
        if (dist < 0) continue;
        if (dist < best_d || (dist == best_d && motion < best_m)) { best = cand; best_d = dist; best_m = motion; }
    }
    return best_d == INT_MAX ? c : chord_lead(c, best);
}

chord chord_walk_ex(chord c, const char *moves, const scale *key, bool safe, int steps, bool stepped)
{
    static _Thread_local walk_step path[WALK_MAX];
    if (key && edo_of(key->edo) != edo_of(c.edo)) c = chord_to_edo(c, key->edo);
    int n = walk_read(moves, false, path);
    if (n <= 0) return c;
    if (!stepped) steps = n;
    bool back = steps < 0;
    long todo = back ? -(long)steps : steps;
    int e = edo_of(c.edo);

    /* The triad is found once, and the walk keeps track of it: the moves act
     * on it, and the other notes (sevenths, ninths ...) keep their interval
     * above its root, each moving the shortest way (C7 -L-> Em7, -P-> Cm7).
     * Re-reading every step could pick another triad (Am7 is also C6). */
    triad t;
    chord tri = c;
    int ext_iv[CHORD_MAX], next = 0;
    note ext[CHORD_MAX], ext_home[CHORD_MAX];
    if (c.count > 3 && walk_triad(&c, &t)) {
        tri.count = 0;
        for (int i = 0; i < c.count; i++) {
            int pc = pc_of(c.notes[i], e);
            if (pc == t.root || pc == t.third || pc == t.fifth) tri.notes[tri.count++] = c.notes[i];
            else { ext[next] = ext_home[next] = c.notes[i]; ext_iv[next++] = mod(pc - t.root, e); }
        }
    }
    long home = 0;
    for (int i = 0; i < tri.count; i++) home += tri.notes[i];
    int home_count = tri.count ? tri.count : 1;

    for (long i = 0; i < todo; i++) {
        char k = back ? path[n - 1 - i % n].kind : path[i % n].kind;
        tri = safe && key ? safe_move(tri, k, key) : walk_move(tri, k);
        /* Small steps can add up: the circle of fifths ("LR") comes home an
         * octave down. Past half an octave from home, the outermost voice
         * goes an octave back (a new inversion), so the walk keeps its
         * register forever. */
        for (int guard = 0; guard < 2 * CHORD_MAX && tri.count; guard++) {
            long sum = 0;
            for (int j = 0; j < tri.count; j++) sum += tri.notes[j];
            long drift = sum * home_count - home * tri.count;        /* mean drift, scaled */
            if (2 * labs(drift) <= (long)e * tri.count * home_count) break;
            int at = drift > 0 ? tri.count - 1 : 0, to = tri.notes[at] + (drift > 0 ? -e : e);
            if (to < 0 || to > 255) break;
            tri.notes[at] = (note)to;
            sort_notes(&tri);
        }
        if (!next) continue;
        int root = stack_root(&tri);                  /* extensions follow the root */
        for (int j = 0; j < next; j++) {
            int x = nearest(ext[j], mod(root + ext_iv[j], e), e);
            while (2 * (x - ext_home[j]) > e && x - e >= 0) x -= e;    /* each near its own home */
            while (2 * (ext_home[j] - x) > e && x + e <= 255) x += e;
            ext[j] = safe && key ? note_snap((note)x, key) : (note)x;
        }
    }
    c = tri;
    for (int j = 0; j < next; j++) {
        bool dup = false;
        for (int q = 0; q < c.count; q++) dup |= c.notes[q] == ext[j];
        if (!dup && c.count < CHORD_MAX) c.notes[c.count++] = ext[j];
    }
    sort_notes(&c);
    return c;
}

chord chord_walk(chord c, const char *moves) { return chord_walk_ex(c, moves, NULL, false, 0, false); }

note note_walk_ex(note n, const char *moves, uint8_t edo, const scale *key, bool safe, int steps, bool stepped)
{
    static _Thread_local walk_step path[WALK_MAX];
    if (key) edo = key->edo;
    int e = edo_of(edo), f = edo_fifth(edo), cnt = walk_read(moves, true, path);
    if (cnt <= 0) return n;
    if (!stepped) steps = cnt;
    bool back = steps < 0;
    long todo = back ? -(long)steps : steps;
    int lo = (int)n - e / 2, x = n;                   /* within half an octave of the start */
    for (long i = 0; i < todo; i++) {
        walk_step s = back ? path[cnt - 1 - i % cnt] : path[i % cnt];
        int dir = back ? -s.dir : s.dir;
        int size = s.kind == '5' ? f : s.kind == 'M' ? major_third(e, f) : minor_third(e, f);
        x += dir * size;
        while (x < lo) x += e;
        while (x >= lo + e) x -= e;
        if (safe && key) x = note_snap((note)(x < 0 ? 0 : x > 255 ? 255 : x), key);
    }
    return (note)(x < 0 ? 0 : x > 255 ? 255 : x);
}

note note_walk(note n, const char *moves, uint8_t edo) { return note_walk_ex(n, moves, edo, NULL, false, 0, false); }
