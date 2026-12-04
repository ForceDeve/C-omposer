/*
 * test_cm7.c — the Cm7 language: front end, interpreter, safety, library.
 */
#include "cm7lang.h"
#include "audio.h"
#include "music.h"
#include "voice.h"
#include "../src/cm7/cm7i.h"

#include <locale.h>
#include <stdlib.h>
#include <unistd.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++;              \
        printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* compile src, run fn, compare its number */
static void num(const char *src, const char *fn, double want, const char *what)
{
    cm7_program *p = cm7_compile(src, "t.cm7");
    double got = NAN;
    if (!cm7_ok(p)) CHECK(0, "%s: doesn't compile:\n%s", what, cm7_errors(p));
    else if (!cm7_call_number(p, fn, &got)) CHECK(0, "%s: stopped: %s", what, cm7_last_error(p));
    else CHECK(fabs(got - want) < 1e-9 * (1 + fabs(want)), "%s: got %.17g, want %.17g", what, got, want);
    cm7_free(p);
}

/* compile src: must fail with `needle` in the messages */
static void compile_error(const char *src, const char *needle, const char *what)
{
    cm7_program *p = cm7_compile(src, "t.cm7");
    CHECK(!cm7_ok(p) && strstr(cm7_errors(p), needle), "%s: want an error with \"%s\", got:\n%s", what, needle, cm7_errors(p));
    cm7_free(p);
}

/* compile src, run fn: must stop with `needle` (and never crash) */
static void runtime_error(const char *src, const char *fn, const char *needle, const char *what)
{
    cm7_program *p = cm7_compile(src, "t.cm7");
    double got;
    if (!cm7_ok(p)) { CHECK(0, "%s: doesn't compile:\n%s", what, cm7_errors(p)); cm7_free(p); return; }
    bool ok = cm7_call_number(p, fn, &got);
    CHECK(!ok && strstr(cm7_last_error(p), needle), "%s: want \"%s\", got %s", what, needle, ok ? "no error" : cm7_last_error(p));
    cm7_free(p);
}

static void test_basics(void)
{
    num("int f() { return 6 * 7; }", "f", 42, "arithmetic");
    num("int fib(int n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); } int f() { return fib(20); }", "f", 6765, "recursion");
    num("float f() { return 1 / 4.0 + sqrt(16); }", "f", 4.25, "floats and the library");
    num("int f() { int s = 0; for (int i = 0; i < 10; i++) { if (i == 3) continue; if (i == 8) break; s += i; } return s; }", "f", 25, "for/continue/break");
    num("int f() { int s = 0; repeat (5) s += 2; return s; }", "f", 10, "repeat");
    num("int f() { int i = 0, s = 0; do { s += i; i++; } while (i < 4); return s; }", "f", 6, "do/while");
    num("int f() { int s = 0; switch (2) { case 1: s += 1; case 2: s += 2; case 3: s += 3; break; default: s = 99; } return s; }", "f", 5, "switch falls through");
    num("int g() { return h(); } int h() { return 7; } int f() { return g(); }", "f", 7, "use before definition");
    num("float add3(float a, float b, float c) { return a * 100 + b * 10 + c; } float one() { float t = 1; return t; }\n"
        "float two() { float u = 2, w = 0; return u + w; } float f() { return add3(one(), two(), one() + two()); }",
        "f", 123, "calls as arguments of a call");
    /* shapes the JIT compiles its own way (struct values, inlining, maths memo) */
    num("struct p2 { float a, b; }; p2 mk(float a, float b) { p2 s = { a, b }; return s; }\n"
        "p2 add(p2 x, p2 y) { p2 s = { x.a + y.a, x.b + y.b }; return s; }\n"
        "float f() { p2 r = add(mk(1, 2), mk(10, 20)); r = add(r, r); return r.a * 100 + r.b; }",
        "f", 2244, "structs given back and passed on");
    num("int g(int n) { for (int i = 0; i < 10; i++) if (i * i >= n) return i; return -1; }\n"
        "int f() { return g(50) * 100 - g(1000); }", "f", 801, "return from inside a loop of a called function");
    num("float sq(float x) { return x * x; } float h(float a, float b) { float t = sq(a) + sq(b); return t; }\n"
        "float f() { return h(sq(2), h(1, 2)); }", "f", 41, "calls inside the arguments of calls");
    num("float f() { float s = 0; for (int i = 0; i < 4; i++) s += pow(2, 3) + pow(2, i) + cos(i * 0); return s; }",
        "f", 51, "the same maths again, and changing");
    num("#define N 4\nint f() { int a[N] = { 1, 2, 3 }; return a[0] + a[2] + a[3] + len(a); }", "f", 8, "#define, arrays, zero fill, len");
    num("int f() { int m[2][3] = { { 1, 2, 3 }, { 4, 5, 6 } }; return m[1][2] * 10 + m[0][1]; }", "f", 62, "2-D arrays");
    num("struct pt { int x, y; }; int f() { pt a = { .y = 2, .x = 1 }; pt b = a; b.x = 9; return a.x * 10 + b.x; }", "f", 19, "structs are values");
    num("int f() { int a[3] = { 1, 2, 3 }; int b[3] = a; b[0] = 7; return a[0]; }", "f", 1, "arrays are values");
    num("uint32_t h(uint32_t x) { x ^= x >> 15; x *= 0x2c1b3c6du; return x; } int f() { return h(123456789u); }", "f",
        (double)(uint32_t)((123456789u ^ (123456789u >> 15)) * 0x2c1b3c6du), "uint32_t wraps like C");
    num("int f() { int x = 9223372036854775807; x++; return x < 0; }", "f", 1, "int overflow wraps");
    num("int f() { string s = \"ab\"; return (s == \"ab\") * 10 + s[1]; }", "f", 10 + 'b', "strings");
}

