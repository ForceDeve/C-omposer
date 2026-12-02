/*
 * cm7lang.h — the Cm7 language: compile a program, run its functions.
 *
 *     cm7_program *p = cm7_compile(text, "song.cm7");
 *     if (!cm7_ok(p)) puts(cm7_errors(p));
 *     sound s;
 *     if (cm7_render(p, "main", &s)) sound_save(&s, "song.wav");
 *     cm7_free(p);
 *
 * No C compiler involved: programs are checked by Cm7's own front end and
 * run by its interpreter. Errors are "file:line:col: message" lines.
 */
#pragma once

#include "audio.h"

#include <stdbool.h>

typedef struct Program cm7_program;

/* Never NULL; check cm7_ok(). */
cm7_program *cm7_compile(const char *text, const char *file);
bool         cm7_ok(const cm7_program *p);
const char  *cm7_errors(const cm7_program *p);     /* "" when ok */
void         cm7_free(cm7_program *p);

/* What a top-level function is, for players and editors. */
typedef enum {
    CM7_FN_SOUND,      /* returns a sound: played as is            */
    CM7_FN_PART,       /* notes: played on a plain beep            */
    CM7_FN_NOTE,       /* a note: a beep                           */
    CM7_FN_CHORD,      /* a chord: a beep chord                    */
    CM7_FN_VOICE,      /* float/stereo f(voice v): a short phrase  */
    CM7_FN_SONG,       /* main(), loop() or anything else: what it play()s */
    CM7_FN_NOT_PLAYABLE
} cm7_fn_kind;

typedef struct { const char *name; int line; cm7_fn_kind kind; } cm7_function;

/* The program's own functions (not the library's), in source order. */
int cm7_functions(const cm7_program *p, cm7_function *out, int max);

/* Run a function and give the sound it makes (see cm7_fn_kind). "main"
 * runs main() and then loop() as many times as loop_count() asked (once
 * if it didn't). Global variables are set up before the first run. On an
 * error returns false and cm7_last_error() says where. */
bool        cm7_render(cm7_program *p, const char *function, sound *out);
/* The same, as a recipe: runs the song's code but renders nothing; play it
 * (audio_stream) or render it (sound_materialize). Identical samples. */
bool        cm7_song(cm7_program *p, const char *function, sound *out);
const char *cm7_last_error(const cm7_program *p);
/* Passes of loop() for cm7_render("main"), overriding loop_count() (0 = the program's). */
void        cm7_set_loop_count(int n);

/* Run a function that takes nothing and returns a number. */
bool cm7_call_number(cm7_program *p, const char *function, double *out);

/* Live play: run one pass of loop() (pass 0, 1, ...). */
bool cm7_has_loop(const cm7_program *p);
bool cm7_render_loop_pass(cm7_program *p, int pass, sound *out);

/* printf output: to the hook instead of stdout. */
void cm7_on_print(cm7_program *p, void (*hook)(void *ctx, const char *text), void *ctx);

/* //show values: called for each shown line as it runs. */
void cm7_on_show(cm7_program *p, void (*hook)(void *ctx, int line, const char *name, const char *text), void *ctx);
