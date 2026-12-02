/*
 * runner.c — compiling the song, rendering its functions, playback.
 *
 * Cm7 runs in-process: the language's own compiler and interpreter, in a
 * worker thread (no C compiler, no build step). Cm7 code can't crash the
 * editor: its errors stop the run with a message.
 */
#include "runner.h"

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <unistd.h>

#include "cm7.h"
#include "cm7lang.h"

/* The compiler and the song play() collects into are shared by the whole
 * process, so compiles and renders (from any tab) take turns. */
static GMutex cm7_lock;

/* a compiled program, shared by the runner and the renders using it */
typedef struct { cm7_program *p; } Prog;

static Prog *prog_ref(Prog *p) { return p ? g_atomic_rc_box_acquire(p) : NULL; }
static void prog_clear(gpointer data)
{
    Prog *p = data;
    g_mutex_lock(&cm7_lock);
    cm7_free(p->p);
    g_mutex_unlock(&cm7_lock);
}
static void prog_unref(Prog *p) { if (p) g_atomic_rc_box_release_full(p, prog_clear); }

struct Runner {
    char         *dir;
    Prog         *prog;          /* the last successful build */
    char         *built_hash;    /* hash of the text it was built from */
    char         *built_log;
    GCancellable *cancel;        /* cancelled when the editor goes away */

    gboolean      building;
    /* the latest build asked for while one was running, and everyone
     * waiting for it (they all get that newest build's result) */
    char         *pending_text, *pending_label;
    GArray       *pending_waiters;   /* Waiter */

    GSubprocess  *player;
    guint         player_gen;
    char         *cwd;
};

typedef struct { RunnerBuildDone done; gpointer data; GDestroyNotify free_data; } Waiter;

static void drop_waiters(GArray *waiters)
{
    for (guint i = 0; i < waiters->len; i++) {
        Waiter *w = &g_array_index(waiters, Waiter, i);
        if (w->free_data) w->free_data(w->data);
    }
    g_array_set_size(waiters, 0);
}

/* ------------------------------------------------------------------ */

Runner *runner_new(void)
{
    Runner *r = g_atomic_rc_box_new0(Runner);
    r->dir = g_dir_make_tmp("c-omposer-XXXXXX", NULL);
    if (!r->dir) r->dir = g_strdup(g_get_tmp_dir());
    r->cancel = g_cancellable_new();
    r->pending_waiters = g_array_new(FALSE, FALSE, sizeof(Waiter));
    return r;
}

static void runner_clear(gpointer data)
{
    Runner *r = data;
    /* remove our scratch files */
    GDir *d = g_dir_open(r->dir, 0, NULL);
    if (d) {
        const char *name;
        while ((name = g_dir_read_name(d))) {
            char *p = g_build_filename(r->dir, name, NULL);
            g_unlink(p);
            g_free(p);
        }
        g_dir_close(d);
        g_rmdir(r->dir);
    }
    prog_unref(r->prog);
    g_free(r->dir); g_free(r->cwd);
    g_free(r->built_hash); g_free(r->built_log);
    g_free(r->pending_text); g_free(r->pending_label);
    drop_waiters(r->pending_waiters);
    g_array_unref(r->pending_waiters);
    g_clear_object(&r->cancel);
}

static Runner *runner_ref(Runner *r) { return g_atomic_rc_box_acquire(r); }
static void runner_unref(Runner *r) { g_atomic_rc_box_release_full(r, runner_clear); }

void runner_free(Runner *r)
{
    if (!r) return;
    g_cancellable_cancel(r->cancel);
    runner_stop(r);
    runner_unref(r);
}

const char *runner_dir(Runner *r) { return r->dir; }

char *runner_info_prefix(Runner *r, const char *path)
{
    char *dir = g_path_get_dirname(path);
    gboolean ours = !strcmp(dir, r->dir);
    g_free(dir);
    return ours ? g_strdup(path) : g_build_filename(r->dir, "export", NULL);
}

void runner_set_cwd(Runner *r, const char *dir)
{
    g_free(r->cwd);
    r->cwd = g_strdup(dir);
}

/* ------------------------------------------------------------------ */
/*  Compile (in a worker thread)                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    Runner   *r;
    char     *text, *label, *hash, *log;
    gboolean  ok;
    Prog     *prog;
    GArray   *waiters;     /* Waiter */
} BuildJob;

static void build_thread(GTask *task, gpointer src, gpointer task_data, GCancellable *c)
{
    (void)src; (void)c;
    BuildJob *j = task_data;
    g_mutex_lock(&cm7_lock);
    cm7_program *p = cm7_compile(j->text, j->label);
    j->ok = cm7_ok(p);
    j->log = g_strdup(cm7_errors(p));
    if (j->ok) {
        j->prog = g_atomic_rc_box_new0(Prog);
        j->prog->p = p;
    } else {
        cm7_free(p);
    }
    g_mutex_unlock(&cm7_lock);
    g_task_return_boolean(task, j->ok);
}