static void test_music(void)
{
    num("int f() { return distance(C4, G4); }", "f", 5, "distance on the chromatic wheel");
    num("int f() { return distance(C4, G4, WHEEL_FIFTHS); }", "f", 1, "default argument overridden");
    num("int f() { chord c = make_chord(\"C\"); chord d = c + 2; return d.notes[0]; }", "f", 62, "chord + int");
    num("int f() { return G4 - C4; }", "f", 7, "note - note is an interval");
    num("int f() { note n = C4 + 7; return n; }", "f", 67, "note + int is a note");
    num("int f() { tempo(120bpm); uint32_t t = 1b + 250ms; return t; }", "f", 1440, "durations: beats + clock time");
    num("float f() { tempo(60bpm); return 2b; }", "f", 2.0, "a duration as seconds");
    num("int f() { part a = part_new(1b); part_note(&a, 0, 1b, C4); part b = a; part_note(&b, 0, 1b, E4); return a.count * 10 + b.count; }",
        "f", 12, "copying a part then changing the copy leaves the first alone");
    num("int f() { part p; part_note(&p, 0, 1b, C4); return p.count; }", "f", 1, "a part starts empty");
    num("int f() { part p = part_new(1b); part_note(&p, 0, 1b, C4); part *q = &p; q->events[0].velocity = 7; return p.events[0].velocity; }",
        "f", 7, "pointers to parts");
}

static void test_safety(void)
{
    runtime_error("int f() { int a[3]; int i = 5; return a[i]; }", "f", "outside the array", "array bounds");
    runtime_error("int f() {\n int x = 0;\n return 10 / x;\n}", "f", "t.cm7:3: division by zero", "division by zero, with the line");
    runtime_error("struct n { int v; }; int f() { n *p = NULL; return p->v; }", "f", "NULL", "following NULL");
    runtime_error("int r(int n) { return r(n + 1); } int f() { return r(0); }", "f", "recursion", "endless recursion");
    runtime_error("int f() { int a[2]; int *p = &a[0]; return p[2]; }", "f", "outside", "pointer bounds");
    runtime_error("float f() { keep float y = 3; return y; }", "f", "inside a voice", "keep outside a voice");
    num("int *mk() { int x = 41; return &x; } int f() { int *p = mk(); return *p + 1; }", "f", 42,
        "a pointer to a local keeps it alive");
    compile_error("int f() { int *p; return p + 1; }", "no pointer arithmetic", "no pointer arithmetic");
    compile_error("int f() { float *p; int *q = p; return 0; }", "wants a int*", "no pointer casts");
    compile_error("int f() { return nope; }", "nope isn't defined", "undefined names");
    compile_error("int f() { chord c = 3; return 0; }", "wants a chord", "type mismatch");
    compile_error("int f() { return 1 }", "expected ';'", "syntax error");
    compile_error("void f() { part_note(1, 2); }", "takes", "wrong argument count");
}

/* the prelude's structs must be the engine's, byte for byte */
static void test_layouts(void)
{
    cm7_program *p = cm7_compile("", "t.cm7");
    CHECK(cm7_ok(p), "empty program: %s", cm7_errors(p));
    struct { const char *n; int size; } st[] = {
        { "chord", sizeof(chord) }, { "scale", sizeof(scale) }, { "note_event", sizeof(note_event) },
        { "envelope", sizeof(envelope) }, { "osc_params", sizeof(osc_params) }, { "synth_patch", sizeof(synth_patch) },
        { "drum_kit", sizeof(drum_kit) }, { "stereo", sizeof(stereo) }, { "instrument", sizeof(instrument) },
    };
    for (size_t i = 0; i < sizeof st / sizeof st[0]; i++) {
        Type *t = program_type(p, st[i].n);
        CHECK(t && t->size == st[i].size, "%s: Cm7 says %d bytes, C says %d", st[i].n, t ? t->size : -1, st[i].size);
    }
    Type *sp = program_type(p, "synth_patch");
    for (int i = 0; sp && i < sp->nfields; i++) {
        if (!strcmp(sp->fields[i].name, "pan")) CHECK(sp->fields[i].off == (int)offsetof(synth_patch, pan), "synth_patch.pan offset");
        if (!strcmp(sp->fields[i].name, "amp_env")) CHECK(sp->fields[i].off == (int)offsetof(synth_patch, amp_env), "synth_patch.amp_env offset");
    }
    Type *vs = program_type(p, "voice_state");
    for (int i = 0; vs && i < vs->nfields; i++) {
        if (!strcmp(vs->fields[i].name, "knob")) CHECK(vs->fields[i].off == (int)offsetof(voice_state, knob), "voice_state.knob offset");
        if (!strcmp(vs->fields[i].name, "t")) CHECK(vs->fields[i].off == (int)offsetof(voice_state, t), "voice_state.t offset");
        if (!strcmp(vs->fields[i].name, "done")) CHECK(vs->fields[i].off == (int)offsetof(voice_state, done), "voice_state.done offset");
    }
    cm7_free(p);
}

