/*
 * api.c — cm7lang.h: compiling and running programs.
 */
#include "run.h"
#include "cm7lang.h"
#include "cm7.h"

#define _GNU_SOURCE
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Cm7 reads and writes numbers the same everywhere: 0.5 is a half even in
 * a host whose locale writes "0,5" (GTK switches the process to the
 * user's locale). The switch is per thread, so the host is untouched. */
static locale_t c_numbers(void)
{
    static locale_t l;
    if (!l) l = newlocale(LC_ALL_MASK, "C", (locale_t)0);
    return l;
}

static int loop_count_cli;
void cm7_set_loop_count(int n) { loop_count_cli = n; }

/* the program's run state lives in the program */
typedef struct { bool globals_done; char err[600]; } RunState;
#define state_of(p) ((RunState *)(void *)&(p)->globals_done)

/* voices.c / prelude.c */
void cm7_voices_install(void);
float  cm7_voice_mono(voice_state *v);       /* native.c: the engine calls Cm7 voices through these */
stereo cm7_voice_stereo(voice_state *v);
void cm7_globals_lock(void);
void cm7_globals_unlock(void);
void cm7_rand_reset(void);

cm7_program *cm7_compile(const char *text, const char *file)
{
    cm7_voices_install();
    locale_t old = uselocale(c_numbers());
    cm7_program *p = program_build(text, file);
    uselocale(old);
    return p;
}
bool cm7_ok(const cm7_program *p) { return p->ok; }
const char *cm7_errors(const cm7_program *p) { return p->diags.text ? p->diags.text : ""; }

void cm7_free(cm7_program *p)
{
    if (!p) return;
    ctx_forget_thread();
    program_free(p);
}

void cm7_on_print(cm7_program *p, void (*hook)(void *, const char *), void *ctx)
{
    p->print_hook = hook;
    p->print_ctx = ctx;
}

/* globals back to how the program starts (every ▶ starts fresh) */
static void reset_globals(cm7_program *p)
{
    cm7_globals_lock();
    for (int i = 0; i < p->nglob; i++) {
        val_release(p->gtype[i], p->gaddr[i]);
        memset(p->gaddr[i], 0, (size_t)p->gtype[i]->size);
    }
    p->globals_done = false;
    cm7_rand_reset();                            /* rand() gives the same numbers every render */
    cm7_globals_unlock();
}

/* The song's code runs with sounds as recipes (nothing renders until the
 * song is played or written), and holding the globals voices copy from. */
static void song_code_begin(void) { cm7_globals_lock(); audio_lazy(true); }
static void song_code_end(void) { audio_lazy(false); cm7_globals_unlock(); }

void cm7_on_show(cm7_program *p, void (*hook)(void *, int, const char *, const char *), void *ctx)
{
    p->show_hook = hook;
    p->show_ctx = ctx;
}

const char *cm7_last_error(const cm7_program *p) { return state_of(p)->err; }

static bool is_user(const cm7_program *p, Func *f)
{
    return f->ast && f->pos.file && !strcmp(f->pos.file, p->file) && f->body;
}

static cm7_fn_kind kind_of(Func *f)
{
    FuncSig *s = f->sig;
    Type *r = type_unconst(s->ret);
    if (f->is_voice && (r->k == T_FLOAT || r->k == T_F32 || (r->k == T_STRUCT && r->name && !strcmp(r->name, "stereo"))))
        return CM7_FN_VOICE;
    if (!strcmp(f->name, "loop") && s->n == 1 && type_is_int(type_unconst(s->params[0]))) return CM7_FN_SONG;
    for (int i = 0; i < s->n; i++) {
        Type *t = type_unconst(s->params[i]);
        bool chord = t->k == T_STRUCT && t->name && !strcmp(t->name, "chord");
        if (t->k != T_NOTE && !chord) return CM7_FN_NOT_PLAYABLE;
    }
    if (r->k == T_SOUND) return CM7_FN_SOUND;
    if (r->k == T_PART) return CM7_FN_PART;
    if (r->k == T_NOTE) return CM7_FN_NOTE;
    if (r->k == T_STRUCT && r->name && !strcmp(r->name, "chord")) return CM7_FN_CHORD;
    return CM7_FN_SONG;
}

int cm7_functions(const cm7_program *p, cm7_function *out, int max)
{
    int n = 0;
    for (int i = 1; i < p->nfuncs && n < max; i++) {
        Func *f = p->funcs[i];
        if (!is_user(p, f)) continue;
        out[n].name = f->name;
        out[n].line = f->pos.line;
        out[n].kind = kind_of(f);
        n++;
    }
    return n;
}

bool cm7_has_loop(const cm7_program *p) { return program_find((cm7_program *)p, "loop") != NULL; }

typedef struct { const char *name, *text; } StdLib;
extern const StdLib cm7_std_libs[];
const char *cm7_std_library(const char *name)
{
    for (int i = 0; name && cm7_std_libs[i].name; i++) if (!strcmp(cm7_std_libs[i].name, name)) return cm7_std_libs[i].text;
    return NULL;
}
const char *cm7_std_library_name(int i)
{
    for (int k = 0; cm7_std_libs[k].name; k++) if (k == i) return cm7_std_libs[k].name;
    return NULL;
}

/* ---- running ------------------------------------------------------ */

static bool fail(cm7_program *p, Ctx *x)
{
    snprintf(state_of(p)->err, sizeof state_of(p)->err, "%s", x->err[0] ? x->err : "the program stopped");
    return false;
}

static bool prepare(cm7_program *p, Ctx **xo)
{
    if (!p->ok) { snprintf(state_of(p)->err, sizeof state_of(p)->err, "the program has errors"); return false; }
    Ctx *x = ctx_current(p);
    x->failed = false;
    x->err[0] = 0;
    x->depth = 0;
    x->sp = 0;
    x->fp = x->stack;
    *xo = x;
    RunState *s = state_of(p);
    if (!s->globals_done) {
        if (!run_globals(p, x)) return fail(p, x);
        s->globals_done = true;
    }
    return true;
}

/* call f with defaults for note/chord parameters (C4, C major) */
static bool call_simple(cm7_program *p, Ctx *x, Func *f, Val *out, unsigned char *ret, int pass)
{
    Val args[8];
    chord cmaj = chord_of(3, 60, 64, 67);
    for (int i = 0; i < f->sig->n && i < 8; i++) {
        Type *t = type_unconst(f->sig->params[i]);
        if (t->k == T_NOTE) args[i].i = 60;
        else if (type_is_int(t)) args[i].i = pass;                      /* loop(pass) */
        else args[i].p = &cmaj;
    }
    jmp_buf trap;
    x->trap = &trap;
    if (setjmp(trap)) { x->trap = NULL; return fail(p, x); }
    *out = call_func(x, f, args, ret);
    x->trap = NULL;
    return true;
}

static bool run_to_sound(cm7_program *p, Func *f, sound *out, int pass)
{
    Ctx *x;
    if (!prepare(p, &x)) return false;
    unsigned char ret[256] __attribute__((aligned(16)));
    Val v;
    audio.bpm = audio.bpm > 0 ? audio.bpm : 120;
    (void)cm7_take_song();                      /* start from an empty song */
    cm7_fn_kind k = kind_of(f);
    bool ok = call_simple(p, x, f, &v, ret, pass);
    if (!ok) return false;
    switch (k) {
    case CM7_FN_SOUND: {
        Obj *o = v.p;
        *out = o ? sound_copy(OBJ_SOUND_OF(o)) : (sound){ 0 };
        obj_release(o);
        sound rest_of = cm7_take_song();       /* anything it play()ed too */
        if (rest_of.frames || rest_of.node) *out = sound_mix(*out, rest_of); else sound_free(&rest_of);
        return true;
    }
    case CM7_FN_PART: {
        Obj *o = v.p;
        part pt = o ? part_copy(OBJ_PART_OF(o)) : part_new(0);
        obj_release(o);
        *out = beep_part(pt);
        return true;
    }
    case CM7_FN_NOTE: *out = beep((note)v.i, BEATS(1)); return true;
    case CM7_FN_CHORD: { chord c; memcpy(&c, ret, sizeof c); *out = beep_chord(c, BEATS(2)); return true; }
    default: *out = cm7_take_song(); return true;
    }
}

static bool loop_pass_impl(cm7_program *p, int pass, sound *out)
{
    Func *f = program_find(p, "loop");
    if (!f) { snprintf(state_of(p)->err, sizeof state_of(p)->err, "there is no loop()"); return false; }
    return run_to_sound(p, f, out, pass);
}

static bool render_impl(cm7_program *p, const char *function, sound *out)
{
    *out = (sound){ 0 };
    reset_globals(p);
    audio.bpm = 120;
    Func *f = program_find(p, function);
    if (!f) {
        if (!strcmp(function, "main") && cm7_has_loop(p)) f = NULL;
        else { snprintf(state_of(p)->err, sizeof state_of(p)->err, "there is no %s()", function); return false; }
    }
    /* a voice: play the audition phrase on it */
    if (f && kind_of(f) == CM7_FN_VOICE) {
        Ctx *x;
        if (!prepare(p, &x)) return false;
        instrument ins = { 0 };
        jmp_buf trap;
        x->trap = &trap;
        if (setjmp(trap)) { x->trap = NULL; return fail(p, x); }
        /* the same trampoline a song's instrument gets: the engine then knows
         * it's Cm7 code (what it reads, whether its notes can run in parallel) */
        Type *r = type_unconst(f->sig->ret);
        if (r->k == T_STRUCT) ins.voice_stereo = cm7_voice_stereo; else ins.voice = cm7_voice_mono;
        ins.user = f;
        part phrase = cm7_audition();
        *out = instrument_render(&ins, &phrase);
        part_free(&phrase);
        x->trap = NULL;
        if (x->failed) return fail(p, x);
        return true;
    }
    if (f && strcmp(function, "main")) return run_to_sound(p, f, out, 0);

    /* main(), then loop() */
    cm7_loop_count = 0;
    sound song = { 0 };
    int forced = loop_count_cli;
    if (f && !run_to_sound(p, f, &song, 0)) return false;
    if (cm7_has_loop(p)) {
        int n = forced > 0 ? forced : cm7_loop_count > 0 ? cm7_loop_count : 1;
        if (forced <= 0 && cm7_loop_count <= 0) fprintf(stderr, "loop() played once: say how many times with loop_count(n) in main(), or --loop-count n\n");
        for (int i = 0; i < n; i++) {
            sound pass;
            if (!loop_pass_impl(p, i, &pass)) { sound_free(&song); return false; }
            song = sound_then(song, pass);
        }
    }
    *out = song;
    return true;
}

/* ---- playing into a stream: what compile and live both do ----------- */

struct cm7_player {
    cm7_program  *p;
    audio_stream *st;
    bool     song;          /* main(): loop() passes follow */
    int      pass;          /* passes added */
    int64_t  cursor;        /* where the next pass starts */
    sound    marks;         /* what was played, for //midi */
};

static bool player_add(cm7_player *pl, sound s)
{
    sound_marks_take(&pl->marks, &s, pl->cursor);
    uint32_t len = s.length;
    bool ok = audio_stream_add(pl->st, s, pl->cursor);
    pl->cursor += len;
    pl->marks.length = (uint32_t)pl->cursor;       /* //midi: the song so far is this long */
    audio_stream_commit(pl->st, pl->cursor);      /* nothing more goes before the next pass */
    if (!ok) snprintf(state_of(pl->p)->err, sizeof state_of(pl->p)->err, "the stream didn't take the song");
    return ok;
}

cm7_player *cm7_player_new(cm7_program *p, const char *function, audio_stream *st)
{
    cm7_player *pl = calloc(1, sizeof *pl);
    if (!pl) return NULL;
    pl->p = p;
    pl->st = st;
    locale_t old = uselocale(c_numbers());
    song_code_begin();
    bool ok;
    sound first = { 0 };
    Func *f = program_find(p, function);
    bool is_main = !strcmp(function, "main");
    if (!f && !(is_main && cm7_has_loop(p))) {
        snprintf(state_of(p)->err, sizeof state_of(p)->err, "there is no %s()", function);
        ok = false;
    } else if (!is_main || (f && kind_of(f) == CM7_FN_VOICE)) {
        ok = render_impl(p, function, &first);      /* one function: its sound */
    } else {
        reset_globals(p);
        audio.bpm = 120;
        cm7_loop_count = 0;
        pl->song = cm7_has_loop(p);
        ok = !f || run_to_sound(p, f, &first, 0);
    }
    song_code_end();
    uselocale(old);
    if (ok) ok = player_add(pl, first);
    else sound_free(&first);
    if (!ok) { cm7_player_free(pl); return NULL; }
    return pl;
}

bool cm7_player_next(cm7_player *pl)
{
    if (!pl->song) return false;
    locale_t old = uselocale(c_numbers());
    song_code_begin();
    sound pass;
    bool ok = loop_pass_impl(pl->p, pl->pass, &pass);
    song_code_end();
    uselocale(old);
    if (!ok) return false;
    pl->pass++;
    return player_add(pl, pass);
}

bool    cm7_player_loops(const cm7_player *pl) { return pl->song; }
int     cm7_player_passes(const cm7_player *pl) { (void)pl; return loop_count_cli > 0 ? loop_count_cli : cm7_loop_count; }
int     cm7_player_pass(const cm7_player *pl) { return pl->pass; }
int64_t cm7_player_cursor(const cm7_player *pl) { return pl->cursor; }
const sound *cm7_player_marks(const cm7_player *pl) { return &pl->marks; }

void cm7_player_free(cm7_player *pl)
{
    if (!pl) return;
    sound_free(&pl->marks);
    free(pl);
}

/* The song as it is written to a file: main() then its loop() passes
 * (loop_count, or once), through the master limiter, rendered by the same
 * stream live play uses: the samples you hear are the samples you get. */
bool cm7_master(cm7_program *p, const char *function, sound *out)
{
    *out = (sound){ 0 };
    audio_stream *st = audio_stream_new(true);
    if (!st) { snprintf(state_of(p)->err, sizeof state_of(p)->err, "out of memory"); return false; }
    cm7_player *pl = cm7_player_new(p, function, st);
    bool ok = pl != NULL;
    if (ok && cm7_player_loops(pl)) {
        int n = cm7_player_passes(pl);
        if (n <= 0) {
            n = 1;
            fprintf(stderr, "loop() played once: say how many times with loop_count(n) in main(), or --loop-count n\n");
        }
        for (int i = 0; i < n && ok; i++) ok = cm7_player_next(pl);
    }
    audio_stream_close(st);
    size_t cap = 0;
    uint32_t got = 0;
    float *L = NULL, *R = NULL;
    while (ok) {
        if (got + 65536 > cap) {
            size_t nc = cap ? cap * 2 : 1 << 20;
            float *nl = realloc(L, nc * sizeof *nl);
            if (nl) L = nl;
            float *nr = nl ? realloc(R, nc * sizeof *nr) : NULL;
            if (!nl || !nr) { ok = false; snprintf(state_of(p)->err, sizeof state_of(p)->err, "out of memory"); break; }
            R = nr;
            cap = nc;
        }
        uint32_t k = audio_stream_read(st, L + got, R + got, 65536);
        got += k;
        if (k < 65536) break;
    }
    if (ok && audio_stream_error(st)) {
        ok = false;
        snprintf(state_of(p)->err, sizeof state_of(p)->err, "%s", audio_stream_error(st));
    }
    if (ok) {
        out->l = L;
        out->r = R;
        out->frames = got;
        out->length = (uint32_t)cm7_player_cursor(pl);
        sound_marks_take(out, (sound *)cm7_player_marks(pl), 0);
    } else {
        free(L);
        free(R);
    }
    cm7_player_free(pl);
    audio_stream_free(st);
    return ok;
}

static bool call_number_impl(cm7_program *p, const char *function, double *out)
{
    reset_globals(p);
    Func *f = program_find(p, function);
    if (!f) { snprintf(state_of(p)->err, sizeof state_of(p)->err, "there is no %s()", function); return false; }
    Ctx *x;
    if (!prepare(p, &x)) return false;
    unsigned char ret[256] __attribute__((aligned(16)));
    Val v;
    if (!call_simple(p, x, f, &v, ret, 0)) return false;
    Type *r = type_unconst(f->sig->ret);
    *out = type_is_float(r) ? v.f : r->k == T_U64 ? (double)v.u : (double)v.i;
    return true;
}

/* Render a song's recipe into samples. A voice that fails stops it, with
 * the voice's line and reason. */
static bool render_samples(cm7_program *p, sound *s)
{
    Ctx *x = ctx_current(p);
    x->failed = false;
    x->err[0] = 0;
    bool ok = sound_materialize(s);
    if (x->failed) ok = fail(p, x);
    else if (!ok) snprintf(state_of(p)->err, sizeof state_of(p)->err, "%s", audio_render_error());
    if (!ok) sound_free(s);
    return ok;
}

bool cm7_song(cm7_program *p, const char *function, sound *out)
{
    locale_t old = uselocale(c_numbers());
    song_code_begin();
    bool ok = render_impl(p, function, out);
    song_code_end();
    uselocale(old);
    return ok;
}

bool cm7_render(cm7_program *p, const char *function, sound *out)
{
    return cm7_song(p, function, out) && render_samples(p, out);
}

bool cm7_render_loop_pass(cm7_program *p, int pass, sound *out)
{
    locale_t old = uselocale(c_numbers());
    song_code_begin();
    bool ok = loop_pass_impl(p, pass, out);
    song_code_end();
    uselocale(old);
    return ok && render_samples(p, out);
}

bool cm7_call_number(cm7_program *p, const char *function, double *out)
{
    locale_t old = uselocale(c_numbers());
    bool ok = call_number_impl(p, function, out);
    uselocale(old);
    return ok;
}