static void start_build(Runner *r, const char *text, const char *label, GArray *waiters);

static void build_finished(GObject *src, GAsyncResult *res, gpointer user)
{
    (void)src; (void)user;
    BuildJob *j = g_task_get_task_data(G_TASK(res));
    Runner *r = j->r;
    r->building = FALSE;
    if (j->ok) {
        prog_unref(r->prog);
        r->prog = j->prog;
        j->prog = NULL;
        g_free(r->built_hash); r->built_hash = g_strdup(j->hash);
        g_free(r->built_log);  r->built_log = g_strdup(j->log ? j->log : "");
    }
    if (!g_cancellable_is_cancelled(r->cancel)) {
        for (guint i = 0; i < j->waiters->len; i++) {
            Waiter *w = &g_array_index(j->waiters, Waiter, i);
            w->done(j->ok, j->log ? j->log : "", w->data);
        }
        g_array_set_size(j->waiters, 0);
        if (r->pending_text) {
            char *t = r->pending_text, *l = r->pending_label;
            GArray *waiters = r->pending_waiters;
            r->pending_text = r->pending_label = NULL;
            r->pending_waiters = g_array_new(FALSE, FALSE, sizeof(Waiter));
            start_build(r, t, l, waiters);
            g_array_unref(waiters);
            g_free(t); g_free(l);
        }
    } else {
        drop_waiters(j->waiters);
    }
}

static void build_job_free(gpointer p)
{
    BuildJob *j = p;
    prog_unref(j->prog);
    runner_unref(j->r);
    g_free(j->text); g_free(j->label); g_free(j->hash); g_free(j->log);
    g_array_unref(j->waiters);
    g_free(j);
}

typedef struct { RunnerBuildDone done; gpointer data; GDestroyNotify free_data; char *log; Runner *r; } Cached;

static gboolean cached_done(gpointer p)
{
    Cached *c = p;
    if (!g_cancellable_is_cancelled(c->r->cancel)) c->done(TRUE, c->log, c->data);
    else if (c->free_data) c->free_data(c->data);
    runner_unref(c->r);
    g_free(c->log);
    g_free(c);
    return G_SOURCE_REMOVE;
}

static void start_build(Runner *r, const char *text, const char *label, GArray *waiters)
{
    char *key = g_strconcat(label, "\n", text, NULL);
    char *hash = g_compute_checksum_for_string(G_CHECKSUM_SHA1, key, -1);
    g_free(key);

    if (!r->building && r->built_hash && !strcmp(hash, r->built_hash) && r->prog) {
        for (guint i = 0; i < waiters->len; i++) {
            Waiter *w = &g_array_index(waiters, Waiter, i);
            Cached *c = g_new0(Cached, 1);
            *c = (Cached){ w->done, w->data, w->free_data, g_strdup(r->built_log), runner_ref(r) };
            g_idle_add(cached_done, c);
        }
        g_free(hash);
        return;
    }
    if (r->building) {                      /* compile only the newest text next */
        g_free(r->pending_text); g_free(r->pending_label);
        r->pending_text = g_strdup(text);
        r->pending_label = g_strdup(label);
        g_array_append_vals(r->pending_waiters, waiters->data, waiters->len);
        g_free(hash);
        return;
    }
    r->building = TRUE;
    BuildJob *j = g_new0(BuildJob, 1);
    j->r = runner_ref(r);
    j->text = g_strdup(text);
    j->label = g_strdup(label);
    j->hash = hash;
    j->waiters = g_array_copy(waiters);
    GTask *task = g_task_new(NULL, NULL, build_finished, NULL);
    g_task_set_task_data(task, j, build_job_free);
    g_task_run_in_thread(task, build_thread);
    g_object_unref(task);
}

void runner_build(Runner *r, const char *text, const char *label,
                  RunnerBuildDone done, gpointer data, GDestroyNotify free_data)
{
    GArray *one = g_array_new(FALSE, FALSE, sizeof(Waiter));
    Waiter w = { done, data, free_data };
    g_array_append_val(one, w);
    start_build(r, text, label, one);
    g_array_unref(one);
}

/* ------------------------------------------------------------------ */
/*  Render one function (interpreter, worker thread)                   */
/* ------------------------------------------------------------------ */

typedef struct {
    Runner  *r;
    Prog    *prog;
    char    *function, *path, *info, *cwd;
    GString *out;            /* printf output and errors, for the Output panel */
    gboolean ok;
    RunnerRenderDone done;
    gpointer data;
    GDestroyNotify free_data;
} RenderJob;

static void on_print(void *ctx, const char *text) { g_string_append((GString *)ctx, text); }

static void on_show(void *ctx, int line, const char *name, const char *text)
{
    (void)ctx;
    cm7_show_text(line, name, text);
}