static void test_sound(void)
{
    /* a song, a voice with keep, a stereo voice: render and look */
    const char *src =
        "float counter(voice v) { keep int n = 0; n++; return n == 200 ? 1.0 : 0.0; }\n"
        "stereo wide(voice v) { return stereo_scale(unison(WAVE_SAW, v->hz, 5, 30, 1), adsr(0.01, 0.1, 0.8, 0.1) * 0.2); }\n"
        "sound song(void) { part p = part_new(1b); part_note(&p, 0, 1b, A4); return synth(counter, p); }\n"
        "sound pad(void) { return synth(wide, one_chord(make_chord(\"Am7\"), 2b)); }\n";
    cm7_program *p = cm7_compile(src, "t.cm7");
    CHECK(cm7_ok(p), "voice program: %s", cm7_errors(p));
    sound s;
    if (cm7_ok(p) && cm7_render(p, "song", &s)) {
        uint32_t at = 0;
        for (uint32_t i = 0; i < s.frames; i++) if (fabsf(s.l[i]) > fabsf(s.l[at])) at = i;
        CHECK(at >= 98 && at <= 101, "keep counted to 200 samples at frame %u, want ~100", at);
        sound_free(&s);
    } else CHECK(0, "render song: %s", cm7_last_error(p));
    if (cm7_ok(p) && cm7_render(p, "pad", &s)) {
        double side = 0, mid = 0;
        for (uint32_t i = 0; i < s.length; i++) { side += fabsf(s.l[i] - s.r[i]); mid += fabsf(s.l[i] + s.r[i]); }
        CHECK(s.length == ticks_to_frames(BEATS(2)) && side > 0.05 * mid, "stereo voice: length %u, side/mid %.3f", s.length, side / mid);
        sound_free(&s);
    } else CHECK(0, "render pad: %s", cm7_last_error(p));
    cm7_free(p);
}

/* Voices that only read globals play their notes at the same time; any
 * way of writing one (=, ++, +=, a field, an element, a pointer to it,
 * in a function the voice calls) keeps them one at a time, in order. */
static void test_voice_globals(void)
{
    const char *src =
        "float table[2] = { 0.25, 0.5 };\n"
        "int count; int gi = 1; float gs[3]; float arr[4]; float esc[2];\n"
        "typedef struct { float a; } box; box gb;\n"
        "void bump(void) { count += 1; }\n"
        "void fill(float *x) { x[0] = 1; }\n"
        "float reader(voice v)   { float loc[2]; loc[gi] = table[v->index & 1]; return loc[gi]; }\n"
        "float incr(voice v)     { count++; return 0; }\n"
        "float field(voice v)    { gb.a = 1; return 0; }\n"
        "float element(voice v)  { arr[v->index & 3] = 1; return 0; }\n"
        "float pointer(voice v)  { fill(esc); return 0; }\n"
        "float callee(voice v)   { bump(); return 0; }\n"
        "float op(voice v)       { gs[1] *= 2; return 0; }\n"
        "part four(void) { part p = part_new(1b); for (int i = 0; i < 4; i++) part_note(&p, 0, 1b, A4); return p; }\n"
        "sound song(void) {\n"
        "    sound s = synth(reader, four());\n"
        "    table[0] = 9; table[1] = 9;           /* after synth(): the voice keeps what it saw */\n"
        "    return s;\n"
        "}\n"
        "sound writers(void) {\n"
        "    sound s = synth(incr, four()); s = mix(s, synth(field, four())); s = mix(s, synth(element, four()));\n"
        "    s = mix(s, synth(pointer, four())); s = mix(s, synth(callee, four())); return mix(s, synth(op, four()));\n"
        "}\n";
    cm7_program *p = cm7_compile(src, "t.cm7");
    CHECK(cm7_ok(p), "globals program: %s", cm7_errors(p));
    if (!cm7_ok(p)) { cm7_free(p); return; }
    sound s;
    if (cm7_render(p, "song", &s)) {
        /* two notes play 0.25 and two 0.5, all at once: 1.5 once the filter settles */
        float mid = s.l[s.frames / 2];
        CHECK(fabsf(mid - 1.5f) < 1e-3f, "read-only voice, 4 notes at once: %g, want 1.5", mid);
        sound_free(&s);
    } else CHECK(0, "render song: %s", cm7_last_error(p));
    if (cm7_render(p, "writers", &s)) sound_free(&s);
    else CHECK(0, "render writers: %s", cm7_last_error(p));
    Func *f = program_find(p, "reader");
    CHECK(f && f->vg_ro, "reader only reads its globals");
    const char *w[] = { "incr", "field", "element", "pointer", "callee", "op" };
    for (int i = 0; i < 6; i++) {
        f = program_find(p, w[i]);
        CHECK(f && f->vg_state == 2 && !f->vg_ro, "%s writes a global: its notes must play in turn", w[i]);
    }
    cm7_free(p);
}

