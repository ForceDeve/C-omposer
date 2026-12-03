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
#include "audio_out.h"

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
    char         *built_text, *built_label;   /* and the text itself (live play compiles its own copy) */
    char         *built_log;
    GCancellable *cancel;        /* cancelled when the editor goes away */

    gboolean      building;
    /* the latest build asked for while one was running, and everyone
     * waiting for it (they all get that newest build's result) */
    char         *pending_text, *pending_label;
    GArray       *pending_waiters;   /* Waiter */

    GSubprocess  *player;
    struct Live  *live;          /* live play, while it runs */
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
    g_free(r->built_text); g_free(r->built_label);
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
        g_free(r->built_text); r->built_text = g_strdup(j->text);
        g_free(r->built_label); r->built_label = g_strdup(j->label);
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
/*  Render one function (worker thread), as compiling writes it        */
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
    gboolean background;     /* gives way to live play */
    volatile int cancel;     /* set: live play started, stop (it runs again later) */
} RenderJob;

/* Background renders and live play (main thread only) */
static int        lives;                     /* live plays not ended yet */
static GPtrArray *bg_running;                /* background RenderJobs in flight */
static GQueue     bg_parked = G_QUEUE_INIT;  /* ... stopped for live play, to run again */
static void render_start(RenderJob *j);

static void on_print(void *ctx, const char *text) { g_string_append((GString *)ctx, text); }

static void on_show(void *ctx, int line, const char *name, const char *text)
{
    (void)ctx;
    cm7_show_text(line, name, text);
}

/* All of a closed stream, as one sound. */
static gboolean stream_to_sound(audio_stream *st, sound *out)
{
    gsize cap = 1 << 20, got = 0;
    float *l = g_try_new(float, cap), *r = g_try_new(float, cap);
    while (l && r) {
        if (got + 65536 > cap) {
            cap *= 2;
            float *nl = g_try_renew(float, l, cap);
            if (nl) l = nl;
            float *nr = nl ? g_try_renew(float, r, cap) : NULL;
            if (!nl || !nr) break;
            r = nr;
        }
        uint32_t k = audio_stream_read(st, l + got, r + got, 65536);
        got += k;
        if (k < 65536) {
            *out = (sound){ 0 };
            out->l = l; out->r = r; out->frames = (uint32_t)got; out->length = (uint32_t)got;
            return !audio_stream_error(st);
        }
    }
    g_free(l); g_free(r);
    return FALSE;
}

/* A render as it is written to a file: the same player and master as live
 * play, so the file is what you hear. The song's code runs under cm7_lock
 * (it shares the tempo and the song being collected with every other
 * song); the rendering after it doesn't, and uses every core. */
