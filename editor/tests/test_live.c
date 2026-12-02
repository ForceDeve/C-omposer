/*
 * test_live.c — live play through the editor's runner, end to end: how
 * soon sound starts, that what goes to the speakers is exactly what
 * compiling writes, and that ■ stops it. No sound card needed: it plays
 * into COMPOSER_AUDIO_OUT=null, which keeps a device's pace.
 */
#include "runner.h"
#include "cm7lang.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++;              \
        printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static const char *song_src =
    "float pluck(voice v) { float e = adsr(0.001, 0.2, 0.0, 0.1); return lowpass(saw(v->hz), 800 + 4000 * e, 0.3) * e * 0.3; }\n"
    "int shift = 0;\n"
    "float bent(voice v) { return sine(v->hz * (1 + shift * 0.01)) * adsr(0.01, 0.1, 0.5, 0.1) * 0.2; }\n"
    "void main() { tempo(150bpm); loop_count(2); printf(\"main\\n\");\n"
    "    play(fx_reverb(synth(PATCH_PLUCK, one_chord(make_chord(\"Am7\"), 1b)), 0.5, 1.0, 0.5, 0.3)); }\n"
    "void loop(int pass) { shift = pass; printf(\"pass %d\\n\", pass);\n"
    "    part p = part_new(2b); part_note(&p, 0, 1b, A4); part_note(&p, 1b, 1b, E5);\n"
    "    play(fx_delay(mix(synth(pluck, p), synth(bent, p)), 1b, 0.4, 0.5, 0.3)); }\n";

typedef struct {
    GMainLoop *loop;
    Runner *r;
    gint64 asked, started, ended;
    float *l, *r_;
    guint n, cap;
    GString *out;
    gboolean failed, freed;
    int stop_after_ms;
} Run;

static gboolean stop_now(gpointer data) { Run *x = data; runner_stop(x->r); return G_SOURCE_REMOVE; }

static void on_event(RunnerLiveEvent ev, const char *text, const float *l, const float *r, guint frames, gpointer data)
{
    Run *x = data;
    switch (ev) {
    case RUNNER_LIVE_OUTPUT: g_string_append(x->out, text); break;
    case RUNNER_LIVE_STARTED:
        x->started = g_get_monotonic_time();
        if (x->stop_after_ms) g_timeout_add(x->stop_after_ms, stop_now, x);
        break;
    case RUNNER_LIVE_AUDIO:
        if (x->n + frames > x->cap) {
            x->cap = (x->n + frames) * 2;
            x->l = g_renew(float, x->l, x->cap);
            x->r_ = g_renew(float, x->r_, x->cap);
        }
        memcpy(x->l + x->n, l, frames * sizeof *l);
        memcpy(x->r_ + x->n, r, frames * sizeof *r);
        x->n += frames;
        break;
    case RUNNER_LIVE_FAILED: x->failed = TRUE; break;
    case RUNNER_LIVE_ENDED: x->ended = g_get_monotonic_time(); break;
    }
}

static void on_freed(gpointer data) { Run *x = data; x->freed = TRUE; g_main_loop_quit(x->loop); }

static void on_built(gboolean ok, const char *log, gpointer data)
{
    Run *x = data;
    CHECK(ok, "the song builds: %s", log);
    if (!ok) { g_main_loop_quit(x->loop); return; }
    char *err = NULL;
    char *path = g_build_filename(runner_dir(x->r), "play_main.wav", NULL);
    x->asked = g_get_monotonic_time();
    gboolean live = runner_live(x->r, "main", path, on_event, x, on_freed, &err);
    CHECK(live, "live play starts: %s", err ? err : "");
    g_free(path);
    g_free(err);
    if (!live) g_main_loop_quit(x->loop);
}

static Run *play(const char *src, int stop_after_ms)
{
    Run *x = g_new0(Run, 1);
    x->loop = g_main_loop_new(NULL, FALSE);
    x->r = runner_new();
    x->out = g_string_new(NULL);
    x->stop_after_ms = stop_after_ms;
    runner_build(x->r, src, "live.cm7", on_built, x, NULL);
    g_main_loop_run(x->loop);
    return x;
}

static void done(Run *x)
{
    runner_free(x->r);
    g_main_loop_unref(x->loop);
    g_string_free(x->out, TRUE);
    g_free(x->l); g_free(x->r_);
    g_free(x);
}

static char *read_file(const char *path)
{
    char *text = NULL;
    g_file_get_contents(path, &text, NULL, NULL);
    return text;
}

int main(void)
{
    g_setenv("COMPOSER_AUDIO_OUT", "null", TRUE);

    /* 1. what's heard is what's written */
    cm7_program *p = cm7_compile(song_src, "live.cm7");
    sound ref = { 0 };
    CHECK(cm7_ok(p) && cm7_master(p, "main", &ref), "compiles to a file: %s", cm7_last_error(p));
    cm7_free(p);
    Run *x = play(song_src, 0);
    double start_ms = (x->started - x->asked) / 1000.0;
    printf("  live: first sound after %.1f ms, %u frames, ended %.2f s after asking\n",
           start_ms, x->n, (x->ended - x->asked) / 1e6);
    CHECK(!x->failed && x->ended && x->freed, "live play ends by itself after loop_count(2) passes: %s", x->out->str);
    CHECK(start_ms < 250, "sound starts at once (%.1f ms)", start_ms);
    CHECK(x->n == ref.frames && !memcmp(x->l, ref.l, ref.frames * sizeof(float)) && !memcmp(x->r_, ref.r, ref.frames * sizeof(float)),
          "the speakers get exactly the compiled file's samples (%u vs %u frames)", x->n, ref.frames);
    CHECK(strstr(x->out->str, "main") && strstr(x->out->str, "pass 1"), "printf output comes through: %s", x->out->str);
    done(x);
    sound_free(&ref);

    /* 2. ■ stops it at once, and everything is let go */
    x = play(song_src, 300);
    CHECK(x->freed && x->n < 48000, "■ stops it: %u frames played after stopping at 300 ms", x->n);
    done(x);

    /* 3. a heavy song starts as fast as a light one */
    char *showcase = read_file(COMPOSER_TEMPLATE_DIR "/showcase.cm7");
    CHECK(showcase != NULL, "showcase template");
    if (showcase) {
        x = play(showcase, 1500);
        double ms = (x->started - x->asked) / 1000.0;
        printf("  showcase: first sound after %.1f ms\n", ms);
        CHECK(x->started && ms < 400, "showcase starts within 400 ms (%.1f ms)", ms);
        CHECK(!x->failed, "showcase plays: %s", x->out->str);
        done(x);
        g_free(showcase);
    }

    printf("%d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