/* Effects written in Cm7: a voice reading v->in, streamed */
static void test_effects(void)
{
    const char *src =
        "float tone(voice v) { return sine(v->hz) * adsr(0.01, 0.1, 0.6, 0.1) * 0.3; }\n"
        "stereo half(voice v) { return stereo_scale(v->in, 0.5); }\n"
        "float late(voice v) { keep float prev = 0; float y = prev; prev = v->in.l; return y; }\n"
        "sound plain(void) { part p = part_new(1b); part_note(&p, 0, 1b, A4); part_note(&p, 0, 1b, E5);\n"
        "    return sound_pan(synth(tone, p), 0.3); }\n"
        "sound halved(void) { return effect(plain(), half); }\n"
        "sound delayed(void) { return effect(plain(), late); }\n"
        "sound tailed(void) { instrument fx = { .voice_stereo = half }; fx.tail = 0.5; return effect(plain(), fx); }\n";
    cm7_program *p = cm7_compile(src, "t.cm7");
    CHECK(cm7_ok(p), "effects program: %s", cm7_errors(p));
    if (!cm7_ok(p)) { cm7_free(p); return; }
    sound a, b;
    if (cm7_render(p, "plain", &a)) {
        if (cm7_render(p, "halved", &b)) {
            bool same = b.frames == a.frames;
            for (uint32_t i = 0; same && i < a.frames; i++) same = b.l[i] == a.l[i] * 0.5f && b.r[i] == a.r[i] * 0.5f;
            CHECK(same, "a stereo effect sees every sample: exactly half (%u vs %u frames)", b.frames, a.frames);
            sound_free(&b);
        } else CHECK(0, "render halved: %s", cm7_last_error(p));
        if (cm7_render(p, "delayed", &b)) {
            bool same = b.frames == a.frames && b.l[0] == 0 && b.r[0] == 0;
            for (uint32_t i = 1; same && i < a.frames; i++) same = b.l[i] == a.l[i - 1] && b.r[i] == a.r[i - 1];
            CHECK(same, "a mono effect runs on each side, keep holds across samples: one sample late");
            sound_free(&b);
        } else CHECK(0, "render delayed: %s", cm7_last_error(p));
        if (cm7_render(p, "tailed", &b)) {
            CHECK(b.frames == a.frames + audio.rate / 2, "its tail plays on: %u frames, want %u", b.frames, a.frames + audio.rate / 2);
            sound_free(&b);
        } else CHECK(0, "render tailed: %s", cm7_last_error(p));
        sound_free(&a);
    } else CHECK(0, "render plain: %s", cm7_last_error(p));
    cm7_free(p);
}

/* the strongest frequency within +-60 cents of hz, in cents (0.5 c steps), over [a, a+n) */
static double peak_cents(const sound *s, uint32_t a, uint32_t n, double hz)
{
    double best = -1, at = 0;
    for (int k = -120; k <= 120; k++) {
        double f = hz * pow(2, k / 2400.0), w = 2 * M_PI * f / audio.rate, c = 2 * cos(w), s1 = 0, s2 = 0;
        for (uint32_t i = 0; i < n && a + i < s->frames; i++) {
            double h = 0.5 - 0.5 * cos(2 * M_PI * i / n);
            double s0 = (s->l[a + i] + s->r[a + i]) * h + c * s1 - s2; s2 = s1; s1 = s0;
        }
        double m = s1 * s1 + s2 * s2 - c * s1 * s2;
        if (m > best) { best = m; at = k / 2.0; }
    }
    return at;
}
static double level_at(const sound *s, uint32_t a, uint32_t n, double hz)
{
    double w = 2 * M_PI * hz / audio.rate, c = 2 * cos(w), s1 = 0, s2 = 0;
    for (uint32_t i = 0; i < n && a + i < s->frames; i++) {
        double h = 0.5 - 0.5 * cos(2 * M_PI * i / n);
        double s0 = (s->l[a + i] + s->r[a + i]) * h + c * s1 - s2; s2 = s1; s1 = s0;
    }
    return sqrt(fabs(s1 * s1 + s2 * s2 - c * s1 * s2));
}

/* level of a stretch (seconds), dB */
static double rms_db(const sound *s, double a, double b)
{
    uint32_t i0 = (uint32_t)(a * audio.rate), i1 = (uint32_t)(b * audio.rate);
    double e = 0;
    uint32_t n = 0;
    for (uint32_t i = i0; i < i1 && i < s->frames; i++, n++) e += 0.25 * (s->l[i] + s->r[i]) * (s->l[i] + s->r[i]);
    return 10 * log10(n ? e / n + 1e-30 : 1e-30);
}
/* how bright a stretch is: the energy of its 2nd difference over its energy, dB */
static double bright_db(const sound *s, double a, double b)
{
    uint32_t i0 = (uint32_t)(a * audio.rate) + 1, i1 = (uint32_t)(b * audio.rate);
    double e = 0, h = 0;
    for (uint32_t i = i0; i + 1 < i1 && i + 1 < s->frames; i++) {
        double x = 0.5 * (s->l[i] + s->r[i]), d = 0.5 * (s->l[i + 1] + s->r[i + 1]) - 2 * x + 0.5 * (s->l[i - 1] + s->r[i - 1]);
        e += x * x; h += d * d;
    }
    return 10 * log10((h + 1e-30) / (e + 1e-30));
}

