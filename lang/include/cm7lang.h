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

/* The song as it is written to a file: main() then its loop() passes
 * (loop_count, or once), through the master limiter. Rendered by the same
 * stream live play uses, so a file and a live play are the same samples. */
bool        cm7_master(cm7_program *p, const char *function, sound *out);

/* Playing into a stream (audio.h): the function (or main()) goes in at
 * frame 0, and each cm7_player_next() adds the next pass of loop() right
 * after what is there, committing the stream up to it. Live play calls
 * next() while the stream plays; cm7_master() calls it loop_count times. */
typedef struct cm7_player cm7_player;
cm7_player *cm7_player_new(cm7_program *p, const char *function, audio_stream *st);  /* NULL: cm7_last_error() */
bool        cm7_player_next(cm7_player *pl);          /* false: no loop(), or it failed */
bool        cm7_player_loops(const cm7_player *pl);   /* main() with a loop() */
int         cm7_player_passes(const cm7_player *pl);  /* loop_count() asked for (0: it didn't say) */
int         cm7_player_pass(const cm7_player *pl);    /* passes added so far */
int64_t     cm7_player_cursor(const cm7_player *pl);  /* frame where the next pass starts */
const sound *cm7_player_marks(const cm7_player *pl);  /* the notes played so far, for //midi */
void        cm7_player_free(cm7_player *pl);

/* Run a function that takes nothing and returns a number. */
bool cm7_call_number(cm7_program *p, const char *function, double *out);

/* Live play: run one pass of loop() (pass 0, 1, ...). */
bool cm7_has_loop(const cm7_program *p);

/* The standard libraries (#include <name>): the text of <name>, or NULL;
 * and the name of the i-th one (NULL past the last). */
const char *cm7_std_library(const char *name);
const char *cm7_std_library_name(int i);
bool cm7_render_loop_pass(cm7_program *p, int pass, sound *out);

/* printf output: to the hook instead of stdout. */
void cm7_on_print(cm7_program *p, void (*hook)(void *ctx, const char *text), void *ctx);

/* //show values: called for each shown line as it runs. */
void cm7_on_show(cm7_program *p, void (*hook)(void *ctx, int line, const char *name, const char *text), void *ctx);