static void render_thread(GTask *task, gpointer src, gpointer task_data, GCancellable *c)
{
    (void)src; (void)c;
    RenderJob *j = task_data;
    cm7_program *p = j->prog->p;
    g_mutex_lock(&cm7_lock);
    /* songs run in the project folder, so load_sample("samples/x.wav") works */
    char *old_cwd = g_get_current_dir();
    if (j->cwd && chdir(j->cwd) != 0) { /* stay put */ }
    cm7_on_print(p, on_print, j->out);
    cm7_on_show(p, on_show, NULL);
    sound s = { 0 };
    gint64 t0 = g_get_monotonic_time();
    bool ok = cm7_render(p, j->function, &s);
    cm7_write_info(j->info, &s);               /* //show values even when it failed */
    if (!ok) {
        g_string_append_printf(j->out, "%s\n", cm7_last_error(p));
    } else if (!s.frames && !s.node) {
        g_string_append_printf(j->out, "%s() made no sound\n", j->function);
        ok = false;
    } else {
        s = fx_limit(s, -1.0f);
        if (sound_save(&s, j->path) != 0) {
            g_string_append_printf(j->out, "could not write %s\n", j->path);
            ok = false;
        } else {
            g_string_append_printf(j->out, "%s(): %.2f s rendered in %.2f s\n", j->function,
                                   (double)s.frames / audio.rate, (g_get_monotonic_time() - t0) / 1e6);
        }
    }
    sound_free(&s);
    cm7_on_print(p, NULL, NULL);
    cm7_on_show(p, NULL, NULL);
    if (old_cwd && chdir(old_cwd) != 0) { /* nothing to do */ }
    g_free(old_cwd);
    g_mutex_unlock(&cm7_lock);
    j->ok = ok;
    g_task_return_boolean(task, ok);
}

static void render_finished(GObject *src, GAsyncResult *res, gpointer user)
{
    (void)src; (void)user;
    RenderJob *j = g_task_get_task_data(G_TASK(res));
    if (!g_cancellable_is_cancelled(j->r->cancel)) {
        j->done(j->ok, j->out->str, j->path, j->data);
        j->data = NULL;
    }
}

static void render_job_free(gpointer p)
{
    RenderJob *j = p;
    if (j->data && j->free_data) j->free_data(j->data);
    prog_unref(j->prog);
    runner_unref(j->r);
    g_free(j->function); g_free(j->path); g_free(j->info); g_free(j->cwd);
    g_string_free(j->out, TRUE);
    g_free(j);
}

void runner_render(Runner *r, const char *function, const char *path,
                   RunnerRenderDone done, gpointer data, GDestroyNotify free_data)
{
    if (!r->prog) {
        done(FALSE, "nothing compiled yet\n", path, data);
        return;
    }
    RenderJob *j = g_new0(RenderJob, 1);
    j->r = runner_ref(r);
    j->prog = prog_ref(r->prog);
    j->function = g_strdup(function);
    j->path = g_strdup(path);
    j->info = runner_info_prefix(r, path);
    j->cwd = g_strdup(r->cwd);
    j->out = g_string_new(NULL);
    j->done = done;
    j->data = data;
    j->free_data = free_data;
    GTask *task = g_task_new(NULL, NULL, render_finished, NULL);
    g_task_set_task_data(task, j, render_job_free);
    g_task_run_in_thread(task, render_thread);
    g_object_unref(task);
}

/* ------------------------------------------------------------------ */
/*  Playback through the system's player                               */
/* ------------------------------------------------------------------ */

typedef struct { Runner *r; guint gen; RunnerPlayDone done; gpointer data; } PlayJob;

static void play_finished(GObject *src, GAsyncResult *res, gpointer user)
{
    PlayJob *j = user;
    g_subprocess_wait_finish(G_SUBPROCESS(src), res, NULL);
    /* only report the end of the current playback, not one we replaced */
    if (!g_cancellable_is_cancelled(j->r->cancel) && j->gen == j->r->player_gen) {
        g_clear_object(&j->r->player);
        if (j->done) j->done(j->data);
    }
    runner_unref(j->r);
    g_free(j);
}

gboolean runner_play(Runner *r, const char *path, RunnerPlayDone done, gpointer data, char **error)
{
    runner_stop(r);
    static const char *players[] = { "pw-play", "paplay", "aplay" };
    char *prog = NULL;
    for (size_t i = 0; i < G_N_ELEMENTS(players) && !prog; i++)
        prog = g_find_program_in_path(players[i]);
    if (!prog) {
        *error = g_strdup("no audio player found (install pipewire, pulseaudio-utils or alsa-utils)");
        return FALSE;
    }
    GError *err = NULL;
    r->player = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, &err,
                                 prog, path, NULL);
    g_free(prog);
    if (!r->player) {
        *error = g_strdup(err->message);
        g_error_free(err);
        return FALSE;
    }
    PlayJob *j = g_new0(PlayJob, 1);
    *j = (PlayJob){ runner_ref(r), ++r->player_gen, done, data };
    g_subprocess_wait_async(r->player, NULL, play_finished, j);
    return TRUE;
}

void runner_stop(Runner *r)
{
    if (r->player) {
        g_subprocess_force_exit(r->player);
        g_clear_object(&r->player);
    }
}
