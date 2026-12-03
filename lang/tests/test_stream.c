/*
 * test_stream.c — the promise live play makes: what you hear is what gets
 * written. The same song, read from a stream in any size of piece, or with
 * its loop() passes added while it plays, gives exactly the same samples
 * as compiling it to a file.
 */
#include "cm7lang.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++;              \
        printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* A song with what makes streaming hard: tails ringing across passes, a
 * voice reading a global that every pass changes, a voice drawing random
 * numbers, effects with state, and loop() passes after main(). */
static const char *song_src =
    "float pluck(voice v) { float e = adsr(0.001, 0.2, 0.0, 0.1); return lowpass(saw(v->hz), 800 + 4000 * e, 0.3) * e * 0.3; }\n"
    "stereo pad(voice v) { return stereo_scale(unison(WAVE_SAW, v->hz, 3, 20, 1), adsr(0.05, 0.2, 0.7, 0.3) * 0.1); }\n"
    "int shift = 0;\n"
    "float bent(voice v) { return sine(v->hz * (1 + shift * 0.01)) * adsr(0.01, 0.1, 0.5, 0.1) * 0.2; }\n"
    "float noisy(voice v) { return (rand() % 1000) / 1000.0 * adsr(0.001, 0.05, 0.0, 0.05) * 0.05; }\n"
    "void main() {\n"
    "    tempo(140bpm);\n"
    "    loop_count(3);\n"
    "    play(fx_reverb(synth(PATCH_PLUCK, one_chord(make_chord(\"Am7\"), 1b)), 0.5, 1.0, 0.5, 0.3));\n"
    "}\n"
    "void loop(int pass) {\n"
    "    shift = pass;\n"
    "    part p = part_new(2b);\n"
    "    part_note(&p, 0, 1b, A4); part_note(&p, 1b, 1b, C5); part_note(&p, 1b, 1b, E5);\n"
    "    sound s = mix(synth(pluck, p), synth(pad, one_chord(make_chord(\"Cmaj7\"), 2b)));\n"
    "    s = mix(s, synth(bent, p));\n"
    "    if (pass == 1) s = mix(s, synth(noisy, pattern(\"x.x.x.x.\", C4)));\n"
    "    play(fx_delay(s, 1b, 0.4, 0.5, 0.3));\n"
    "}\n";

typedef struct { float *l, *r; uint32_t n, cap; } buf;

static void put(buf *b, const float *l, const float *r, uint32_t n)
{
    if (b->n + n > b->cap) {
        b->cap = (b->n + n) * 2;
        b->l = realloc(b->l, b->cap * sizeof *b->l);
        b->r = realloc(b->r, b->cap * sizeof *b->r);
    }
    memcpy(b->l + b->n, l, n * sizeof *l);
    memcpy(b->r + b->n, r, n * sizeof *r);
    b->n += n;
}

/* Read the whole stream, `piece` frames at a time. */
static void drain(audio_stream *st, buf *b, uint32_t piece)
{
    float *l = malloc(piece * sizeof *l), *r = malloc(piece * sizeof *r);
    for (;;) {
        uint32_t k = audio_stream_read(st, l, r, piece);
        put(b, l, r, k);
        if (k < piece) break;
    }
    free(l);
    free(r);
}

static bool same(const buf *b, const sound *s)
{
    return b->n == s->frames && !memcmp(b->l, s->l, b->n * sizeof *b->l) && !memcmp(b->r, s->r, b->n * sizeof *b->r);
}

int main(void)
{
    cm7_program *p = cm7_compile(song_src, "stream.cm7");
    CHECK(cm7_ok(p), "song compiles: %s", cm7_errors(p));
    if (!cm7_ok(p)) { printf("%d/%d checks passed\n", checks - failures, checks); return 1; }

    sound ref;
    bool ok = cm7_master(p, "main", &ref);
    CHECK(ok && ref.frames > 48000, "the song compiles to audio: %s", ok ? "" : cm7_last_error(p));
    if (!ok) return 1;

    /* compiling again: the same samples (threads, caches and timing don't matter) */
    sound again;
    CHECK(cm7_master(p, "main", &again) && again.frames == ref.frames
          && !memcmp(again.l, ref.l, ref.frames * sizeof(float)) && !memcmp(again.r, ref.r, ref.frames * sizeof(float)),
          "compiling twice gives the same samples");
    sound_free(&again);

    /* the stream, read in pieces of any size */
    const uint32_t pieces[] = { 1, 37, 512, 4096, 100000 };
    for (size_t i = 0; i < sizeof pieces / sizeof *pieces; i++) {
        audio_stream *st = audio_stream_new(true);
        cm7_player *pl = cm7_player_new(p, "main", st);
        for (int k = 0; k < 3; k++) cm7_player_next(pl);
        audio_stream_close(st);
        buf b = { 0 };
        drain(st, &b, pieces[i]);
        CHECK(same(&b, &ref), "read %u frames at a time: %u frames, same as compiled", pieces[i], b.n);
        free(b.l); free(b.r);
        cm7_player_free(pl);
        audio_stream_free(st);
    }

    /* as live play does it: each pass of loop() added while the song plays */
    {
        audio_stream *st = audio_stream_new(true);
        cm7_player *pl = cm7_player_new(p, "main", st);
        buf b = { 0 };
        float l[3000], r[3000];
        for (int k = 0; k < 3; k++) {
            /* play some of what's there (not past it: the stream waits there) */
            int64_t room = cm7_player_cursor(pl) - audio_stream_position(st) - 2000;
            while (room > 3000) { uint32_t g = audio_stream_read(st, l, r, 3000); put(&b, l, r, g); room -= g; }
            cm7_player_next(pl);
        }
        audio_stream_close(st);
        drain(st, &b, 777);
        CHECK(same(&b, &ref), "passes added while playing: same as compiled (%u frames)", b.n);
        free(b.l); free(b.r);
        cm7_player_free(pl);
        audio_stream_free(st);
    }

    /* live play's bursts: the thread count changing while it renders
     * (every core, 3, back to usual) gives the same samples */
    {
        audio_stream *st = audio_stream_new(true);
        audio_render_burst(64);
        cm7_player *pl = cm7_player_new(p, "main", st);
        for (int k = 0; k < 3; k++) cm7_player_next(pl);
        audio_stream_close(st);
        buf b = { 0 };
        float l[1024], r[1024];
        for (int k = 0;; k++) {
            audio_render_burst(k % 3 == 0 ? 64 : k % 3 == 1 ? 3 : 0);
            uint32_t g = audio_stream_read(st, l, r, 1024);
            put(&b, l, r, g);
            if (g < 1024) break;
        }
        audio_render_burst(0);
        CHECK(same(&b, &ref), "threads changing while it plays: same as compiled (%u frames)", b.n);
        free(b.l); free(b.r);
        cm7_player_free(pl);
        audio_stream_free(st);
    }

    /* a render whose caller gave up stops, and says why */
    {
        volatile int stop = 1;
        audio_set_cancel(&stop);
        sound s;
        bool done = cm7_master(p, "main", &s);
        audio_set_cancel(NULL);
        CHECK(!done && strstr(cm7_last_error(p), "cancelled"), "a cancelled render stops: %s",
              done ? "it finished" : cm7_last_error(p));
        if (done) sound_free(&s);
        CHECK(cm7_master(p, "main", &s) && s.frames == ref.frames, "and the next one renders as usual");
        sound_free(&s);
    }

    sound_free(&ref);
    cm7_free(p);
    printf("%d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