static void render_thread(GTask *task, gpointer src, gpointer task_data, GCancellable *c)
{
    (void)src; (void)c;
    RenderJob *j = task_data;
    cm7_program *p = j->prog->p;
    gint64 t0 = g_get_monotonic_time();
    if (j->background) audio_set_cancel(&j->cancel);   /* this thread's renders stop when it is set */
    audio_stream *st = audio_stream_new(TRUE);

    g_mutex_lock(&cm7_lock);
    /* songs run in the project folder, so load_sample("samples/x.wav") works */
    char *old_cwd = g_get_current_dir();
    if (j->cwd && chdir(j->cwd) != 0) { /* stay put */ }
    cm7_on_print(p, on_print, j->out);
    cm7_on_show(p, on_show, NULL);
    cm7_player *pl = st ? cm7_player_new(p, j->function, st) : NULL;
    gboolean ok = pl != NULL;
    if (ok && cm7_player_loops(pl)) {
        int n = cm7_player_passes(pl);
        for (int i = 0; i < (n > 0 ? n : 1) && ok; i++) ok = cm7_player_next(pl);
    }
    if (!ok) g_string_append_printf(j->out, "%s\n", cm7_last_error(p));
    sound none = { 0 };
    cm7_write_info(j->info, pl ? cm7_player_marks(pl) : &none);   /* //show values even when it failed */
    cm7_on_print(p, NULL, NULL);
    cm7_on_show(p, NULL, NULL);
    if (old_cwd && chdir(old_cwd) != 0) { /* nothing to do */ }
    g_free(old_cwd);
    g_mutex_unlock(&cm7_lock);

    sound s = { 0 };
    if (st) audio_stream_close(st);
    if (ok) {
        ok = stream_to_sound(st, &s);
        if (!ok) g_string_append_printf(j->out, "%s\n", audio_stream_error(st) ? audio_stream_error(st) : "out of memory");
    }
    if (ok && !s.frames) {
        g_string_append_printf(j->out, "%s() made no sound\n", j->function);
        ok = FALSE;
    } else if (ok) {
        if (sound_save(&s, j->path) != 0) {
            g_string_append_printf(j->out, "could not write %s\n", j->path);
            ok = FALSE;
        } else {
            g_string_append_printf(j->out, "%s(): %.2f s rendered in %.2f s\n", j->function,
                                   (double)s.frames / audio.rate, (g_get_monotonic_time() - t0) / 1e6);
        }
    }
    sound_free(&s);
    g_mutex_lock(&cm7_lock);
    cm7_player_free(pl);
    g_mutex_unlock(&cm7_lock);
    audio_stream_free(st);
    audio_set_cancel(NULL);                    /* the pool thread does other work next */
    j->ok = ok;
    g_task_return_boolean(task, ok);
}

static void render_job_free(gpointer p);

