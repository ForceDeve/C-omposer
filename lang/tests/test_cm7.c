/*
 * test_cm7.c — the Cm7 language: front end, interpreter, safety, library.
 */
#include "cm7lang.h"
#include "music.h"
#include "voice.h"
#include "../src/cm7/cm7i.h"

#include <locale.h>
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
    printf("%d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
