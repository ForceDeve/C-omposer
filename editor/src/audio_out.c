/*
 * audio_out.c — see audio_out.h.
 */
#include "audio_out.h"

#include <dlfcn.h>
#include <gio/gio.h>
#include <stdint.h>
#include <string.h>

/* The few parts of <pulse/simple.h> used here (a stable ABI). */
typedef struct pa_simple pa_simple;
typedef struct { int format; uint32_t rate; uint8_t channels; } pa_sample_spec;
typedef struct { uint32_t maxlength, tlength, prebuf, minreq, fragsize; } pa_buffer_attr;
enum { PA_STREAM_PLAYBACK = 1, PA_SAMPLE_FLOAT32LE = 5 };

static struct {
    pa_simple *(*new_)(const char *, const char *, int, const char *, const char *,
                       const pa_sample_spec *, const void *, const pa_buffer_attr *, int *);
    int      (*write)(pa_simple *, const void *, size_t, int *);
    int      (*drain)(pa_simple *, int *);
    int      (*flush)(pa_simple *, int *);
    void     (*free_)(pa_simple *);
    uint64_t (*latency)(pa_simple *, int *);
    gboolean ok;
} pa;

static gpointer load_pulse(gpointer unused)
{
    (void)unused;
    void *h = dlopen("libpulse-simple.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!h) return NULL;
    pa.new_ = dlsym(h, "pa_simple_new");
    pa.write = dlsym(h, "pa_simple_write");
    pa.drain = dlsym(h, "pa_simple_drain");
    pa.flush = dlsym(h, "pa_simple_flush");
    pa.free_ = dlsym(h, "pa_simple_free");
    pa.latency = dlsym(h, "pa_simple_get_latency");
    pa.ok = pa.new_ && pa.write && pa.drain && pa.flush && pa.free_;
    return NULL;
}

struct AudioOut {
    pa_simple     *pa;           /* the sound server */
    GSubprocess   *proc;         /* or a player reading raw samples */
    GOutputStream *in;
    unsigned       rate;
    gboolean       null;         /* COMPOSER_AUDIO_OUT=null: nowhere, at the pace of a device (tests) */
    gint64         t0, written;
};

AudioOut *audio_out_open(unsigned rate, char **error)
{
    static GOnce once = G_ONCE_INIT;
    g_once(&once, load_pulse, NULL);
    AudioOut *o = g_new0(AudioOut, 1);
    o->rate = rate;
    const char *want = g_getenv("COMPOSER_AUDIO_OUT");
    if (want && !strcmp(want, "null")) { o->null = TRUE; return o; }
    if (pa.ok) {
        pa_sample_spec ss = { PA_SAMPLE_FLOAT32LE, rate, 2 };
        /* about 60 ms in the server: quick to start and to stop, safe from dropouts */
        uint32_t bytes = rate / 1000 * 60 * 2 * (uint32_t)sizeof(float);
        pa_buffer_attr attr = { (uint32_t)-1, bytes, (uint32_t)-1, (uint32_t)-1, (uint32_t)-1 };
        int err = 0;
        o->pa = pa.new_(NULL, "C-omposer", PA_STREAM_PLAYBACK, NULL, "live", &ss, NULL, &attr, &err);
        if (o->pa) return o;
    }
    /* a player that reads raw samples from a pipe */
    char rs[16];
    g_snprintf(rs, sizeof rs, "%u", rate);
    const char *const cmds[][12] = {
        { "pw-cat", "--playback", "--format", "f32", "--rate", rs, "--channels", "2", "-", NULL },
        { "pacat", "--playback", "--raw", "--format=float32le", "--channels=2", NULL, NULL },
        { "aplay", "-q", "-t", "raw", "-f", "FLOAT_LE", "-c", "2", "-r", rs, "-", NULL },
    };
    char pacat_rate[32];
    g_snprintf(pacat_rate, sizeof pacat_rate, "--rate=%u", rate);
    for (size_t i = 0; i < G_N_ELEMENTS(cmds); i++) {
        char *prog = g_find_program_in_path(cmds[i][0]);
        if (!prog) continue;
        const char *argv[14];
        int a = 0;
        for (int k = 0; cmds[i][k]; k++) argv[a++] = cmds[i][k];
        if (i == 1) argv[a++] = pacat_rate;
        argv[a] = NULL;
        g_free(prog);
        o->proc = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_SILENCE
                                    | G_SUBPROCESS_FLAGS_STDERR_SILENCE, NULL);
        if (o->proc) { o->in = g_subprocess_get_stdin_pipe(o->proc); return o; }
    }
    g_free(o);
    *error = g_strdup("no audio output: PulseAudio/PipeWire isn't running and pw-cat, pacat and aplay weren't found");
    return NULL;
}

gboolean audio_out_write(AudioOut *o, const float *x, unsigned frames)
{
    size_t bytes = (size_t)frames * 2 * sizeof(float);
    if (o->null) {                               /* keep about 60 ms queued, like a device */
        gint64 now = g_get_monotonic_time();
        if (!o->t0) o->t0 = now;
        o->written += frames;
        gint64 due = o->t0 + o->written * G_USEC_PER_SEC / o->rate - 60000;
        if (due > now) g_usleep((gulong)(due - now));
        return TRUE;
    }
    if (o->pa) {
        int err = 0;
        return pa.write(o->pa, x, bytes, &err) == 0;
    }
    return g_output_stream_write_all(o->in, x, bytes, NULL, NULL, NULL);
}

gint64 audio_out_latency(AudioOut *o)
{
    if (o->pa && pa.latency) {
        int err = 0;
        uint64_t us = pa.latency(o->pa, &err);
        return err ? 0 : (gint64)us;
    }
    return 0;
}

void audio_out_close(AudioOut *o, gboolean drain)
{
    if (!o) return;
    int err = 0;
    if (o->pa) {
        if (drain) pa.drain(o->pa, &err); else pa.flush(o->pa, &err);
        pa.free_(o->pa);
    }
    if (o->proc) {
        if (drain) {
            g_output_stream_close(o->in, NULL, NULL);
            g_subprocess_wait(o->proc, NULL, NULL);
        } else {
            g_subprocess_force_exit(o->proc);
        }
        g_object_unref(o->proc);
    }
    g_free(o);
}
