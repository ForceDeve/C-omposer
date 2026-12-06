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
        "int open_g(void) { guitar g = acoustic(); tune(&g, TUNING_OPEN_G); return on(&g, \"G\"); }\n"
        "int c_maj7(void) { return frets(\"Cmaj7\"); }\n"
        "int cs_minor(void) { return frets(\"C#m\"); }\n"
        "int g_minor(void) { return frets(\"Gm\"); }\n"
        "int a_flat(void) { return frets(\"Ab\"); }\n"
        "int b_major(void) { return frets(\"B\"); }\n"
        "int sounds(void) { guitar g = acoustic(); capo(&g, 2); int f[6] = { -1, 0, 2, 2, 2, 0 };\n"
        "    chord c = sounding(&g, f); return (int)c.count * 1000 + c.notes[0] * 10 + (c.notes[1] - c.notes[0]) % 10; }\n";
    num(shapes, "g_major", 431114, "G is 3 2 0 0 0 3");
    num(shapes, "b_minor", 35543, "Bm is the barre x 2 4 4 3 2");
    num(shapes, "e_power", 133000, "E5 is a power chord 0 2 2 x x x");
    num(shapes, "b_flat", 24442, "Bb is the barre x 1 3 3 3 1 (not x 1 0 3 3 1)");
    num(shapes, "d_over_fs", 311343, "D/F# has its F# in the bass, the open A under the D shape (the chart's first): 2 0 0 2 3 2");
    num(shapes, "f_maj7", 4321, "Fmaj7 is x x 3 2 1 0");
    num(shapes, "capo_a", 431114, "A under capo 2 is the G shape");
    num(shapes, "drop_d", 111343, "D in drop D: 0 0 0 2 3 2");
    num(shapes, "open_g", 11111, "G in open G: the open strings (x 0 0 0 0 0)");
    /* the common shapes the chart database lacked, checked on chord sites */
    num(shapes, "c_maj7", 43111, "Cmaj7 is x 3 2 0 0 0");
    num(shapes, "cs_minor", 57765, "C#m is the barre x 4 6 6 5 4");
    num(shapes, "g_minor", 466444, "Gm is the barre 3 5 5 3 3 3");
    num(shapes, "a_flat", 577655, "Ab is the barre 4 6 6 5 4 4");
    num(shapes, "b_major", 35553, "B is the barre x 2 4 4 4 2");
    num(shapes, "sounds", 5000 + 47 * 10 + 7, "an A shape under capo 2 sounds B: 5 notes, B2 lowest, F# next");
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
        "    bend_miss(&g, 0); tab(&g, 0, 1b, \"e|----|\\nB|----|\\nG|5b1-|\"); finish(&g, 6b, 0); return perform(&g); }\n"
        "sound half_bent(void) { tempo(120bpm); guitar g = electric(PICKUP_NECK);\n"
        "    bend_miss(&g, 0); tab(&g, 0, 1b, \"e|----|\\nB|----|\\nG|5b.5|\"); finish(&g, 6b, 0); return perform(&g); }\n"
        "sound pressed(float cents) { tempo(60bpm); guitar g = acoustic(); press(&g, cents); pick(&g, 0, 5, 0, 100); finish(&g, 3b, 0); return perform(&g); }\n"
        "sound pressed_0(void) { return pressed(0); }\n"
        "sound pressed_8(void) { return pressed(8); }\n"
        "const float THICK[6] = { 0.070, 0.042, 0.032, 0.024, 0.016, 0.012 };\n"
        "const float THIN[6] = { 0.040, 0.042, 0.032, 0.024, 0.016, 0.012 };\n"
        "sound low_e(const float gs[6]) { tempo(60bpm); guitar g = acoustic(); gauge(&g, gs); pick(&g, 0, 0, 0, 100); finish(&g, 3b, 0); return perform(&g); }\n"
        "sound thick(void) { return low_e(THICK); }\n"
        "sound thin(void) { return low_e(THIN); }\n"
        "sound harm(guitar g, int fret) { tempo(60bpm); harmonic(&g, 1, fret, 0, 110); finish(&g, 2b, 0); return perform(&g); }\n"
        "guitar capo_3(void) { guitar g = acoustic(); capo(&g, 3); return g; }\n"
        "sound h_ac_12(void) { return harm(acoustic(), 12); }\n"
        "sound h_ac_7(void) { return harm(acoustic(), 7); }\n"
        "sound h_ac_5(void) { return harm(acoustic(), 5); }\n"
        "sound h_cl_12(void) { return harm(classical(), 12); }\n"
        "sound h_cl_7(void) { return harm(classical(), 7); }\n"
        "sound h_cl_5(void) { return harm(classical(), 5); }\n"
        "sound h_el_12(void) { return harm(electric(PICKUP_NECK), 12); }\n"
        "sound h_el_7(void) { return harm(electric(PICKUP_NECK), 7); }\n"
        "sound h_el_5(void) { return harm(electric(PICKUP_NECK), 5); }\n"
        "sound h_bj_12(void) { return harm(banjo(), 12); }\n"
        "sound h_bj_7(void) { return harm(banjo(), 7); }\n"
        "sound h_bj_5(void) { return harm(banjo(), 5); }\n"
        "sound h_capo_12(void) { return harm(capo_3(), 12); }\n"
        "sound h_capo_7(void) { return harm(capo_3(), 7); }\n"
        "sound h_capo_5(void) { return harm(capo_3(), 5); }\n"
        "sound slid(float noise) { tempo(60bpm); guitar g = acoustic(); fret_noise(&g, noise);\n"
        "    pick(&g, 0, 3, 0, 100); slide(&g, 0, 8, 0.5b, 0.5b); finish(&g, 2b, 0); return perform(&g); }\n"
        "sound changed(float noise) { tempo(60bpm); guitar g = acoustic(); fret_noise(&g, noise);\n"
        "    int f1[6] = { 1, 3, 3, 2, 1, 1 }; int f2[6] = { 3, 5, 5, 4, 3, 3 };\n"
        "    strum(&g, f1, 0, DOWN, 100); strum(&g, f2, 1b, DOWN, 100); finish(&g, 2b, 0); return perform(&g); }\n"
        "sound slid_on(void) { return slid(1); }\n"
        "sound slid_off(void) { return slid(0); }\n"
        "sound changed_on(void) { return changed(1); }\n"
        "sound changed_off(void) { return changed(0); }\n"
        "sound at_vel(int v) { tempo(60bpm); guitar g = acoustic(); pick(&g, 1, 0, 0, v); finish(&g, 2b, 0); return perform(&g); }\n"
        "sound soft(void) { return at_vel(40); }\n"
        "sound hard(void) { return at_vel(120); }\n"
        "sound open_under(bool more) { tempo(60bpm); guitar g = electric(PICKUP_NECK);\n"
        "    if (more) tab(&g, 0, 1b, \"e|----|\\nB|----|\\nG|-7--|\\nD|----|\\nA|----|\\nE|0---|\");\n"
        "    else tab(&g, 0, 1b, \"E|0---|\");\n"
        "    finish(&g, 3b, 0); return perform(&g); }\n"
        "sound open_alone(void) { return open_under(false); }\n"
        "sound open_with(void) { return open_under(true); }\n"
        "sound shift(bool on) { tempo(60bpm); guitar g = acoustic(); hand_model(&g, on);\n"
        "    pick(&g, 3, 5, 0, 100); pick(&g, 4, 12, 1b, 100); finish(&g, 3b, 0); return perform(&g); }\n"
        "sound shift_on(void) { return shift(true); }\n"
        "sound shift_off(void) { return shift(false); }\n"
        "sound grab(float amount) { tempo(60bpm); guitar g = acoustic(); press_noise(&g, amount);\n"
        "    pick(&g, 0, 1, 0, 100); pick(&g, 2, 3, 1b, 90); pick(&g, 3, 2, 1.5b, 90); pick(&g, 4, 1, 2b, 90);\n"
        "    finish(&g, 4b, 0); return perform(&g); }\n"
        "sound grab_on(void) { return grab(1); }\n"
        "sound grab_off(void) { return grab(0); }\n"
        "sound reach(bool on) { tempo(60bpm); guitar g = acoustic(); hand_model(&g, on);\n"
        "    pick(&g, 3, 5, 0, 100); pick(&g, 4, 9, 1b, 100); finish(&g, 3b, 0); return perform(&g); }\n"
        "sound reach_on(void) { return reach(true); }\n"
        "sound reach_off(void) { return reach(false); }\n";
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
    if (cm7_render(p, "half_bent", &a)) {
        double after = peak_cents(&a, (uint32_t)(1.2 * r), r / 2, 277.18);
        CHECK(fabs(after) <= 8, "a bend of half a tone from C4 lands on C#4: %+.1f c", after);
        sound_free(&a);
    } else CHECK(0, "render half_bent: %s", cm7_last_error(p));
    if (cm7_render(p, "pressed_0", &a) && cm7_render(p, "pressed_8", &b)) {
        /* a finger pressing the string down stretches it: the same fret, a little sharp */
        double c0 = peak_cents(&a, r / 10, r, 110), c8 = peak_cents(&b, r / 10, r, 110);
        CHECK(c8 - c0 >= 1.5 && c8 - c0 <= 10, "a pressed note goes sharp: %+.1f c (not pressed %+.1f c)", c8, c0);
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render pressed: %s", cm7_last_error(p));
    if (cm7_render(p, "thick", &a) && cm7_render(p, "thin", &b)) {
        /* a thicker string is stiffer: its upper partials are stretched sharper */
        double ka = peak_cents(&a, r / 10, r, 10 * 82.41) - peak_cents(&a, r / 10, r, 82.41);
        double kb = peak_cents(&b, r / 10, r, 10 * 82.41) - peak_cents(&b, r / 10, r, 82.41);
        CHECK(ka - kb >= 1, "a .070 low E's 10th partial sits sharper than a .040's: %+.1f c against %+.1f c", ka, kb);
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render gauges: %s", cm7_last_error(p));
    {
        /* natural harmonics: the open string's own 2nd, 3rd, 4th partials, on every kind */
        const char *kinds[] = { "ac", "cl", "el", "bj", "capo" };
        const double open_hz[] = { 110.0, 110.0, 110.0, 196.0, 130.81 };
        const int frets[] = { 12, 7, 5 }, mult[] = { 2, 3, 4 };
        for (int k = 0; k < 5; k++) for (int j = 0; j < 3; j++) {
            char call[32];
            snprintf(call, sizeof call, "h_%s_%d", kinds[k], frets[j]);
            if (!cm7_render(p, call, &a)) { CHECK(0, "render %s: %s", call, cm7_last_error(p)); continue; }
            double c = peak_cents(&a, r / 10, r / 2, open_hz[k] * mult[j]);
            CHECK(fabs(c) <= 4, "%s: the harmonic over fret %d is 1:%d of the open string: %+.1f c", call, frets[j], mult[j], c);
            sound_free(&a);
        }
    }
    {
        /* fret noise: what fret_noise adds (the rest is the same take) */
        const char *on[] = { "slid_on", "changed_on" }, *off[] = { "slid_off", "changed_off" };
        const double from[] = { 0.5, 0.85 }, to[] = { 1.0, 1.0 };
        for (int k = 0; k < 2; k++) {
            if (cm7_render(p, on[k], &a) && cm7_render(p, off[k], &b)) {
                double sig = 0, dif = 0;
                for (uint32_t i = (uint32_t)(from[k] * r); i < (uint32_t)(to[k] * r) && i < a.frames && i < b.frames; i++) {
                    sig += b.l[i] * b.l[i];
                    dif += (a.l[i] - b.l[i]) * (a.l[i] - b.l[i]);
                }
                double db = 10 * log10((dif + 1e-20) / (sig + 1e-20));
                CHECK(db > -45 && db < -12, "%s: the fingers on the strings are heard, quietly: %.1f dB under the guitar", on[k], db);
                sound_free(&a); sound_free(&b);
            } else CHECK(0, "render %s: %s", on[k], cm7_last_error(p));
        }
    }
    if (cm7_render(p, "soft", &a) && cm7_render(p, "hard", &b)) {
        double d = rms_db(&b, 0.05, 0.5) - rms_db(&a, 0.05, 0.5);
        CHECK(d >= 9 && d <= 25, "velocity 120 is much louder than 40 (heard ringing longer): %+.1f dB", d);
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render velocities: %s", cm7_last_error(p));
    if (cm7_render(p, "open_alone", &a) && cm7_render(p, "open_with", &b)) {
        /* an electric tab: the open low E isn't stopped by the next note on another string */
        double la = level_at(&a, (uint32_t)(1.5 * r), r / 2, 82.41), lb = level_at(&b, (uint32_t)(1.5 * r), r / 2, 82.41);
        CHECK(20 * log10(lb / la) > -6, "an open string rings on under the next note: %+.1f dB", 20 * log10(lb / la));
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render open_under: %s", cm7_last_error(p));
    if (cm7_render(p, "shift_on", &a) && cm7_render(p, "shift_off", &b)) {
        /* the hand jumps from the 5th fret to the 12th: the C4 on the G string stops before */
        double la = level_at(&a, (uint32_t)(1.3 * r), r / 2, 261.63), lb = level_at(&b, (uint32_t)(1.3 * r), r / 2, 261.63);
        CHECK(20 * log10(la / lb) < -12, "a note out of the hand's reach after a shift stops: %+.1f dB", 20 * log10(la / lb));
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render shift: %s", cm7_last_error(p));
    if (cm7_render(p, "grab_on", &a) && cm7_render(p, "grab_off", &b)) {
        /* an F shape picked a string at a time: the fingers went down with the first note, heard faintly */
        double sig = 0, dif = 0;
        for (uint32_t i = (uint32_t)(0.05 * r); i < (uint32_t)(0.95 * r) && i < a.frames; i++) {
            sig += b.l[i] * b.l[i];
            dif += (a.l[i] - b.l[i]) * (a.l[i] - b.l[i]);
        }
        double db = 10 * log10((dif + 1e-20) / (sig + 1e-20));
        CHECK(db > -45 && db < -10, "fingers landing on a shape before they're picked: %.1f dB under the bass note", db);
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render grab: %s", cm7_last_error(p));
    if (cm7_render(p, "reach_on", &a) && cm7_render(p, "reach_off", &b)) {
        /* 5th fret then 9th: in the middle of the neck the hand reaches both, the first rings on */
        double la = level_at(&a, (uint32_t)(1.3 * r), r / 2, 261.63), lb = level_at(&b, (uint32_t)(1.3 * r), r / 2, 261.63);
        CHECK(fabs(20 * log10(la / lb)) < 2, "a note the hand still reaches keeps ringing: %+.1f dB", 20 * log10(la / lb));
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render reach: %s", cm7_last_error(p));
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
        /* what is left is the body's air mode (~98 Hz), a little more with the note pressed sharp:
         * well under what the open strings give, and quiet in itself */
        CHECK(rb < ra - 12 && rc < ra - 12 && rb < -36 && rc < -36,
              "not with sympathy off (%.1f dB), nor with the strings held (%.1f dB); on: %.1f dB", rb, rc, ra);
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

    /* the bass: in tune down to a five-string's low B, its pickups heard
     * where they are, and bass_amp's blend a tone, not a level jump */
    const char *bs =
        "#include <guitar>\n"
        "sound note_on(guitar g, int s) { tempo(60bpm); pick(&g, s, 0, 0, 100); finish(&g, 3b, 0); return perform(&g); }\n"
        "sound low_e(void) { return note_on(bass(BASS_P), 0); }\n"
        "sound low_b(void) { return note_on(bass5(BASS_P), 0); }\n"
        "sound j_neck(void) { return note_on(bass(BASS_J_NECK), 1); }\n"
        "sound j_bridge(void) { return note_on(bass(BASS_J_BRIDGE), 1); }\n"
        "sound blend(float b) { return bass_amp(note_on(bass(BASS_P), 0), 4.0, b); }\n"
        "sound di_only(void) { return blend(0); }\n"
        "sound amp_only(void) { return blend(1); }\n"
        "sound half(void) { return blend(0.5); }\n"
        "int roll_strings(void) { tempo(120bpm); guitar g = banjo(); roll(&g, \"G\", 0, 0.5b, 8);\n"
        "    int used = 0; for (int i = 0; i < (int)g.notes.count; i++) used |= 1 << g.art[i].string; return used; }\n";
    p = cm7_compile(bs, "b.cm7");
    CHECK(cm7_ok(p), "bass program: %s", cm7_errors(p));
    if (!cm7_ok(p)) { cm7_free(p); return; }
    uint32_t r2 = audio.rate;
    if (cm7_render(p, "low_e", &a) && cm7_render(p, "low_b", &b)) {
        double ce = peak_cents(&a, r2 / 2, r2, 41.203), cb = peak_cents(&b, r2 / 2, r2, 30.868);
        CHECK(fabs(ce) < 3, "a bass's low E is E1: %+.1f cents", ce);
        CHECK(fabs(cb) < 3, "a five-string's low B is B0: %+.1f cents", cb);
        double lv = rms_db(&a, 0, 1);
        CHECK(lv > -40 && lv < -10, "a bass's level is sane: %.1f dB", lv);
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render bass: %s", cm7_last_error(p));
    if (cm7_render(p, "j_neck", &a) && cm7_render(p, "j_bridge", &b)) {
        /* the bridge pickup is off the upper partials' nodes: its 5th-12th against its 1st-3rd */
        double mid[2] = { 0, 0 }, low[2] = { 0, 0 };
        for (int k = 0; k < 2; k++)
            for (int h = 1; h <= 12; h++) {
                double v = level_at(k ? &b : &a, r2 / 10, r2 / 2, 55.0 * h * (1 + 0.00012 * h * h));
                if (h <= 3) low[k] += v * v; else if (h >= 5) mid[k] += v * v;
            }
        double d = 10 * log10(mid[1] / low[1]) - 10 * log10(mid[0] / low[0]);
        CHECK(d > 10, "a Jazz bass's bridge pickup has the upper mids its neck pickup lacks: %+.1f dB", d);
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render pickups: %s", cm7_last_error(p));
    if (cm7_render(p, "di_only", &a) && cm7_render(p, "amp_only", &b) && cm7_render(p, "half", &c)) {
        double da = rms_db(&a, 0, 2), db = rms_db(&b, 0, 2), dc = rms_db(&c, 0, 2);
        CHECK(fabs(da - db) < 3 && fabs(dc - da) < 4, "bass_amp's blend changes the tone, not the level: DI %.1f, amp %.1f, half %.1f dB", da, db, dc);
        sound_free(&a); sound_free(&b); sound_free(&c);
    } else CHECK(0, "render bass_amp: %s", cm7_last_error(p));
    num(bs, "roll_strings", 30, "a banjo still rolls on strings 1-4, the drone included (a five-string is told by its kind now, not its count)");
    cm7_free(p);
}


/* <pedals>: each pedal does what it says, at a usable level, and stays finite */
static bool finite_sound(const sound *s)
{
    for (uint32_t i = 0; i < s->frames; i++) if (!isfinite(s->l[i]) || !isfinite(s->r[i]) || fabs(s->l[i]) > 8) return false;
    return true;
}
/* the mean level of the bins from lo to hi Hz (5 Hz apart), dB */
static double band_db(const sound *s, double lo, double hi)
{
    double e = 0; int n = 0;
    for (double f = lo; f <= hi; f += 5, n++) { double v = level_at(s, audio.rate / 4, audio.rate, f); e += v * v; }
    return 10 * log10(e / n + 1e-30);
}
static double rel(const sound *s, double hz, double f1) { return 20 * log10(level_at(s, audio.rate / 2, audio.rate / 2, hz) / f1 + 1e-12); }
static void test_pedals(void)
{
    const char *src =
        "#include <pedals>\n"
        "stereo pm_sine(voice v) { float x = 0.3 * sin(2 * 3.14159265 * 220 * v->t); return stereo_of(x, x); }\n"
        "stereo pm_noise(voice v) { float x = 0.1 * noise(); return stereo_of(x, x); }\n"
        "stereo pm_burst(voice v) { float t = v->t - 0.2; float x = t > 0 && t < 0.1 ? 0.3 * sin(2 * 3.14159265 * 220 * t) * sin(3.14159265 * t / 0.1) : 0; return stereo_of(x, x); }\n"
        "stereo pm_quiet(voice v) { float x = (v->t < 1 ? 0.001 : 0.3) * sin(2 * 3.14159265 * 220 * v->t); return stereo_of(x, x); }\n"
        "sound mk(stereo (*f)(voice), float sec) { instrument b; b.voice_stereo = f; b.tail = 0; return effect(sound_silence(SECONDS(1) * sec), b); }\n"
        "sound sine(void) { return mk(pm_sine, 2); }\n"
        "sound nz(void) { return mk(pm_noise, 2); }\n"
        "sound burst(void) { return mk(pm_burst, 2); }\n"
        "sound quiet(void) { return mk(pm_quiet, 2); }\n"
        "sound p_boost(void) { return boost(sine()); }\n"
        "sound p_overdrive(void) { return overdrive(sine()); }\n"
        "sound p_distortion(void) { return distortion(sine()); }\n"
        "sound p_fuzz(void) { return fuzz(sine()); }\n"
        "sound p_octave_fuzz(void) { return octave_fuzz(sine()); }\n"
        "sound p_wah_heel(void) { return wah(nz(), 0); }\n"
        "sound p_wah_toe(void) { return wah(nz(), 1); }\n"
        "sound p_auto_wah(void) { return auto_wah(nz(), 1); }\n"
        "sound p_env(void) { return envelope_filter(burst(), 0.8); }\n"
        "sound p_eq5(void) { return eq5(nz(), 6, 0, 0, 0, -6); }\n"
        "sound p_phaser(void) { return phaser(nz()); }\n"
        "sound p_flanger(void) { return flanger(nz()); }\n"
        "sound p_tremolo(void) { return tremolo(sine(), 5, 0.5); }\n"
        "sound p_tremolo_h(void) { return tremolo(nz(), 5, 0.8, 0, true); }\n"
        "sound p_vibrato(void) { return vibrato(sine(), 5, 20); }\n"
        "sound p_univibe(void) { return univibe(nz()); }\n"
        "sound p_rotary(void) { return rotary(sine(), 1); }\n"
        "sound p_ring(void) { return ring_mod(sine(), 440); }\n"
        "sound p_down(void) { return pitch_shift(sine(), -12); }\n"
        "sound p_octave(void) { return octave(sine()); }\n"
        "sound p_whammy(void) { return whammy(sine(), 12); }\n"
        "sound p_harm(void) { return harmonizer(sine(), 7); }\n"
        "sound p_detune(void) { return detune(sine(), 12, 1); }\n"
        "sound p_tape(void) { return tape_echo(burst(), SECONDS(1) / 4, 0.5); }\n"
        "sound p_spring(void) { return spring_reverb(burst(), 2, 0.5); }\n"
        "sound p_sustainer(void) { return sustainer(burst()); }\n"
        "sound p_gate(void) { return noise_gate(quiet(), -40); }\n"
        "sound p_swell(void) { return volume_swell(burst(), 300); }\n"
        "sound p_crush(void) { return bitcrusher(sine(), 4, 8); }\n"
        "sound p_reverse(void) { return reverse_delay(burst(), SECONDS(1) / 4, 0.3, 0.8); }\n"
        "sound p_slicer(void) { tempo(60bpm); return slicer(sine(), \"x.\", 0.25b); }\n"
        ;
    cm7_program *p = cm7_compile(src, "pedals.cm7");
    CHECK(cm7_ok(p), "pedals program: %s", cm7_errors(p));
    if (!cm7_ok(p)) { cm7_free(p); return; }
    uint32_t R = audio.rate;
    sound dry, nz, bu, q, s;
    if (!cm7_render(p, "sine", &dry) || !cm7_render(p, "nz", &nz) || !cm7_render(p, "burst", &bu) || !cm7_render(p, "quiet", &q)) {
        CHECK(0, "render the test signals: %s", cm7_last_error(p)); cm7_free(p); return;
    }
    double d0 = rms_db(&dry, 0.2, 1.8), b0 = rms_db(&bu, 0.2, 0.3);
    double f1 = level_at(&dry, R / 2, R / 2, 220);
    const char *all[] = { "p_boost", "p_overdrive", "p_distortion", "p_fuzz", "p_octave_fuzz", "p_wah_heel", "p_wah_toe", "p_auto_wah",
        "p_env", "p_eq5", "p_phaser", "p_flanger", "p_tremolo", "p_tremolo_h", "p_vibrato", "p_univibe", "p_rotary", "p_ring",
        "p_down", "p_octave", "p_whammy", "p_harm", "p_detune", "p_tape", "p_spring", "p_sustainer", "p_gate", "p_swell", "p_crush",
        "p_reverse", "p_slicer" };
    for (int i = 0; i < (int)(sizeof all / sizeof *all); i++) {
        const char *n = all[i];
        if (!cm7_render(p, n, &s)) { CHECK(0, "render %s: %s", n, cm7_last_error(p)); continue; }
        CHECK(finite_sound(&s), "%s stays finite and sane", n);
        double lv = rms_db(&s, 0.2, 1.8) - d0;
        if (!strcmp(n, "p_boost")) CHECK(fabs(lv - 6) < 0.3, "boost(6 dB): %+.2f dB", lv);
        if (!strcmp(n, "p_overdrive") || !strcmp(n, "p_distortion") || !strcmp(n, "p_fuzz") || !strcmp(n, "p_crush"))
            CHECK(rel(&s, 660, f1) > -40, "%s distorts: a 3rd harmonic at %+.1f dB", n, rel(&s, 660, f1));
        if (!strcmp(n, "p_octave_fuzz")) CHECK(rel(&s, 440, f1) > rel(&s, 220, f1) + 6, "octave_fuzz: the octave up %+.1f dB over the note %+.1f", rel(&s, 440, f1), rel(&s, 220, f1));
        if (!strcmp(n, "p_wah_heel")) { double d = band_db(&s, 300, 500) - band_db(&s, 1800, 2400); CHECK(d > 15, "a heel-down wah is dark: lows %+.1f dB over highs", d); }
        if (!strcmp(n, "p_wah_toe"))  { double d = band_db(&s, 1800, 2400) - band_db(&s, 300, 500); CHECK(d > 5, "a toe-down wah is bright: highs %+.1f dB over lows", d); }
        if (!strcmp(n, "p_tremolo") || !strcmp(n, "p_slicer")) {
            double lo = 1e9, hi = -1e9;
            for (double t = 0.5; t < 1.5; t += 0.02) { double v = rms_db(&s, t, t + 0.02); lo = v < lo ? v : lo; hi = v > hi ? v : hi; }
            CHECK(hi - lo > (n[2] == 't' ? 5 : 40), "%s throbs: %.1f dB between its loudest and quietest 20 ms", n, hi - lo);
        }
        if (!strcmp(n, "p_vibrato")) {
            double lo = 1e9, hi = -1e9;
            for (double t = 0.5; t < 1.5; t += 0.05) { double c = peak_cents(&s, (uint32_t)(t * R), R / 20, 220); lo = c < lo ? c : lo; hi = c > hi ? c : hi; }
            CHECK(hi - lo > 10 && hi - lo < 80 && fabs(lv) < 1, "vibrato wavers %.0f cents at %+.1f dB", hi - lo, lv);
        }
        if (!strcmp(n, "p_ring")) CHECK(fabs(rel(&s, 660, f1) - rel(&s, 220, f1)) < 1, "ring_mod(440) on 220 Hz: 220 and 660 Hz alike (%+.1f, %+.1f dB)", rel(&s, 220, f1), rel(&s, 660, f1));
        if (!strcmp(n, "p_down"))   CHECK(rel(&s, 110, f1) > -1.5 && rel(&s, 220, f1) < -40, "pitch_shift(-12): 110 Hz at %+.1f dB, 220 at %+.1f", rel(&s, 110, f1), rel(&s, 220, f1));
        if (!strcmp(n, "p_whammy")) CHECK(rel(&s, 440, f1) > -1.5 && rel(&s, 220, f1) < -40, "whammy(12): 440 Hz at %+.1f dB, 220 at %+.1f", rel(&s, 440, f1), rel(&s, 220, f1));
        if (!strcmp(n, "p_harm"))   CHECK(fabs(rel(&s, 330, f1) + 6) < 2, "harmonizer(7): a fifth up at %+.1f dB", rel(&s, 330, f1));
        if (!strcmp(n, "p_octave")) CHECK(rel(&s, 110, f1) > -6 && fabs(rel(&s, 220, f1)) < 1, "octave(): an octave down at %+.1f dB beside the note", rel(&s, 110, f1));
        if (!strcmp(n, "p_tape")) {
            double e1 = rms_db(&s, 0.45, 0.55) - b0, e2 = rms_db(&s, 0.7, 0.8) - b0;
            CHECK(e1 > -15 && e2 < e1 - 2, "tape_echo repeats, each quieter: %+.1f, %+.1f dB", e1, e2);
        }
        if (!strcmp(n, "p_spring"))  { double t = rms_db(&s, 0.5, 1.0) - b0; CHECK(t > -40 && t < -6, "spring_reverb rings on: %+.1f dB", t); }
        if (!strcmp(n, "p_reverse")) { double t = rms_db(&s, 0.35, 0.8) - b0; CHECK(t > -20, "reverse_delay comes back: %+.1f dB", t); }
        if (!strcmp(n, "p_gate")) {
            double c = rms_db(&s, 0.2, 0.9), o = rms_db(&s, 1.2, 1.8) - rms_db(&q, 1.2, 1.8);
            CHECK(c < -100 && fabs(o) < 0.5, "noise_gate: closed under the threshold (%.0f dB), open over it (%+.2f dB)", c, o);
        }
        if (!strcmp(n, "p_swell")) { double a = rms_db(&s, 0.2, 0.24) - rms_db(&bu, 0.2, 0.24); CHECK(a < -10, "volume_swell takes the attack away: %+.1f dB", a); }
        if (!strcmp(n, "p_sustainer")) {
            double dd = rms_db(&bu, 0.285, 0.295) - rms_db(&bu, 0.24, 0.26), ds = rms_db(&s, 0.285, 0.295) - rms_db(&s, 0.24, 0.26);
            CHECK(ds > dd + 3, "sustainer holds a note up: its fade %+.1f dB against %+.1f", ds, dd);
        }
        if (strstr(" p_phaser p_flanger p_univibe p_rotary p_detune p_auto_wah p_eq5 p_tremolo_h ", n))
            CHECK(fabs(lv) < 12 || strstr(" p_phaser p_flanger p_univibe p_auto_wah p_eq5 p_tremolo_h ", n), "%s at a usable level: %+.1f dB", n, lv);
        sound_free(&s);
    }
    sound_free(&dry); sound_free(&nz); sound_free(&bu); sound_free(&q);
    cm7_free(p);

    /* the amp's knobs: each where it says; all at 5, the amp as it was */
    const char *gs =
        "#include <guitar>\n"
        "stereo pg_noise(voice v) { float x = 0.02 * noise(); return stereo_of(x, x); }\n"
        "sound nz(void) { instrument b; b.voice_stereo = pg_noise; b.tail = 0; return effect(sound_silence(SECONDS(2)), b); }\n"
        "sound a_flat(void) { amp_noise(0); return amp(nz(), AMP_CLEAN); }\n"
        "sound a_fives(void) { amp_noise(0); return amp(nz(), AMP_CLEAN, 5, 5, 5, 5, 5); }\n"
        "sound a_bass(void) { amp_noise(0); return amp(nz(), AMP_CLEAN, 10); }\n"
        "sound a_mid(void) { amp_noise(0); return amp(nz(), AMP_CLEAN, 5, 10); }\n"
        "sound a_treble(void) { amp_noise(0); return amp(nz(), AMP_CLEAN, 5, 5, 0); }\n"
        "sound a_presence(void) { amp_noise(0); return amp(nz(), AMP_CLEAN, 5, 5, 5, 10); }\n"
        "sound a_resonance(void) { amp_noise(0); return amp(nz(), AMP_CLEAN, 5, 5, 5, 5, 10); }\n"
        "sound b_flat(void) { amp_noise(0); return bass_amp(nz(), AMP_CLEAN, 1); }\n"
        "sound b_bass(void) { amp_noise(0); return bass_amp(nz(), AMP_CLEAN, 1, 10); }\n"
        "sound at(float where, int harm, int fret) { tempo(60bpm); guitar g = acoustic(); if (harm > 0) pick_harmonic(&g, harm); else pick_position(&g, where);\n"
        "    pick(&g, 1, fret, 0, 100); finish(&g, 2b, 0); return perform(&g); }\n"
        "sound k_plain(void) { tempo(60bpm); guitar g = acoustic(); pick(&g, 1, 5, 0, 100); finish(&g, 2b, 0); return perform(&g); }\n"
        "sound k_default(void) { return at(PICK_DEFAULT, 0, 5); }\n"
        "sound k_bridge(void) { return at(PICK_BRIDGE, 0, 5); }\n"
        "sound k_board(void) { return at(PICK_FRETBOARD, 0, 5); }\n"
        "sound k_harm2(void) { return at(0, 2, 5); }\n"
        "sound k_harm2_hi(void) { return at(0, 2, 12); }\n"
        "sound k_mid12(void) { return at(0, 0, 12); }\n"
        ;
    p = cm7_compile(gs, "knobs.cm7");
    CHECK(cm7_ok(p), "knobs program: %s", cm7_errors(p));
    if (!cm7_ok(p)) { cm7_free(p); return; }
    sound a, b;
    if (cm7_render(p, "a_flat", &a) && cm7_render(p, "a_fives", &b)) {
        bool same = a.frames == b.frames;
        for (uint32_t i = 0; same && i < a.frames; i++) same = a.l[i] == b.l[i] && a.r[i] == b.r[i];
        CHECK(same, "amp() with every knob at 5 is the amp as it was, to the bit");
        sound_free(&b);
        struct { const char *fn; double lo, hi, want; } k[] = {
            { "a_bass", 70, 130, 5 }, { "a_mid", 560, 740, 5 }, { "a_treble", 3500, 5000, -5 },
            { "a_presence", 5000, 7000, 4 }, { "a_resonance", 80, 100, 4 } };
        for (int i = 0; i < 5; i++) {
            if (!cm7_render(p, k[i].fn, &b)) { CHECK(0, "render %s", k[i].fn); continue; }
            double d = band_db(&b, k[i].lo, k[i].hi) - band_db(&a, k[i].lo, k[i].hi);
            CHECK(k[i].want > 0 ? d > k[i].want : d < k[i].want, "%s: %+.1f dB at %.0f-%.0f Hz", k[i].fn, d, k[i].lo, k[i].hi);
            sound_free(&b);
        }
        sound_free(&a);
    } else CHECK(0, "render the amp: %s", cm7_last_error(p));
    if (cm7_render(p, "b_flat", &a) && cm7_render(p, "b_bass", &b)) {
        double d = band_db(&b, 40, 70) - band_db(&a, 40, 70);
        CHECK(d > 5, "bass_amp's bass knob: %+.1f dB at 40-70 Hz", d);
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render bass_amp: %s", cm7_last_error(p));

    /* where the pick plays: PICK_DEFAULT is the kind's own place, to the bit;
     * by the bridge brighter than over the fretboard; at the harmonic point
     * the partials with a node there (every 2nd, at n = 2) go missing */
    if (cm7_render(p, "k_plain", &a) && cm7_render(p, "k_default", &b)) {
        bool same = a.frames == b.frames;
        for (uint32_t i = 0; same && i < a.frames; i++) same = a.l[i] == b.l[i] && a.r[i] == b.r[i];
        CHECK(same, "pick_position(PICK_DEFAULT) changes nothing");
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render picks: %s", cm7_last_error(p));
    if (cm7_render(p, "k_bridge", &a) && cm7_render(p, "k_board", &b)) {
        double up[2] = { 0, 0 }, lo[2] = { 0, 0 };
        for (int k = 0; k < 2; k++)
            for (int h = 1; h <= 10; h++) {
                double v = level_at(k ? &b : &a, R / 20, R / 4, 146.83 * h);
                if (h <= 2) lo[k] += v * v; else if (h >= 5) up[k] += v * v;
            }
        double d = 10 * log10(up[0] / lo[0]) - 10 * log10(up[1] / lo[1]);
        CHECK(d > 6, "picked by the bridge, its 5th-10th partials over its 1st-2nd %+.1f dB more than over the fretboard", d);
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render picks: %s", cm7_last_error(p));
    const char *hn[2][2] = { { "k_plain", "k_harm2" }, { "k_mid12", "k_harm2_hi" } };
    double hz[2] = { 146.83, 220 };                             /* the A string, at the 5th fret and the 12th */
    for (int f = 0; f < 2; f++) {
        if (!cm7_render(p, hn[f][0], &a) || !cm7_render(p, hn[f][1], &b)) { CHECK(0, "render harmonic picks: %s", cm7_last_error(p)); continue; }
        double even[2] = { 0, 0 }, odd[2] = { 0, 0 };
        for (int k = 0; k < 2; k++)
            for (int h = 1; h <= 6; h++) {
                double v = level_at(k ? &b : &a, R / 20, R / 4, hz[f] * h);
                if (h % 2) odd[k] += v * v; else even[k] += v * v;
            }
        double d = 10 * log10(even[1] / odd[1]) - 10 * log10(even[0] / odd[0]);
        CHECK(d < -10, "pick_harmonic(2), fret %d: the even partials %+.1f dB against the odd, beside picking as usual", f ? 12 : 5, d);
        sound_free(&a); sound_free(&b);
    }
    cm7_free(p);
}


/* <drums>: the kit does what a kit does */
static void test_drums(void)
{
    const char *src =
        "#include <drums>\n"
        "sound one(int piece, int vel, float len_beats) { tempo(60bpm); drumkit k = drumkit_new(4b); k.machine = true;\n"
        "    strike(&k, 0, piece, vel, (uint32_t)(len_beats * 960)); return drums_mix(&k); }\n"
        "sound kick(void) { return one(DRUM_KICK, 100, 0.25); }\n"
        "sound ghost(void) { return one(DRUM_SNARE, 25, 0.25); }\n"
        "sound hard(void) { return one(DRUM_SNARE, 120, 0.25); }\n"
        "sound open_short(void) { return one(DRUM_OPEN, 100, 0.25); }\n"
        "sound open_long(void) { return one(DRUM_OPEN, 100, 2); }\n"
        "sound all(void) { tempo(120bpm); drumkit k = drumkit_new(4b);\n"
        "    const int pieces[13] = { DRUM_KICK, DRUM_XSTICK, DRUM_SNARE, DRUM_RIM, DRUM_FLOOR, DRUM_LTOM, DRUM_HTOM, DRUM_HAT, DRUM_PEDAL, DRUM_OPEN, DRUM_CRASH, DRUM_RIDE, DRUM_BELL };\n"
        "    for (int i = 0; i < 13; i++) strike(&k, i * 240, pieces[i], 127); return drums_mix(&k); }\n"
        "int exact(void) { tempo(60bpm); drumkit k = drumkit_new(4b); k.machine = true; strike(&k, 960, DRUM_SNARE, 90); return (int)k.snare.events[0].start; }\n"
        "int human(void) { tempo(60bpm); drumkit k = drumkit_new(4b); strike(&k, 960, DRUM_SNARE, 90); return (int)k.snare.events[0].start; }\n";
    cm7_program *p = cm7_compile(src, "drums.cm7");
    CHECK(cm7_ok(p), "drums program: %s", cm7_errors(p));
    if (!cm7_ok(p)) { cm7_free(p); return; }
    uint32_t R = audio.rate;
    sound a, b;
    if (cm7_render(p, "kick", &a)) {
        double c = peak_cents(&a, R / 12, R / 4, 52);
        CHECK(fabs(c) < 30, "the kick rings at its 52 Hz once the beater's glide is over: %+.0f cents", c);
        sound_free(&a);
    } else CHECK(0, "render kick: %s", cm7_last_error(p));
    if (cm7_render(p, "ghost", &a) && cm7_render(p, "hard", &b)) {
        /* the wires (3-8 kHz) against the head (150-400 Hz), in the first 60 ms */
        double w[2], h[2];
        for (int k = 0; k < 2; k++) {
            double ew = 0, eh = 0;
            for (double f = 3000; f <= 8000; f += 250) { double v = level_at(k ? &b : &a, 0, R / 16, f); ew += v * v; }
            for (double f = 150; f <= 400; f += 25) { double v = level_at(k ? &b : &a, 0, R / 16, f); eh += v * v; }
            w[k] = ew; h[k] = eh;
        }
        double d = 10 * log10(w[0] / h[0]) - 10 * log10(w[1] / h[1]);
        CHECK(d > 3, "a ghost note is more wires than a hard hit: %+.1f dB", d);
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render snares: %s", cm7_last_error(p));
    if (cm7_render(p, "open_short", &a) && cm7_render(p, "open_long", &b)) {
        double d = rms_db(&b, 0.5, 0.8) - rms_db(&a, 0.5, 0.8);
        CHECK(d > 15, "an open hat chokes when the foot closes it: %.1f dB less after", d);
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render hats: %s", cm7_last_error(p));
    if (cm7_render(p, "all", &a)) {
        CHECK(finite_sound(&a), "every piece of the kit stays finite and sane");
        sound_free(&a);
    } else CHECK(0, "render the kit: %s", cm7_last_error(p));
    num(src, "exact", 960, "a machine drummer hits exactly where written");
    double got = NAN;
    if (cm7_call_number(p, "human", &got))
        CHECK(got > 960 && got < 960 + 0.012 * 960, "a drummer's snare lands laid back, a few ms late: %+.1f ms", (got - 960) / 960 * 1000);
    else CHECK(0, "human: %s", cm7_last_error(p));
    cm7_free(p);
}

/* the drummer that writes the part: grooves at an energy, fills, stops, following */
static void test_drummer(void)
{
    const char *src =
        "#include <drums>\n"
        "int hits(drumkit *k) { return (int)(k->kick.count + k->snare.count + k->toms.count + k->cymbals.count); }\n"
        "int at_energy(float e) { tempo(120bpm); drumkit k = drumkit_new(4 * 4b); k.machine = true;\n"
        "    for (int b = 0; b < 4; b++) groove(&k, b * groove_bar(GROOVE_ROCK), GROOVE_ROCK, e, b); return hits(&k); }\n"
        "int e0(void) { return at_energy(0); }\n"
        "int e2(void) { return at_energy(0.2); }\n"
        "int e5(void) { return at_energy(0.5); }\n"
        "int e9(void) { return at_energy(0.95); }\n"
        "int stop_hits(void) { tempo(120bpm); drumkit k = drumkit_new(8 * 4b); k.machine = true; k.sympathy = 0;\n"
        "    drum_section(&k, 0, 2, GROOVE_ROCK, 0.8, 0.8, END_STOP, false); int n = 0; part *ps[4] = { &k.kick, &k.snare, &k.toms, &k.cymbals };\n"
        "    for (int i = 0; i < 4; i++) for (uint32_t j = 0; j < ps[i]->count; j++) if (ps[i]->events[j].start >= 3840) n++; return n; }\n"
        /* a fill over the whole last bar at full energy: toms in it, and no hats left from the groove */
        "int fill_toms(void) { tempo(120bpm); drumkit k = drumkit_new(8 * 4b); k.machine = true;\n"
        "    drum_section(&k, 0, 2, GROOVE_ROCK, 0.95, 0.95, END_FILL, false); int n = 0;\n"
        "    for (uint32_t j = 0; j < k.toms.count; j++) if (k.toms.events[j].start >= 3840) n++; return n; }\n"
        "int fill_hats(void) { tempo(120bpm); drumkit k = drumkit_new(8 * 4b); k.machine = true;\n"
        "    drum_section(&k, 0, 2, GROOVE_ROCK, 0.6, 0.6, END_FILL, false); int n = 0;\n"
        "    for (uint32_t j = 0; j < k.cymbals.count; j++) if (k.cymbals.events[j].start >= 3840 + 8 * 240) n++; return n; }\n"
        "int swung(void) { tempo(120bpm); drumkit k = drumkit_new(4b * 4); k.machine = true; k.swing = 1;\n"
        "    groove(&k, 0, GROOVE_FUNK, 0.5); for (uint32_t j = 0; j < k.cymbals.count; j++) if (k.cymbals.events[j].start > 240 && k.cymbals.events[j].start < 480) return (int)k.cymbals.events[j].start; return -1; }\n"
        "int take(uint32_t seed) { tempo(120bpm); drumkit k = drumkit_new(16 * 4b); k.machine = true; k.seed = seed;\n"
        "    drum_section(&k, 0, 8, GROOVE_FUNK, 0.8, 0.8, END_FILL); int h = 0;\n"
        "    for (uint32_t j = 0; j < k.snare.count; j++) h = h * 31 + (int)k.snare.events[j].start + (int)k.snare.events[j].pitch; return h; }\n"
        "int same(void) { return take(1) == take(1); }\n"
        "int other(void) { return take(1) != take(2); }\n"
        /* following: quiet, a jump (a build before it, a crash on it), then a drop (a stop) */
        "int follow_crash(void) { tempo(120bpm); float e[6] = { 0.1, 0.1, 0.9, 0.9, 0.1, 0.1 }; drumkit k = drumkit_new(8 * 4b); k.machine = true;\n"
        "    drums_follow(&k, 0, GROOVE_ROCK, e, 6); int n = 0;\n"
        "    for (uint32_t j = 0; j < k.cymbals.count; j++) if (k.cymbals.events[j].pitch == DRUM_CRASH && k.cymbals.events[j].start == 2 * 3840) n++; return n; }\n"
        "int follow_stop(void) { tempo(120bpm); float e[6] = { 0.1, 0.1, 0.9, 0.9, 0.1, 0.1 }; drumkit k = drumkit_new(8 * 4b); k.machine = true; k.sympathy = 0;\n"
        "    drums_follow(&k, 0, GROOVE_ROCK, e, 6); int n = 0; part *ps[4] = { &k.kick, &k.snare, &k.toms, &k.cymbals };\n"
        "    for (int i = 0; i < 4; i++) for (uint32_t j = 0; j < ps[i]->count; j++) if (ps[i]->events[j].start >= 4 * 3840 && ps[i]->events[j].start < 5 * 3840) n++; return n; }\n"
        "sound every(void) { tempo(120bpm); drumkit k = drumkit_new(40 * 4b); uint32_t at = 0;\n"
        "    for (int s = 0; s <= GROOVE_POLY; s++) at = drum_section(&k, at, 3, s, 0.15, 1.0, END_FILL);\n"
        "    drum_build(&k, at, 1); return drums_mix(&k); }\n";
    cm7_program *p = cm7_compile(src, "drummer.cm7");
    CHECK(cm7_ok(p), "drummer program: %s", cm7_errors(p));
    if (!cm7_ok(p)) { cm7_free(p); return; }
    double h0 = NAN, h2 = NAN, h5 = NAN, h9 = NAN, v = NAN;
    if (cm7_call_number(p, "e0", &h0) && cm7_call_number(p, "e2", &h2) && cm7_call_number(p, "e5", &h5) && cm7_call_number(p, "e9", &h9)) {
        CHECK(h0 == 0, "energy 0: the drums are silent (%g hits)", h0);
        CHECK(h2 < h5 && h5 < h9, "the more energy, the more the drummer plays: %g < %g < %g hits", h2, h5, h9);
    } else CHECK(0, "energies: %s", cm7_last_error(p));
    if (cm7_call_number(p, "stop_hits", &v)) CHECK(v == 3, "a stop: kick, snare and crash on 1, then nothing (%g hits)", v);
    else CHECK(0, "stop: %s", cm7_last_error(p));
    if (cm7_call_number(p, "fill_toms", &v)) CHECK(v >= 8, "a wild fill runs down the toms (%g tom hits)", v);
    else CHECK(0, "fill: %s", cm7_last_error(p));
    if (cm7_call_number(p, "fill_hats", &v)) CHECK(v == 0, "the groove stops where the fill starts (%g hats over it)", v);
    else CHECK(0, "fill hats: %s", cm7_last_error(p));
    if (cm7_call_number(p, "swung", &v)) CHECK(v == 240 + 80, "swing 1: the off sixteenth a full triplet late (at %g, want 320)", v);
    else CHECK(0, "swing: %s", cm7_last_error(p));
    num(src, "same", 1, "the same seed plays the same take");
    num(src, "other", 1, "another seed, another take (other ghost notes and fills)");
    if (cm7_call_number(p, "follow_crash", &v)) CHECK(v == 1, "following: a crash where the energy jumps (%g)", v);
    else CHECK(0, "follow crash: %s", cm7_last_error(p));
    if (cm7_call_number(p, "follow_stop", &v)) CHECK(v == 3, "following: where it drops away, the band stops on 1 (%g hits in the bar)", v);
    else CHECK(0, "follow stop: %s", cm7_last_error(p));
    sound a;
    if (cm7_render(p, "every", &a)) { CHECK(finite_sound(&a), "every groove, quiet to full, renders finite"); sound_free(&a); }
    else CHECK(0, "render every groove: %s", cm7_last_error(p));
    cm7_free(p);
}

/* how tonal a stretch is between f0 and f1: its loudest bin over its median, dB
 * (a triangle: tens of dB; a hiss: a few) */
static int cmp_d(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static double peakiness_db(const sound *s, uint32_t a, uint32_t n, double f0, double f1)
{
    double v[512];
    int m = 0;
    for (double f = f0; f < f1 && m < 512; f += (f1 - f0) / 400) v[m++] = level_at(s, a, n, f) + 1e-12;
    qsort(v, (size_t)m, sizeof *v, cmp_d);
    return 20 * log10(v[m - 1] / v[m / 2]);
}

/* the kit's controls: cymbals that wash, hats half open, tunings, wires, sympathy, presets */
/* <vocals>: vowels where they should be, the hum dark, the monks' undertone, an overtone, a section */
static double hdb(const sound *s, double t0, double hz)
{
    return 20 * log10(level_at(s, (uint32_t)(t0 * audio.rate), audio.rate / 4, hz) + 1e-12);
}
static void test_vocals(void)
{
    const char *src =
        "#include <vocals>\n"
        "sound one(int style, string v, note n, float sub, float ot) { tempo(60bpm); vocals c = vocals_new(style, 4b);\n"
        "    c.singers = 1; c.vibrato = 0; c.drift = 0; c.scoop = 0; c.room = 0; c.width = 0; c.sub = sub; c.overtone = ot;\n"
        "    sing(&c, 0, 3b, n, 100, v); return vocals_mix(&c); }\n"
        "sound v_a(void) { return one(VOCALS_SOLO, \"a\", A3, 0, 0); }\n"
        "sound v_i(void) { return one(VOCALS_SOLO, \"i\", A3, 0, 0); }\n"
        "sound v_m(void) { return one(VOCALS_HUM, \"m\", A3, 0, 0); }\n"
        "sound monk(void) { return one(VOCALS_THROAT, \"o\", G2, 0.6, 0); }\n"
        "sound monk0(void) { return one(VOCALS_THROAT, \"o\", G2, 0, 0); }\n"
        "sound monk_ot(void) { return one(VOCALS_THROAT, \"o-u\", G2, 0, 10); }\n"
        "sound section(void) { tempo(60bpm); vocals c = vocals_new(VOCALS_CHOIR, 4b); c.room = 0;\n"
        "    sing(&c, 0, 2b, D3, 90, \"a\"); sing(&c, 0, 2b, A3, 90, \"a\"); sing(&c, 0, 2b, F#4, 90, \"a\"); return vocals_mix(&c); }\n"
        "sound solo_dry(void) { tempo(60bpm); vocals c = vocals_new(VOCALS_SOLO, 4b); c.room = 0; sing(&c, 0, 2b, A3, 90, \"a\"); return vocals_mix(&c); }\n"
        "sound lama(void) { tempo(60bpm); vocals c = vocals_new(VOCALS_TIBETAN, 6b); sing(&c, 0, 2b, C3, 100, \"a\"); return vocals_mix(&c); }\n"
        "sound lama_dry(void) { tempo(60bpm); vocals c = vocals_new(VOCALS_TIBETAN, 6b); c.echo = 0; sing(&c, 0, 2b, C3, 100, \"a\"); return vocals_mix(&c); }\n"
        "int words(void) { vocals c = vocals_new(VOCALS_GREGORIAN, 8b); note m[4] = { D3, F3, G3, A3 };\n"
        "    sing_words(&c, 0, m, 4, 1b, \"glo-ri-am\"); return c.count * 100 + c.art[2].n * 10 + c.art[2].tail; }\n"
        "int gabc(void) { tempo(60bpm); vocals c = vocals_new(VOCALS_GREGORIAN, 60b);\n"
        "    uint32_t e = sing_gabc(&c, 0, \"(c3) VE(e[alt:x])ni(f) Cre(e[ll:1]d)á(e)tor(fe) Spí(h')ri(i)tus,(h.) (;) Men(h)tes(e') tu(f)ó(h)rum(ih) ví(i')si(j)ta :(i.) (:) \"\n"
        "        \"Im(h)ple(ij) su(hg)pér(fe)na(hi) grá(e')ti(f)a(h.) (;) Quae(gh) tu(f) cre(e[ll:1]d)á(f)sti(fgf) pé(e')cto(d)ra.(e.) (::)\", 1b);\n"
        "    int ok = c.count == 43 && (int)c.notes.events[0].pitch == 55 && (int)c.notes.events[3].pitch == 53 && (int)c.notes.events[17].pitch == 64\n"
        "        && c.notes.events[9].length == 2b && (int)c.notes.events[31].pitch == 59 && (int)c.art[31].code[0] == VC_E\n"
        "        && c.art[10].lead == 1 && c.art[10].tail == 1 && (int)c.art[10].code[1] == VC_E && (int)c.art[2].code[0] == VC_E && (int)c.art[3].code[0] == VC_E;\n"
        "    return ok * 1000000 + (int)(e / 960); }\n"
        "int line(void) { tempo(60bpm); vocals c = vocals_new(VOCALS_SOLO, 8b); c.room = 0;\n"
        "    sing(&c, 0, 1b, C4, 90, \"a\"); sing(&c, 1b, 1b, D4, 90, \"a\");\n"
        "    sing(&c, 4b, 1b, C4, 90, \"a\"); sing(&c, 4b, 1b, E4, 90, \"a\"); sing(&c, 5b, 1b, F4, 90, \"a\");\n"
        "    vocals_mix(&c); return c.art[1].legato_in * 100 + c.art[0].legato_out * 10 + c.art[4].legato_in; }\n";
    cm7_program *p = cm7_compile(src, "vocals.cm7");
    CHECK(cm7_ok(p), "vocals program: %s", cm7_errors(p));
    if (!cm7_ok(p)) { cm7_free(p); return; }
    sound a, b;
    if (cm7_render(p, "v_a", &a) && cm7_render(p, "v_i", &b)) {
        double a660 = hdb(&a, 1, 660), i660 = hdb(&b, 1, 660), a1980 = hdb(&a, 1, 1980), i1980 = hdb(&b, 1, 1980);
        CHECK(a660 > i660 + 10 && (i1980 - i660) > (a1980 - a660) + 20,
              "an a is open (660 Hz: a %.0f, i %.0f dB), an i is front (1980 over 660 Hz: i %.0f, a %.0f dB)", a660, i660, i1980 - i660, a1980 - a660);
        sound m;
        if (cm7_render(p, "v_m", &m)) {
            double ah = hdb(&a, 1, 2200) - hdb(&a, 1, 220), mh = hdb(&m, 1, 2200) - hdb(&m, 1, 220);
            /* real humming: the harmonics ~30-40 dB under the pitch by 2 kHz (the lips closed) */
            CHECK(mh < -35 && mh < ah - 8, "a hum is dark (2.2 kHz over the pitch: %.0f dB, an a %.0f dB)", mh, ah);
            sound_free(&m);
        } else CHECK(0, "render hum: %s", cm7_last_error(p));
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render vowels: %s", cm7_last_error(p));
    if (cm7_render(p, "monk", &a) && cm7_render(p, "monk0", &b)) {
        double s1 = hdb(&a, 1.5, 49) - hdb(&a, 1.5, 98), s0 = hdb(&b, 1.5, 49) - hdb(&b, 1.5, 98);
        CHECK(s1 > -25 && s0 < -40, "the monks' undertone: an octave under G2 at %.0f dB (none without it: %.0f dB)", s1, s0);
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render monks: %s", cm7_last_error(p));
    if (cm7_render(p, "monk_ot", &a)) {
        double top = -1e9;
        for (int h = 1; h <= 14; h++) { double v = hdb(&a, 2.2, 98 * h); if (v > top) top = v; }
        double o = hdb(&a, 2.2, 980), lo = hdb(&a, 2.2, 882), hi = hdb(&a, 2.2, 1078);
        CHECK(o > top - 6 && o > lo + 10 && o > hi + 10, "the 10th harmonic whistles: %.0f dB (loudest %.0f, beside it %.0f, %.0f)", o, top, lo, hi);
        sound_free(&a);
    } else CHECK(0, "render overtone: %s", cm7_last_error(p));
    if (cm7_render(p, "section", &a) && cm7_render(p, "solo_dry", &b)) {
        double e = 0, d = 0, sd = 0;
        for (uint32_t i = audio.rate / 2; i < audio.rate * 2 && i < a.frames; i++) { e += a.l[i] * a.l[i] + a.r[i] * a.r[i]; d += (a.l[i] - a.r[i]) * (a.l[i] - a.r[i]); }
        for (uint32_t i = 0; i < b.frames; i++) sd += fabs(b.l[i] - b.r[i]);
        bool fin = true;
        for (uint32_t i = 0; i < a.frames; i++) if (!isfinite(a.l[i]) || !isfinite(a.r[i])) { fin = false; break; }
        CHECK(fin && e > 0 && d / e > 0.02 && sd == 0, "a section is wide (side/total %.3f), a soloist in the middle (%.3g), all finite", d / (e + 1e-30), sd);
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render section: %s", cm7_last_error(p));
    if (cm7_render(p, "lama", &a) && cm7_render(p, "lama_dry", &b)) {
        /* MonkSynth's a: formants at 800 and 1150 Hz (C3's 6th and 9th harmonics) over the rest */
        double h6 = hdb(&b, 1, 130.81 * 6), h9 = hdb(&b, 1, 130.81 * 9), h3 = hdb(&b, 1, 130.81 * 3), h14 = hdb(&b, 1, 130.81 * 14);
        double tail = rms_db(&a, 2.2, 2.6), dry_tail = rms_db(&b, 2.2, 2.6), lmr = 0;
        for (uint32_t i = (uint32_t)(2.1 * audio.rate); i < (uint32_t)(2.6 * audio.rate) && i < a.frames; i++) lmr += fabs(a.l[i] - a.r[i]);
        CHECK(h6 > h3 + 10 && h9 > h14 + 20 && tail > dry_tail + 40 && lmr > 0,
              "the monk's a sits on 800/1150 Hz (%.0f, %.0f vs %.0f, %.0f dB) and echoes after the note, left and right apart (%.0f vs %.0f dB)", h6, h9, h3, h14, tail, dry_tail);
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render monk: %s", cm7_last_error(p));
    double got = 0;
    CHECK(cm7_call_number(p, "words", &got) && got == 421, "sing_words: 4 notes on 3 syllables, \"am\" sung a then m (%.0f, want 421)", got);
    /* 43 notes + dots (4) + breaths (0.5 + 1 + 0.5 + 1.5) = 50.5 beats */
    CHECK(cm7_call_number(p, "gabc", &got) && got == 1000050, "sing_gabc reads Veni Creator: pitches, dots, breaths, Latin vowels (%.0f, want 1000050)", got);
    CHECK(cm7_call_number(p, "line", &got) && got == 110, "touching notes are a line (legato), a chord isn't (%.0f, want 110)", got);
    cm7_free(p);
}

static void test_drum_kit(void)
{
    const char *src =
        "#include <drums>\n"
        "sound cym(int model, int piece, float beats) { tempo(60bpm); drumkit k = drumkit_new(4b); k.machine = true; k.cymbal_model = model;\n"
        "    strike(&k, 0, piece, 100, (uint32_t)(beats * 960)); return drums_stem(&k, STEM_CYMBALS); }\n"
        "sound hat_chime(void) { return cym(CYMBALS_CHIME, DRUM_HAT, 0.25); }\n"
        "sound hat_natural(void) { return cym(CYMBALS_NATURAL, DRUM_HAT, 0.25); }\n"
        "sound ride_chime(void) { return cym(CYMBALS_CHIME, DRUM_RIDE, 1); }\n"
        "sound ride_natural(void) { return cym(CYMBALS_NATURAL, DRUM_RIDE, 1); }\n"
        "sound hatk(float o) { tempo(60bpm); drumkit k = drumkit_new(4b); k.machine = true; hat(&k, 0, o, 100, 1920); return drums_stem(&k, STEM_CYMBALS); }\n"
        "sound h_closed(void) { return hatk(0); }\n"
        "sound h_half(void) { return hatk(0.45); }\n"
        "sound h_open(void) { return hatk(1); }\n"
        "sound open_choked(void) { tempo(60bpm); drumkit k = drumkit_new(4b); k.machine = true; hat(&k, 0, 1, 100, 240); return drums_stem(&k, STEM_CYMBALS); }\n"
        "sound kick_at(float tune) { tempo(60bpm); drumkit k = drumkit_new(4b); k.machine = true; k.kick_tune = tune; k.sympathy = 0; strike(&k, 0, DRUM_KICK, 100); return drums_stem(&k, STEM_KICK); }\n"
        "sound kick_up(void) { return kick_at(12); }\n"
        "sound snare_w(float w) { tempo(60bpm); drumkit k = drumkit_new(4b); k.machine = true; k.wires = w; strike(&k, 0, DRUM_SNARE, 100); return drums_stem(&k, STEM_SNARE); }\n"
        "sound wires_on(void) { return snare_w(1); }\n"
        "sound wires_off(void) { return snare_w(0); }\n"
        "sound sym(float a, int stem) { tempo(60bpm); drumkit k = drumkit_new(4b); k.machine = true; k.sympathy = a; strike(&k, 0, DRUM_KICK, 110); return drums_stem(&k, stem); }\n"
        "sound sym_wires(void) { return sym(1, STEM_SNARE); }\n"
        "sound sym_hum(void) { return sym(1, STEM_TOMS); }\n"
        "sound sym_off(void) { return sym(0, STEM_SNARE); }\n"
        "sound pieces(void) { tempo(120bpm); drumkit k = drumkit_new(16b); k.machine = true;\n"
        "    const int p[8] = { DRUM_SPLASH, DRUM_CHINA, DRUM_CRASH2, DRUM_SWELL, DRUM_HALF, DRUM_CRASH, DRUM_RIDE, DRUM_BELL };\n"
        "    for (int i = 0; i < 8; i++) strike(&k, i * 1920, p[i], 120, 1500); for (int i = 0; i < 10; i++) hat(&k, 960 * i + 480, i / 9.0, 90, 400); return drums_mix(&k); }\n"
        "sound presets(void) { tempo(120bpm); drumkit k = drumkit_new(8 * 4b * 8); uint32_t at = 0;\n"
        "    for (int p = DRUMKIT_STUDIO; p <= DRUMKIT_POP; p++) { drumkit_preset(&k, p); at = drum_section(&k, at, 1, GROOVE_ROCK, 0.9, 0.9, END_FILL); }\n"
        "    return drums_mix(&k); }\n";
    cm7_program *p = cm7_compile(src, "kit.cm7");
    CHECK(cm7_ok(p), "kit program: %s", cm7_errors(p));
    if (!cm7_ok(p)) { cm7_free(p); return; }
    uint32_t R = audio.rate;
    sound a, b, c;
    if (cm7_render(p, "hat_chime", &a) && cm7_render(p, "hat_natural", &b)) {
        double pa = peakiness_db(&a, 0, R / 16, 4000, 12000), pb = peakiness_db(&b, 0, R / 16, 4000, 12000);
        CHECK(pb < 20 && pa > pb + 10, "the natural hat is a hiss, the chime one rings tones: %.0f dB vs %.0f dB peak over median", pb, pa);
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render hats: %s", cm7_last_error(p));
    if (cm7_render(p, "ride_chime", &a) && cm7_render(p, "ride_natural", &b)) {
        double pa = peakiness_db(&a, R / 10, R / 8, 3000, 12000), pb = peakiness_db(&b, R / 10, R / 8, 3000, 12000);
        CHECK(pb < pa - 10, "the natural ride washes, the chime one rings: %.0f vs %.0f dB", pb, pa);
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render rides: %s", cm7_last_error(p));
    if (cm7_render(p, "h_closed", &a) && cm7_render(p, "h_half", &b) && cm7_render(p, "h_open", &c)) {
        double x = rms_db(&a, 0.15, 0.4), y = rms_db(&b, 0.15, 0.4), z = rms_db(&c, 0.15, 0.4);
        CHECK(x < y - 6 && y < z, "a half-open hat rings between closed and open: %.0f < %.0f < %.0f dB", x, y, z);
        sound_free(&a); sound_free(&b); sound_free(&c);
    } else CHECK(0, "render hat openings: %s", cm7_last_error(p));
    if (cm7_render(p, "h_open", &a) && cm7_render(p, "open_choked", &b)) {
        double d = rms_db(&a, 0.4, 0.7) - rms_db(&b, 0.4, 0.7);
        CHECK(d > 20, "the foot closes an open hat when the note ends: %.0f dB less after", d);
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render choke: %s", cm7_last_error(p));
    if (cm7_render(p, "kick_up", &a)) {
        double cts = peak_cents(&a, R / 12, R / 4, 104);
        CHECK(fabs(cts) < 30, "kick_tune +12: the kick an octave up, at 104 Hz (%+.0f cents)", cts);
        sound_free(&a);
    } else CHECK(0, "render kick tune: %s", cm7_last_error(p));
    if (cm7_render(p, "wires_on", &a) && cm7_render(p, "wires_off", &b)) {
        double ea = 0, eb = 0;
        for (double f = 3000; f <= 8000; f += 250) { double x = level_at(&a, 0, R / 8, f), y = level_at(&b, 0, R / 8, f); ea += x * x; eb += y * y; }
        double d = 10 * log10(ea / (eb + 1e-30));
        CHECK(d > 10, "wires 0: the snare's buzz goes (%.0f dB less 3-8 kHz)", d);
        sound_free(&a); sound_free(&b);
    } else CHECK(0, "render wires: %s", cm7_last_error(p));
    if (cm7_render(p, "sym_wires", &a) && cm7_render(p, "sym_hum", &b) && cm7_render(p, "sym_off", &c)) {
        double w = rms_db(&a, 0, 0.3), h = rms_db(&b, 0, 0.5), o = rms_db(&c, 0, 0.3);
        CHECK(w > -70 && h > -80 && o < -120, "sympathy: a kick stirs the snare's wires (%.0f dB) and the rack tom (%.0f dB); off, nothing (%.0f dB)", w, h, o);
        sound_free(&a); sound_free(&b); sound_free(&c);
    } else CHECK(0, "render sympathy: %s", cm7_last_error(p));
    if (cm7_render(p, "pieces", &a)) { CHECK(finite_sound(&a), "splash, china, crash 2, the swell and every hat opening stay finite"); sound_free(&a); }
    else CHECK(0, "render pieces: %s", cm7_last_error(p));
    if (cm7_render(p, "presets", &a)) { CHECK(finite_sound(&a), "every kit preset renders finite"); sound_free(&a); }
    else CHECK(0, "render presets: %s", cm7_last_error(p));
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
    test_pedals();
    test_drums();
    test_drummer();
    test_drum_kit();
    test_vocals();
    test_humanize();
    test_convolve();
    test_modal();
    printf("%d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
