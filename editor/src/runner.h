/*
 * runner.h — builds the song in the background and runs single functions
 * from it, in a separate process (a crashing song can't take the editor
 * down). Also plays the rendered audio.
 *
 * Builds are cached: asking again for the same text reuses the last build.
 */
#pragma once

#include <glib.h>

typedef struct Runner Runner;

typedef void (*RunnerBuildDone)(gboolean ok, const char *log, gpointer data);
typedef void (*RunnerRenderDone)(gboolean ok, const char *output, const char *path, gpointer data);
typedef void (*RunnerPlayDone)(gpointer data);

Runner     *runner_new(void);
void        runner_free(Runner *r);          /* pending callbacks are dropped */
const char *runner_dir(Runner *r);           /* scratch directory for renders */
/* Songs run in this folder (the project), so load_sample("samples/x.wav") works. */
void        runner_set_cwd(Runner *r, const char *dir);

/* `done` gets `data` and owns it from then on. If the runner is freed first,
 * `done` is never called and `free_data` (may be NULL) releases `data`. */
void runner_build(Runner *r, const char *text, const char *label,
                  RunnerBuildDone done, gpointer data, GDestroyNotify free_data);

/* Render one function of the last successful build to `path`. */
void runner_render(Runner *r, const char *function, const char *path,
                   RunnerRenderDone done, gpointer data, GDestroyNotify free_data);
/* The same, for something nobody is waiting to hear (//viz panels): it gives
 * way to live play. Pressing play stops it at once (it holds the song lock
 * and render threads play needs), and it runs again when playing ends;
 * `done` is called once, with the finished render. */
void runner_render_background(Runner *r, const char *function, const char *path,
                              RunnerRenderDone done, gpointer data, GDestroyNotify free_data);

/* Where a render of `path` leaves its //midi and //show side files
 * (<prefix>.notes, <prefix>.show): next to renders in the scratch
 * directory, and in the scratch directory for exports elsewhere. */
char *runner_info_prefix(Runner *r, const char *path);

/* Live play: `function` of the last successful build (main(): then its
 * loop() passes, until loop_count() or ■) renders while it plays, so it
 * starts at once; the samples are the ones compiling it would write.
 * //show and //midi info goes where a render of info_path would leave it.
 * Events come on the main thread: OUTPUT (printf, errors), STARTED (sound
 * is coming out), AUDIO (what was just played, for the visualizer),
 * FAILED, ENDED (always last). */
typedef enum {
    RUNNER_LIVE_OUTPUT, RUNNER_LIVE_STARTED, RUNNER_LIVE_AUDIO,
    RUNNER_LIVE_POSITION,     /* frames: how far the sound that is heard has got */
    RUNNER_LIVE_INFO,         /* a loop() pass went in: //midi and //show info for the song so far */
    RUNNER_LIVE_FAILED, RUNNER_LIVE_ENDED
} RunnerLiveEvent;
typedef void (*RunnerLiveCb)(RunnerLiveEvent ev, const char *text, const float *l, const float *r,
                             guint frames, gpointer data);
/* free_data releases data after the last event (also when stopped or the runner goes first). */
gboolean runner_live(Runner *r, const char *function, const char *info_path, RunnerLiveCb cb, gpointer data,
                     GDestroyNotify free_data, char **error);
gboolean runner_live_playing(Runner *r);

/* Play an audio file (stops anything already playing). */
gboolean runner_play(Runner *r, const char *path, RunnerPlayDone done, gpointer data, char **error);
void     runner_stop(Runner *r);