static void render_finished(GObject *src, GAsyncResult *res, gpointer user)
{
    (void)src;
    RenderJob *j = user;
    (void)res;
    if (j->background) g_ptr_array_remove(bg_running, j);
    if (j->background && j->cancel && !g_cancellable_is_cancelled(j->r->cancel)) {
        /* stopped for live play: again once it ends */
        j->cancel = 0;
        j->ok = FALSE;
        g_string_truncate(j->out, 0);
        if (lives) g_queue_push_tail(&bg_parked, j);
        else render_start(j);
        return;
    }
    if (!g_cancellable_is_cancelled(j->r->cancel)) {
        j->done(j->ok, j->out->str, j->path, j->data);
        j->data = NULL;
    }
    render_job_free(j);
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

static void render_start(RenderJob *j)
{
    if (j->background) {
        if (!bg_running) bg_running = g_ptr_array_new();
        if (lives) { g_queue_push_tail(&bg_parked, j); return; }   /* after live play */
        g_ptr_array_add(bg_running, j);
    }
    GTask *task = g_task_new(NULL, NULL, render_finished, j);
    g_task_set_task_data(task, j, NULL);        /* render_finished frees it (or parks it) */
    g_task_run_in_thread(task, render_thread);
    g_object_unref(task);
}

static void render_new(Runner *r, const char *function, const char *path, gboolean background,
                       RunnerRenderDone done, gpointer data, GDestroyNotify free_data)
{
    if (!r->prog) {
        done(FALSE, "nothing compiled yet\n", path, data);   /* done owns data now */
        (void)free_data;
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
    j->background = background;
    render_start(j);
}

void runner_render(Runner *r, const char *function, const char *path,
                   RunnerRenderDone done, gpointer data, GDestroyNotify free_data)
{
    render_new(r, function, path, FALSE, done, data, free_data);
}

void runner_render_background(Runner *r, const char *function, const char *path,
                              RunnerRenderDone done, gpointer data, GDestroyNotify free_data)
{
    render_new(r, function, path, TRUE, done, data, free_data);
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

/* ------------------------------------------------------------------ */
/*  Live play: the song renders while it plays                         */
/* ------------------------------------------------------------------ */

/*
 * A render thread runs the song (its own copy of the program, so the
 * editor's other renders can't disturb its globals), keeps loop() passes
 * a few seconds ahead, and reads the stream into a ring; a writer thread
 * sends the ring to the speakers. Sound starts as soon as the first piece
 * is rendered, and the samples are the ones cm7_master() would write.
 */
#define LIVE_PIECE  1024                     /* frames per read and per write */
#define LIVE_START  (2 * LIVE_PIECE)         /* frames ready before the first sound */
/* ... unless the start renders slower than 1.25 x real time: then a quarter
 * second first, so a heavy start doesn't stutter while the cores spin up */
#define LIVE_START_HEAVY 0.25
#define LIVE_FAST        1.25
#define LIVE_RING   (6 * 48000)              /* frames rendered ahead, at most */
/* Render threads by how much sound is ready: short of it, every core (a
 * heavy start still starts at once, with a head start); then 3, then the
 * usual 2 once comfortably ahead. A full ring renders nothing at all. */
#define LIVE_BURST_BELOW  1.0                /* seconds ahead: under this, every core */
#define LIVE_THREE_BELOW  3.0                /* ... under this, 3 threads */
static void live_threads(double ahead)
{
    audio_render_burst(ahead < LIVE_BURST_BELOW ? 64 : ahead < LIVE_THREE_BELOW ? 3 : 0);
}
#define LIVE_PASSES_AHEAD 3.0                /* seconds of loop() passes added ahead */

typedef struct Live {
    Runner  *r;
    guint    gen;
    char    *text, *label, *function, *info, *cwd;
    RunnerLiveCb cb;
    GDestroyNotify free_data;
    gpointer data;
    gint     stop;                           /* atomic */
    /* the ring: rendered frames, interleaved */
    GMutex   m;
    GCond    cv;
    float   *ring;
    guint    cap, head, count;               /* frames */
    gboolean rendered_all, failed;
    guint    start_need;                     /* frames ready before the first sound */
    GThread *render, *writer;
    gint     refs;                           /* the two threads */
} Live;

typedef struct {
    Live *L;
    RunnerLiveEvent ev;
    char *text;
    float *l, *r;
    guint frames;
} LiveMsg;

static void live_free(Live *L)
{
    if (!g_atomic_int_dec_and_test(&L->refs)) return;
    if (L->free_data) L->free_data(L->data);
    runner_unref(L->r);
    g_free(L->text); g_free(L->label); g_free(L->function); g_free(L->info); g_free(L->cwd);
    g_free(L->ring);
    g_mutex_clear(&L->m);
    g_cond_clear(&L->cv);
    g_free(L);
}

static gboolean live_deliver(gpointer data)
{
    LiveMsg *m = data;
    Live *L = m->L;
    if (!g_cancellable_is_cancelled(L->r->cancel) && L->gen == L->r->player_gen)
        L->cb(m->ev, m->text, m->l, m->r, m->frames, L->data);
    if (m->ev == RUNNER_LIVE_ENDED) {
        if (L->r->live == L) L->r->live = NULL;
        /* nothing plays any more: the background renders it stopped run again */
        if (lives > 0 && --lives == 0)
            while (!g_queue_is_empty(&bg_parked)) render_start(g_queue_pop_head(&bg_parked));
    }
    g_free(m->text); g_free(m->l); g_free(m->r);
    live_free(L);
    g_free(m);
    return G_SOURCE_REMOVE;
}

static void live_post(Live *L, RunnerLiveEvent ev, const char *text, const float *x, guint frames)
{
    LiveMsg *m = g_new0(LiveMsg, 1);
    m->L = L;
    m->ev = ev;
    m->text = g_strdup(text);
    m->frames = frames;                        /* POSITION: frames heard so far */
    if (x && frames) {                         /* audio for the visualizer */
        m->l = g_new(float, frames);
        m->r = g_new(float, frames);
        for (guint i = 0; i < frames; i++) { m->l[i] = x[2 * i]; m->r[i] = x[2 * i + 1]; }
        m->frames = frames;
    }
    g_atomic_int_inc(&L->refs);
    /* default priority: plain idle would wait behind every redraw while the playhead moves */
    g_idle_add_full(G_PRIORITY_DEFAULT, live_deliver, m, NULL);
}

static void live_print(void *ctx, const char *text) { g_string_append((GString *)ctx, text); }
static void live_show(void *ctx, int line, const char *name, const char *text) { (void)ctx; cm7_show_text(line, name, text); }

/* Song code runs in the project folder (load_sample paths), one at a time. */
static char *enter_song(Live *L)
{
    g_mutex_lock(&cm7_lock);
    char *old = g_get_current_dir();
    if (L->cwd && chdir(L->cwd) != 0) { /* stay put */ }
    return old;
}
static void leave_song(char *old)
{
    if (old && chdir(old) != 0) { /* nothing to do */ }
    g_free(old);
    g_mutex_unlock(&cm7_lock);
}

static gpointer live_render(gpointer data)
{
    Live *L = data;
    audio_render_thread_priority();           /* the audio thread and the editor come first */
    GString *out = g_string_new(NULL);
    char *old = enter_song(L);
    cm7_program *p = cm7_compile(L->text, L->label);
    audio_stream *st = NULL;
    cm7_player *pl = NULL;
    if (cm7_ok(p)) {
        cm7_on_print(p, live_print, out);
        cm7_on_show(p, live_show, NULL);
        st = audio_stream_new(TRUE);
        if (st) audio_stream_cache(st, TRUE);       /* a loop pass that comes again replays */
        pl = st ? cm7_player_new(p, L->function, st) : NULL;
        if (pl) cm7_write_info(L->info, cm7_player_marks(pl));     /* //show and //midi */
        else g_string_append_printf(out, "%s\n", cm7_last_error(p));
    } else {
        g_string_append(out, cm7_errors(p));
    }
    leave_song(old);
    if (out->len) live_post(L, RUNNER_LIVE_OUTPUT, out->str, NULL, 0);
    g_string_truncate(out, 0);

    live_threads(0);                           /* nothing ready yet: everything we have */
    gboolean more_passes = pl && cm7_player_loops(pl);
    if (pl && !more_passes) audio_stream_close(st);
    float *piece = g_new(float, 2 * LIVE_PIECE), *pl_l = g_new(float, LIVE_PIECE), *pl_r = g_new(float, LIVE_PIECE);
    gint64 render_us = 0;                     /* time spent rendering, for how fast the start is */
    guint64 rendered = 0;
    gboolean ok = pl != NULL;
    while (ok && !g_atomic_int_get(&L->stop)) {
        /* loop() passes a few seconds ahead of what has been rendered */
        while (more_passes && !g_atomic_int_get(&L->stop)
               && cm7_player_cursor(pl) - audio_stream_position(st) < (int64_t)(LIVE_PASSES_AHEAD * audio.rate)) {
            int asked = cm7_player_passes(pl);
            int64_t before = cm7_player_cursor(pl);
            old = enter_song(L);
            gboolean added = cm7_player_next(pl);
            if (!added) g_string_append_printf(out, "%s\n", cm7_last_error(p));
            else cm7_write_info(L->info, cm7_player_marks(pl));   /* the song so far, for //midi and //show */
            leave_song(old);
            if (out->len) { live_post(L, RUNNER_LIVE_OUTPUT, out->str, NULL, 0); g_string_truncate(out, 0); }
            if (added) live_post(L, RUNNER_LIVE_INFO, NULL, NULL, 0);
            if (!added) { ok = FALSE; break; }
            /* loop_count() ends it, as in a file; a pass that adds no time would loop forever */
            if ((asked > 0 && cm7_player_pass(pl) >= asked) || cm7_player_cursor(pl) == before) {
                more_passes = FALSE;
                audio_stream_close(st);
            }
        }
        if (!ok) break;
        /* wait for room in the ring */
        g_mutex_lock(&L->m);
        while (L->cap - L->count < LIVE_PIECE && !g_atomic_int_get(&L->stop)) g_cond_wait(&L->cv, &L->m);
        g_mutex_unlock(&L->m);
        if (g_atomic_int_get(&L->stop)) break;
        gint64 r0 = g_get_monotonic_time();
        uint32_t k = audio_stream_read(st, pl_l, pl_r, LIVE_PIECE);
        render_us += g_get_monotonic_time() - r0;
        rendered += k;
        for (uint32_t i = 0; i < k; i++) { piece[2 * i] = pl_l[i]; piece[2 * i + 1] = pl_r[i]; }
        g_mutex_lock(&L->m);
        for (uint32_t i = 0; i < k; i++) {
            guint at = (L->head + L->count + i) % L->cap;
            L->ring[2 * at] = piece[2 * i];
            L->ring[2 * at + 1] = piece[2 * i + 1];
        }
        L->count += k;
        if (!L->start_need && rendered >= LIVE_START) {   /* how fast did the start render? */
            double speed = rendered / (double)audio.rate / (render_us > 0 ? render_us / 1e6 : 1e-9);
            L->start_need = speed >= LIVE_FAST ? LIVE_START : (guint)(LIVE_START_HEAVY * audio.rate);
        }
        double ahead = L->count / (double)audio.rate;
        g_cond_broadcast(&L->cv);
        g_mutex_unlock(&L->m);
        live_threads(ahead);
        if (k < LIVE_PIECE) {
            if (audio_stream_error(st)) { g_string_append_printf(out, "%s\n", audio_stream_error(st)); ok = FALSE; }
            break;                             /* the end */
        }
    }
    audio_render_burst(0);
    if (out->len) live_post(L, RUNNER_LIVE_OUTPUT, out->str, NULL, 0);
    g_mutex_lock(&L->m);
    L->rendered_all = TRUE;
    L->failed = !ok;
    g_cond_broadcast(&L->cv);
    g_mutex_unlock(&L->m);
    g_free(piece); g_free(pl_l); g_free(pl_r);
    old = enter_song(L);
    cm7_player_free(pl);
    audio_stream_free(st);
    cm7_free(p);
    leave_song(old);
    g_string_free(out, TRUE);
    live_free(L);
    return NULL;
}

static gpointer live_write(gpointer data)
{
    Live *L = data;
    char *err = NULL;
    AudioOut *ao = audio_out_open(audio.rate, &err);
    gboolean started = FALSE, failed = FALSE;
    guint64 written = 0, told = 0;
    float *piece = g_new(float, 2 * LIVE_PIECE);
    float *vis = g_new(float, 2 * 8192);
    guint nvis = 0;
    if (!ao) { live_post(L, RUNNER_LIVE_OUTPUT, err, NULL, 0); g_free(err); g_atomic_int_set(&L->stop, 1); }
    while (ao && !g_atomic_int_get(&L->stop)) {
        g_mutex_lock(&L->m);
        /* the first sound waits for two pieces (43 ms): a heavy start then
         * has a piece in hand while the next renders */
        while ((L->count == 0 || (!started && (!L->start_need || L->count < L->start_need))) && !L->rendered_all
               && !g_atomic_int_get(&L->stop))
            g_cond_wait(&L->cv, &L->m);
        guint k = L->count < LIVE_PIECE ? L->count : LIVE_PIECE;
        for (guint i = 0; i < k; i++) {
            guint at = (L->head + i) % L->cap;
            piece[2 * i] = L->ring[2 * at];
            piece[2 * i + 1] = L->ring[2 * at + 1];
        }
        L->head = (L->head + k) % L->cap;
        L->count -= k;
        gboolean done = L->count == 0 && L->rendered_all;
        failed = L->failed;
        g_cond_broadcast(&L->cv);
        g_mutex_unlock(&L->m);
        if (k) {
            if (!started) { started = TRUE; live_post(L, RUNNER_LIVE_STARTED, NULL, NULL, 0); }
            if (!audio_out_write(ao, piece, k)) break;
            written += k;
            memcpy(vis + 2 * nvis, piece, 2 * k * sizeof *piece);
            nvis += k;
            if (nvis + LIVE_PIECE > 8192) { live_post(L, RUNNER_LIVE_AUDIO, NULL, vis, nvis); nvis = 0; }
            /* where the sound actually is (what's written, less what's still queued),
             * a few times a second: the playheads follow that, not a clock of their own */
            if (written - told >= audio.rate / 8) {
                gint64 queued = audio_out_latency(ao) * (gint64)audio.rate / G_USEC_PER_SEC;
                gint64 heard = (gint64)written - queued;
                live_post(L, RUNNER_LIVE_POSITION, NULL, NULL, (guint)CLAMP(heard, 0, (gint64)G_MAXUINT));
                told = written;
            }
        }
        if (done) break;
    }
    if (nvis) live_post(L, RUNNER_LIVE_AUDIO, NULL, vis, nvis);
    audio_out_close(ao, !g_atomic_int_get(&L->stop));   /* the end rings out; ■ stops at once */
    g_atomic_int_set(&L->stop, 1);
    g_mutex_lock(&L->m);
    g_cond_broadcast(&L->cv);
    g_mutex_unlock(&L->m);
    live_post(L, failed ? RUNNER_LIVE_FAILED : RUNNER_LIVE_ENDED, NULL, NULL, 0);
    if (failed) live_post(L, RUNNER_LIVE_ENDED, NULL, NULL, 0);
    g_free(piece);
    g_free(vis);
    live_free(L);
    return NULL;
}

gboolean runner_live(Runner *r, const char *function, const char *info_path, RunnerLiveCb cb, gpointer data,
                     GDestroyNotify free_data, char **error)
{
    runner_stop(r);
    if (!r->built_text) { *error = g_strdup("nothing has been built yet"); return FALSE; }
    Live *L = g_new0(Live, 1);
    L->r = runner_ref(r);
    L->gen = ++r->player_gen;
    L->text = g_strdup(r->built_text);
    L->label = g_strdup(r->built_label ? r->built_label : "song.cm7");
    L->function = g_strdup(function);
    L->info = runner_info_prefix(r, info_path);
    L->cwd = g_strdup(r->cwd);
    L->cb = cb;
    L->data = data;
    L->free_data = free_data;
    L->cap = LIVE_RING;
    L->ring = g_new(float, 2 * (gsize)L->cap);
    g_mutex_init(&L->m);
    g_cond_init(&L->cv);
    L->refs = 2;
    r->live = L;
    /* play comes first: background renders stop now (they hold the song lock
     * and the render threads), and run again when it ends */
    lives++;
    for (guint i = 0; bg_running && i < bg_running->len; i++)
        ((RenderJob *)g_ptr_array_index(bg_running, i))->cancel = 1;
    L->render = g_thread_new("live-render", live_render, L);
    L->writer = g_thread_new("live-audio", live_write, L);
    g_thread_unref(L->render);
    g_thread_unref(L->writer);
    return TRUE;
}

gboolean runner_live_playing(Runner *r) { return r->live != NULL; }

void runner_stop(Runner *r)
{
    if (r->player) {
        g_subprocess_force_exit(r->player);
        g_clear_object(&r->player);
    }
    if (r->live) {                           /* the threads see it and finish on their own */
        Live *L = r->live;
        r->live = NULL;
        g_atomic_int_set(&L->stop, 1);
        g_mutex_lock(&L->m);
        g_cond_broadcast(&L->cv);
        g_mutex_unlock(&L->m);
        r->player_gen++;                     /* its last events are not ours any more */
    }
}