/* modal_ir: each mode's peak gain is what was asked, at each side */
static void test_modal(void)
{
    modal_bank b = { 0 };
    b.n = 2;
    b.hz[0] = 1000; b.q[0] = 50; b.gl[0] = 0.5f; b.gr[0] = 0.25f;
    b.hz[1] = 3000; b.q[1] = 30; b.gl[1] = -0.2f; b.gr[1] = 0.4f;
    b.direct_l = 0; b.direct_r = 0;
    sound ir = modal_ir(&b, 0.4f);
    CHECK(ir.frames == (uint32_t)(0.4f * audio.rate), "modal_ir: %u frames", ir.frames);
    double worst = 0;
    for (int k = 0; k < 2; k++) {
        double w = 2 * M_PI * b.hz[k] / audio.rate;
        for (int side = 0; side < 2; side++) {
            const float *x = side ? ir.r : ir.l;
            double c = 0, sn = 0;
            for (uint32_t i = 0; i < ir.frames; i++) { c += x[i] * cos(w * i); sn += x[i] * sin(w * i); }
            double want = fabs(side ? b.gr[k] : b.gl[k]);
            worst = fmax(worst, fabs(20 * log10(hypot(c, sn) / want)));
        }
    }
    CHECK(worst < 1.0, "modal_ir: modes peak at their gains (worst %.2f dB off)", worst);
    sound_free(&ir);
}

/* fx_convolve: the same as convolving directly, both channels, any length */
static void test_convolve(void)
{
    uint32_t n = 3000, m = 1300;
    sound x = sound_new(n), ir = sound_new(m);
    uint32_t seed = 1;
    for (uint32_t i = 0; i < n; i++) {
        seed = seed * 1664525u + 1013904223u; x.l[i] = (seed >> 8) / 8388608.0f - 1;
        seed = seed * 1664525u + 1013904223u; x.r[i] = (seed >> 8) / 8388608.0f - 1;
    }
    for (uint32_t i = 0; i < m; i++) {
        seed = seed * 1664525u + 1013904223u; ir.l[i] = ((seed >> 8) / 8388608.0f - 1) * expf(-(float)i / 300);
        seed = seed * 1664525u + 1013904223u; ir.r[i] = ((seed >> 8) / 8388608.0f - 1) * expf(-(float)i / 200);
    }
    sound xc = sound_copy(&x), irc = sound_copy(&ir);
    sound y = fx_convolve(xc, irc, 0.7f, 0.3f);
    CHECK(sound_materialize(&y) && y.frames >= n + m - 1, "convolve: %u frames, want %u", y.frames, n + m - 1);
    double worst = 0, peak = 0;
    for (uint32_t t = 0; t < n + m - 1 && t < y.frames; t++) {
        double wl = 0, wr = 0;
        for (uint32_t k = 0; k < m; k++) {
            if (k > t || t - k >= n) continue;
            double mid = 0.5 * ((double)x.l[t - k] + x.r[t - k]);
            wl += mid * ir.l[k]; wr += mid * ir.r[k];
        }
        double el = 0.3 * (t < n ? x.l[t] : 0) + 0.7 * wl, er = 0.3 * (t < n ? x.r[t] : 0) + 0.7 * wr;
        worst = fmax(worst, fmax(fabs(el - y.l[t]), fabs(er - y.r[t])));
        peak = fmax(peak, fmax(fabs(el), fabs(er)));
    }
    CHECK(worst < 1e-5 * peak * 100, "convolve matches direct convolution: worst error %.2g of peak %.2g (%.0f dB)", worst, peak, 20 * log10(worst / peak));
    sound_free(&y); sound_free(&x); sound_free(&ir);
}

/* humanize(): timing a person's way; 1 = within a tick */
static void test_humanize(void)
{
    const char *src =
        "part grid(void) { tempo(120bpm); part p = part_new(0);\n"
        "    for (int i = 0; i < 1000; i++) part_note(&p, 1bar + i * 0.25b, 0.25b, C4, 90); return p; }\n"
        "int worst(float t) { part p = grid(); part h = humanize(p, t, 3); int w = 0;\n"
        "    for (int i = 0; i < 1000; i++) { int d = (int)h.events[i].start - (int)p.events[i].start;\n"
        "        int v = (int)h.events[i].velocity - 90; if (d < 0) d = -d; if (v < 0) v = -v; if (d > w) w = d; if (v > w) w = v; }\n"
        "    return w; }\n"
        "int perfect(void) { return worst(1); }\n"
        "float spread_ms(float t, int lag) { part p = grid(); part h = humanize(p, t, 3); double s = 0, c = 0;\n"
        "    for (int i = 0; i < 1000; i++) { double d = (int)h.events[i].start - (int)p.events[i].start; s += d * d; }\n"
        "    for (int i = 0; i + lag < 1000; i++) c += ((int)h.events[i].start - (int)p.events[i].start) * (double)((int)h.events[i + lag].start - (int)p.events[i + lag].start);\n"
        "    return lag ? c / s : sqrt(s / 1000) * 1000.0 / 1920; }\n"
        "int good_player(void) { float s = spread_ms(0.5, 0); return s > 7 && s < 14; }\n"
        "int drifts(void) { return spread_ms(0.5, 1) > 0.2; }\n"
        "int same_twice(void) { part p = grid(); part a = humanize(p, 0.3); part b = humanize(p, 0.3);\n"
        "    for (int i = 0; i < 1000; i++) if (a.events[i].start != b.events[i].start) return 0; return 1; }\n";
    num(src, "perfect", 1, "humanize(p, 1): no note more than a tick or a velocity step off");
    num(src, "good_player", 1, "humanize(p, 0.5): a timing spread of about 10 ms");
    num(src, "drifts", 1, "humanize: neighbouring notes drift together (1/f, not independent jitter)");
    num(src, "same_twice", 1, "humanize: the same part humanizes the same way every time");
}

/* #include <guitar>, and the library itself */
static void test_guitar(void)
{
    /* the frets of a shape as one number: (fret + 1) per string, low E first */
    const char *shapes =
        "#include <guitar>\n"
        "int frets(string name) { guitar g = acoustic(); int f[6]; if (!voicing(&g, name, f)) return -1;\n"
        "    int n = 0; for (int s = 0; s < 6; s++) n = n * 10 + f[s] + 1; return n; }\n"
        "int g_major(void) { return frets(\"G\"); }\n"
        "int b_minor(void) { return frets(\"Bm\"); }\n"
        "int e_power(void) { return frets(\"E5\"); }\n"
        "int on(guitar *g, string name) { int f[6]; if (!voicing(g, name, f)) return -1; int n = 0; for (int s = 0; s < 6; s++) n = n * 10 + f[s] + 1; return n; }\n"
        "int b_flat(void) { return frets(\"Bb\"); }\n"
        "int d_over_fs(void) { return frets(\"D/F#\"); }\n"
        "int f_maj7(void) { return frets(\"Fmaj7\"); }\n"
        "int capo_a(void) { guitar g = acoustic(); capo(&g, 2); return on(&g, \"A\"); }\n"
        "int drop_d(void) { guitar g = acoustic(); tune(&g, TUNING_DROP_D); return on(&g, \"D\"); }\n"
        "int open_g(void) { guitar g = acoustic(); tune(&g, TUNING_OPEN_G); return on(&g, \"G\"); }\n";
    num(shapes, "g_major", 431114, "G is 3 2 0 0 0 3");
    num(shapes, "b_minor", 35543, "Bm is the barre x 2 4 4 3 2");
    num(shapes, "e_power", 133000, "E5 is a power chord 0 2 2 x x x");
    num(shapes, "b_flat", 24442, "Bb is the barre x 1 3 3 3 1 (not x 1 0 3 3 1)");
    num(shapes, "d_over_fs", 301343, "D/F# has its F# in the bass: 2 x 0 2 3 2");
    num(shapes, "f_maj7", 4321, "Fmaj7 is x x 3 2 1 0");
    num(shapes, "capo_a", 431114, "A under capo 2 is the G shape");
    num(shapes, "drop_d", 111343, "D in drop D: 0 0 0 2 3 2");
    num(shapes, "open_g", 11111, "G in open G: the open strings (x 0 0 0 0 0)");
    compile_error("#include <nope>\nint f(void) { return 0; }\n", "there is no standard library <nope>", "an unknown library");

    /* #include "file.cm7": next to the song */
    char dir[] = "/tmp/cm7incXXXXXX", path[64];
    if (mkdtemp(dir)) {
        snprintf(path, sizeof path, "%s/lib.cm7", dir);
        FILE *f = fopen(path, "w");
        if (f) { fputs("typedef struct { int x; } thing;\nint seven(void) { return 7; }\n", f); fclose(f); }
        snprintf(path, sizeof path, "%s/song.cm7", dir);
        cm7_program *p = cm7_compile("#include \"lib.cm7\"\nint f(void) { thing t = { seven() }; return t.x; }\n", path);
        double got = 0;
        CHECK(cm7_ok(p) && cm7_call_number(p, "f", &got) && got == 7, "#include \"lib.cm7\" (its types too): %s", cm7_errors(p));
        cm7_free(p);
        snprintf(path, sizeof path, "%s/lib.cm7", dir);
        remove(path);
        rmdir(dir);
    }

    const char *src =
        "#include <guitar>\n"
        "sound open_a(guitar g) { tempo(120bpm); pick(&g, 1, 0, 0, 100); finish(&g, 4b, 0); return perform(&g); }\n"
        "sound ac(void) { return open_a(acoustic()); }\n"
        "sound neck(void) { return open_a(electric(PICKUP_NECK)); }\n"
        "sound bridge(void) { return open_a(electric(PICKUP_BRIDGE)); }\n"
        "sound bent(void) { tempo(120bpm); guitar g = electric(PICKUP_NECK);\n"
        "    tab(&g, 0, 1b, \"e|----|\\nB|----|\\nG|5b7-|\"); finish(&g, 6b, 0); return perform(&g); }\n";
    cm7_program *p = cm7_compile(src, "t.cm7");
    CHECK(cm7_ok(p), "guitar program: %s", cm7_errors(p));
    if (!cm7_ok(p)) { cm7_free(p); return; }
    sound a, b;
    uint32_t r = audio.rate;
    if (cm7_render(p, "ac", &a)) {
        float pk = 0;
        bool finite = true;
        for (uint32_t i = 0; i < a.frames; i++) { finite &= isfinite(a.l[i]) && isfinite(a.r[i]); pk = fmaxf(pk, fmaxf(fabsf(a.l[i]), fabsf(a.r[i]))); }
        CHECK(finite && pk > 0.05f && pk < 0.8f, "an acoustic note: finite, a sane level (peak %.3f)", pk);
        double c = peak_cents(&a, r / 2, r, 110);
        CHECK(fabs(c) <= 4, "the open A is in tune: %+.1f cents", c);
        if (cm7_render(p, "ac", &b)) {
            CHECK(b.frames == a.frames && !memcmp(a.l, b.l, a.frames * sizeof *a.l), "the same note renders the same bits");
            sound_free(&b);
        }
        sound_free(&a);
    } else CHECK(0, "render ac: %s", cm7_last_error(p));
    if (cm7_render(p, "neck", &a) && cm7_render(p, "bridge", &b)) {
        /* a neck pickup sits near a node of the 4th harmonic; the bridge one hears it strongly */
        double n4 = level_at(&a, r / 4, r / 2, 440) / level_at(&a, r / 4, r / 2, 110);
        double b4 = level_at(&b, r / 4, r / 2, 440) / level_at(&b, r / 4, r / 2, 110);
        CHECK(20 * log10(b4 / n4) > 10, "the bridge pickup hears the 4th harmonic more than the neck: %+.1f dB", 20 * log10(b4 / n4));
        sound_free(&a);
        sound_free(&b);
    } else CHECK(0, "render pickups: %s", cm7_last_error(p));
    if (cm7_render(p, "bent", &a)) {
        double before = peak_cents(&a, r / 10, r / 4, 261.63), after = peak_cents(&a, (uint32_t)(1.2 * r), r / 2, 293.66);
        CHECK(fabs(before) <= 8 && fabs(after) <= 8, "a bend from C4 lands on D4: %+.1f c then %+.1f c", before, after);
        sound_free(&a);
    } else CHECK(0, "render bent: %s", cm7_last_error(p));
    cm7_free(p);

    /* sympathetic strings: a fretted A, stopped after a second. The open
     * strings that share its partials ring on; not when sympathy is off,
     * nor when the hand holds them all quiet */
    const char *sym =
        "#include <guitar>\n"
        "sound fretted_a(float amount) { tempo(60bpm); guitar g = acoustic(); sympathy(&g, amount);\n"
        "    pick(&g, 0, 5, 0, 100); mute(&g, 0, 1b); finish(&g, 4b, 0); return perform(&g); }\n"
        "sound on(void) { return fretted_a(1); }\n"
        "sound off(void) { return fretted_a(0); }\n"
        "sound held(void) { tempo(60bpm); guitar g = acoustic(); pick(&g, 0, 5, 0, 100);\n"
        "    for (int s = 1; s < 6; s++) ghost(&g, s, 0, 1);\n"
        "    mute(&g, 0, 1b); finish(&g, 4b, 0); return perform(&g); }\n"
        "sound strum_at(float mm) { tempo(60bpm); guitar g = acoustic(); action(&g, mm);\n"
        "    int e[6] = { 0, 2, 2, 1, 0, 0 }; strum(&g, e, 0, DOWN, 120); finish(&g, 3b); return perform(&g); }\n"
        "sound normal(void) { return strum_at(2.3); }\n"
        "sound low(void) { return strum_at(1.2); }\n"
        "sound cab(void) { return cab_ir(CAB_4X12); }\n"
        "sound let_go(bool open, bool hand) { tempo(60bpm); guitar g = acoustic(); pick(&g, 3, open ? 0 : 5, 0, 90);\n"
        "    if (hand) mute(&g, 3, 1b); else mute_all(&g, 1b); finish(&g, 3b, 2b); return perform(&g); }\n"
        "sound lifted(void) { return let_go(false, true); }\n"
        "sound stopped(void) { return let_go(false, false); }\n"
        "sound open_let(void) { return let_go(true, true); }\n"
        "sound open_stopped(void) { return let_go(true, false); }\n"
        "sound rung(void) { tempo(120bpm); guitar g = acoustic(); strum(&g, \"G\", 0, DOWN, 100); finish(&g, 2b, 3b); return perform(&g); }\n";
    p = cm7_compile(sym, "s.cm7");
    CHECK(cm7_ok(p), "sympathy program: %s", cm7_errors(p));
    if (!cm7_ok(p)) { cm7_free(p); return; }
    sound c;
    if (cm7_render(p, "on", &a) && cm7_render(p, "off", &b) && cm7_render(p, "held", &c)) {
        double ra = rms_db(&a, 1.1, 1.5) - rms_db(&a, 0.1, 0.9);
        double rb = rms_db(&b, 1.1, 1.5) - rms_db(&b, 0.1, 0.9);
        double rc = rms_db(&c, 1.1, 1.5) - rms_db(&c, 0.1, 0.9);
        CHECK(ra > -30 && ra < -10, "the open strings ring on after a fretted A: %.1f dB", ra);
        CHECK(rb < -45 && rc < -45, "not with sympathy off (%.1f dB), nor with the strings held (%.1f dB)", rb, rc);
        double a2 = level_at(&a, (uint32_t)(1.2 * r), r, 220), e1 = level_at(&a, (uint32_t)(1.2 * r), r, 82.41);
        CHECK(20 * log10(a2 / e1) > 20, "what rings is the A's partials, not the low E's: %+.1f dB", 20 * log10(a2 / e1));
        sound_free(&a); sound_free(&b); sound_free(&c);
    } else CHECK(0, "render sympathy: %s", cm7_last_error(p));

    /* the music ends where finish() says; the ring is a tail past it */
    if (cm7_render(p, "rung", &a)) {
        CHECK(a.length == r && a.frames > 2 * r, "a guitar's length is finish()'s (%.2f s), its ring a tail (%.2f s)", a.length / (double)r, a.frames / (double)r);
        sound_free(&a);
    } else CHECK(0, "render rung: %s", cm7_last_error(p));

    /* a miked speaker: the sound straight below the breakup, a jagged comb above */
    if (cm7_render(p, "cab", &a)) {
        double lo_err = 0, hi_min = 1e9, hi_max = -1e9;
        for (int k = 0; k < 48; k++) {
            double hz = k < 8 ? 80 * pow(2, k * 0.4) : 2000 * pow(3, (k - 8) / 40.0), re = 0, im = 0;
            for (uint32_t i = 0; i < a.frames; i++) {
                double w = 2 * M_PI * hz * i / audio.rate;
                re += a.l[i] * cos(w); im -= a.l[i] * sin(w);
            }
            double db = 10 * log10(re * re + im * im + 1e-30);
            if (k < 8) lo_err = fmax(lo_err, fabs(db));
            else { hi_min = fmin(hi_min, db); hi_max = fmax(hi_max, db); }
        }
        CHECK(lo_err < 1.0, "a cabinet's breakup leaves 80..700 Hz alone (within %.2f dB)", lo_err);
        CHECK(hi_max - hi_min > 9, "and is jagged from 2 to 6 kHz (%.1f dB between peak and dip)", hi_max - hi_min);
        sound_free(&a);
    } else CHECK(0, "render cab: %s", cm7_last_error(p));

    /* letting go: a finger lifted off a fret is heard; an open string rings on a little */
    {
        sound l, d, o, od;
        if (cm7_render(p, "lifted", &l) && cm7_render(p, "stopped", &d) && cm7_render(p, "open_let", &o) && cm7_render(p, "open_stopped", &od)) {
            double lift = rms_db(&l, 1.02, 1.06) - rms_db(&d, 1.02, 1.06), ring = rms_db(&o, 1.06, 1.15) - rms_db(&od, 1.06, 1.15);
            CHECK(lift > 5, "a finger lifted off a fret is heard: %+.1f dB over a damped stop", lift);
            CHECK(ring > 8, "an open string let go rings on: %+.1f dB over a damped one", ring);
            CHECK(rms_db(&o, 1.6, 2.0) < rms_db(&o, 0.8, 0.98) - 30, "but only a little while");
            sound_free(&l); sound_free(&d); sound_free(&o); sound_free(&od);
        } else CHECK(0, "render let_go: %s", cm7_last_error(p));
    }

    /* fret buzz: a low action rattles on a hard strum, a normal one doesn't */
    if (cm7_render(p, "normal", &a) && cm7_render(p, "low", &b)) {
        double d = bright_db(&b, 0.15, 0.5) - bright_db(&a, 0.15, 0.5);
        CHECK(d > 3, "a low action buzzes on a hard strum: %+.1f dB of highs", d);
        double lv = rms_db(&a, 0.0, 1.0);
        CHECK(lv > -40 && lv < -10, "the body's level is sane: %.1f dB", lv);
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render buzz: %s", cm7_last_error(p));
    cm7_free(p);
}

/* GTK puts the editor in the user's locale; Romanian writes 0,5 */
static void test_locale(void)
{
    if (!setlocale(LC_ALL, "ro_RO.UTF-8") && !setlocale(LC_ALL, "de_DE.UTF-8")) return;   /* not installed */
    num("float f() { tempo(120bpm); uint32_t t = 0.5b; return t + .25; }", "f", 480.25, "0.5b in a comma-decimal locale");
    cm7_program *p = cm7_compile("void main() { printf(\"%g %v\", 0.5, 1.5b); }", "t.cm7");
    sound s;
    CHECK(cm7_ok(p) && cm7_render(p, "main", &s), "printf in a comma-decimal locale");
    sound_free(&s);
    cm7_free(p);
    setlocale(LC_ALL, "C");
}

int main(void)
{
    test_locale();
    test_basics();
    test_music();
    test_safety();
    test_layouts();
    test_sound();
    test_voice_globals();
    test_effects();
    test_guitar();
    test_humanize();
    test_convolve();
    test_modal();
    printf("%d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
