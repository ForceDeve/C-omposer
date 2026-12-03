/*
 * prelude.c — the language's built-in functions (see cm7.h).
 */
#include "cm7math.h"
#include "cm7.h"

#include <stdarg.h>

static song the_song;

/* Song functions belong to the song's code: a voice (rendering, maybe on
 * another thread, maybe ahead of the song) can't move the song on. */
extern __thread int audio_in_render;
static bool song_only(const char *what)
{
    if (!audio_in_render) return true;
    static __thread bool warned;
    if (!warned) fprintf(stderr, "%s() only works in the song's functions, not inside a voice (ignored)\n", what);
    warned = true;
    return false;
}

int cm7_loop_count;                 /* loop_count(n): passes of loop() when compiled */
void loop_count(int n) { if (song_only("loop_count") && n > 0) cm7_loop_count = n; }

void tempo(double bpm)
{
    if (song_only("tempo") && bpm > 1 && bpm < 2000) audio.bpm = bpm;
}

/* ---- rand(): the song's own random numbers ------------------------- */
/* Reproducible: every render starts from the same seed. A voice gets its
 * own stream, split off the song's when its synth() is made, so it plays
 * the same however and whenever it is rendered (cm7_rand_split). */
static uint32_t song_rand = 1;
__thread uint32_t *cm7_rand_cur;    /* a voice's stream while it renders; NULL: the song's */

static uint32_t rand_step(uint32_t *s)
{
    uint32_t x = *s ? *s : 0x6D2B79F5u;  /* xorshift32 */
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return *s = x;
}

int32_t cm7_rand(void) { return (int32_t)(rand_step(cm7_rand_cur ? cm7_rand_cur : &song_rand) >> 1); }
void cm7_srand(uint32_t seed) { *(cm7_rand_cur ? cm7_rand_cur : &song_rand) = seed ? seed : 1; }
void cm7_rand_reset(void) { song_rand = 1; }
uint32_t cm7_rand_split(void) { return rand_step(&song_rand) * 2654435761u + 0x9E3779B9u; }

uint32_t cm7_ms(double ms)
{
    return (uint32_t)(ms / 1000.0 * audio_bpm_now() / 60.0 * TICKS_PER_BEAT + 0.5);
}

uint32_t cm7_seconds(double s) { return cm7_ms(s * 1000.0); }

void play(sound s)  { if (song_only("play")) song_play(&the_song, s); else sound_free(&s); }
void layer(sound s) { if (song_only("layer")) song_layer(&the_song, s); else sound_free(&s); }
void rest(uint32_t ticks) { if (song_only("rest")) song_rest(&the_song, ticks); }

sound cm7_take_song(void) { return song_take(&the_song); }   /* a trailing rest() counts */

/* ---- sound makers ------------------------------------------------ */

static synth_patch beep_patch(void)
{
    synth_patch p = { 0 };
    p.osc[0] = (osc_params){ .wave = WAVE_SQUARE, .level = 0.6f, .pulse_width = 0.5f, .unison = 1 };
    p.osc[1] = (osc_params){ .wave = WAVE_SINE, .level = 0.5f, .pulse_width = 0.5f, .unison = 1 };
    p.filter = FILTER_LOWPASS;
    p.cutoff = 3500;
    p.amp_env = (envelope){ 0.002f, 0.15f, 0.7f, 0.05f };
    p.velocity_to_amp = 0.3f;
    p.gain = -14;
    return p;
}

sound beep_part(part p)
{
    synth_patch patch = beep_patch();
    sound s = synth_render(&patch, &p);
    part_free(&p);
    return s;
}

sound beep(note n, uint32_t length) { return beep_part(one_note(n, length)); }
sound beep_chord(chord c, uint32_t length) { return beep_part(one_chord(c, length)); }

synth_patch patch(patch_preset preset) { return synth_preset(preset); }

sound cm7_synth_patch(synth_patch patch, part p)
{
    sound s = synth_render(&patch, &p);
    part_free(&p);
    return s;
}

sound cm7_synth_preset(patch_preset preset, part p) { return cm7_synth_patch(synth_preset(preset), p); }

sound cm7_synth_instrument(instrument ins, part p)
{
    sound s = instrument_render(&ins, &p);
    part_free(&p);
    return s;
}

sound cm7_effect_instrument(sound s, instrument fx) { return effect_render(&fx, s); }

sound cm7_synth_voice(voice_fn fn, part p)               { return cm7_synth_instrument(cm7_instrument_mono(fn), p); }
sound cm7_synth_voice_stereo(voice_fn_stereo fn, part p) { return cm7_synth_instrument(cm7_instrument_stereo(fn), p); }

/* A bass note, a quick run up, a held chord: lows, highs, attack and release. */
part cm7_audition(void)
{
    part p = part_new(BEATS(4));
    part_note(&p, 0, BEATS(1), 48, 110);                 /* C3 */
    part_note(&p, BEATS(1), BEATS(0.25), 55, 90);        /* G3 */
    part_note(&p, BEATS(1.25), BEATS(0.25), 60, 100);    /* C4 */
    part_note(&p, BEATS(1.5), BEATS(0.5), 67, 100);      /* G4 */
    chord c = chord_of(4, 60, 64, 67, 71);               /* Cmaj7 */
    part_chord(&p, BEATS(2), BEATS(1.5), &c, 90);
    return p;
}

sound drum_machine(kit_preset kit, part p)
{
    drum_kit k = drums_preset(kit);
    sound s = drums_render(&k, &p);
    part_free(&p);
    return s;
}

sound load_sample(const char *path)
{
    sound s = sound_load(path);
    if (!s.frames) fprintf(stderr, "load_sample: could not load \"%s\"\n", path);
    return s;
}

part pattern(const char *steps, note n)
{
    part p = part_new(0);
    part_pattern(&p, steps, n, BEATS(0.25), 100);
    return p;
}

part one_note(note n, uint32_t length)
{
    part p = part_new(length);
    part_note(&p, 0, length, n, 100);
    return p;
}

part one_chord(chord c, uint32_t length)
{
    part p = part_new(length);
    part_chord(&p, 0, length, &c, 90);
    return p;
}

chord chord_of(int count, ...)
{
    chord c = { 0 };
    va_list ap;
    va_start(ap, count);
    for (int i = 0; i < count && i < CHORD_MAX; i++)
        chord_add(&c, (note)va_arg(ap, int));
    va_end(ap);
    return c;
}

note  cm7_default_note(void)  { return 60; }
chord cm7_default_chord(void) { return chord_of(3, 60, 64, 67); }

/* ---- //show: what a variable holds, each time the line runs -------- */

typedef struct { int line; uint32_t at; char name[64]; char *text; } show_rec;
static show_rec *shows;
static int n_shows, cap_shows;
#define SHOWS_MAX      20000
#define SHOWS_PER_LINE 256          /* a long loop doesn't need every value */

static void show_add(int line, const char *name, const char *fmt, ...)
{
    if (n_shows >= SHOWS_MAX) return;
    int same = 0;
    for (int i = n_shows - 1; i >= 0 && same < SHOWS_PER_LINE; i--)
        if (shows[i].line == line && !strcmp(shows[i].name, name)) same++;
    if (same >= SHOWS_PER_LINE) return;
    if (n_shows == cap_shows) {
        int cap = cap_shows ? cap_shows * 2 : 64;
        show_rec *v = realloc(shows, (size_t)cap * sizeof *v);
        if (!v) return;
        shows = v; cap_shows = cap;
    }
    char text[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    for (char *c = text; *c; c++) if (*c == '\t' || *c == '\n') *c = ' ';
    show_rec *r = &shows[n_shows++];
    r->line = line;
    r->at = the_song.cursor;               /* where the song is: lets the editor follow playback */
    snprintf(r->name, sizeof r->name, "%s", name);
    r->text = strdup(text);
}

/* note names of up to `max` notes, "C4 E4 G4" */
static void put_notes(char *buf, size_t size, const note *ns, int count, uint8_t edo)
{
    size_t len = 0;
    buf[0] = '\0';
    for (int i = 0; i < count && len + 8 < size; i++) {
        char nm[16];
        len += (size_t)snprintf(buf + len, size - len, "%s%s", i ? " " : "", note_name_edo(ns[i], edo, nm, sizeof nm));
    }
}

void cm7_show_note(int line, const char *name, unsigned char n)
{
    char nm[16];
    show_add(line, name, "%s · %d · %.1f Hz", note_name(n, nm, sizeof nm), n, note_freq(n));
}

void cm7_show_chord(int line, const char *name, chord c)
{
    char nm[32], ns[160];
    if (!c.count) { show_add(line, name, "(empty chord) · %d-EDO", edo_of(c.edo)); return; }
    chord_name(&c, nm, sizeof nm);
    put_notes(ns, sizeof ns, c.notes, c.count < CHORD_MAX ? c.count : CHORD_MAX, c.edo);
    show_add(line, name, "%s · %s · %d-EDO", nm, ns, edo_of(c.edo));
}

void cm7_show_scale(int line, const char *name, scale sc)
{
    char mode_nm[64], ns[200];
    note deg[32];
    int n = scale_size(&sc);
    if (n > 32) n = 32;
    for (int i = 0; i < n; i++) deg[i] = scale_degree(&sc, i);
    put_notes(ns, sizeof ns, deg, n, sc.edo);
    show_add(line, name, "%s · %s · %d-EDO", scale_mode_name(&sc, mode_nm, sizeof mode_nm), ns, edo_of(sc.edo));
}

void cm7_show_part(int line, const char *name, part p)
{
    char buf[400];
    size_t len = (size_t)snprintf(buf, sizeof buf, "%u note%s · %.2f beats", p.count, p.count == 1 ? "" : "s",
                                  p.length / (double)TICKS_PER_BEAT);
    for (uint32_t i = 0; i < p.count && len + 24 < sizeof buf; i++) {
        char nm[16];
        len += (size_t)snprintf(buf + len, sizeof buf - len, "%s%s vel %d", i ? ", " : " · ",
                                note_name_edo(p.events[i].pitch, p.events[i].edo, nm, sizeof nm), p.events[i].velocity);
    }
    show_add(line, name, "%s", buf);
}

void cm7_show_sound(int line, const char *name, sound s)
{
    float peak = sound_peak(&s);
    show_add(line, name, "%.2f s · peak %.1f dBFS%s", (double)s.length / audio.rate,
             peak > 0 ? 20 * cm7_log10(peak) : -120.0, sound_frames(&s) > s.length ? " · rings on" : "");
}

void cm7_show_patch(int line, const char *name, synth_patch p)
{
    show_add(line, name, "cutoff %.0f Hz · res %.2f · drive %.2f · env %.3f/%.3f/%.2f/%.3f · gain %.1f dB",
             p.cutoff, p.resonance, p.drive, p.amp_env.attack, p.amp_env.decay, p.amp_env.sustain,
             p.amp_env.release, p.gain);
}

void cm7_show_stereo(int line, const char *name, stereo s)
{
    show_add(line, name, "L %.4f · R %.4f", (double)s.l, (double)s.r);
}

void cm7_show_instrument(int line, const char *name, instrument ins)
{
    show_add(line, name, "%s voice · knobs %g %g %g %g · gain %.1f dB",
             ins.voice_stereo ? "stereo" : ins.voice ? "mono" : "no", ins.knob[0], ins.knob[1],
             ins.knob[2], ins.knob[3], ins.gain);
}

void cm7_show_int(int line, const char *name, long long v)      { show_add(line, name, "%lld", v); }
void cm7_show_uint(int line, const char *name, unsigned long long v) { show_add(line, name, "%llu", v); }
void cm7_show_double(int line, const char *name, double v)      { show_add(line, name, "%g", v); }
void cm7_show_bool(int line, const char *name, bool v)          { show_add(line, name, "%s", v ? "true" : "false"); }
void cm7_show_str(int line, const char *name, const char *v)    { show_add(line, name, v ? "\"%s\"" : "NULL", v); }
void cm7_show_other(int line, const char *name, ...)            { show_add(line, name, "(can't show this type)"); }

/* Side files for the editor, next to `prefix`: .notes (for //midi) and
 * .show (for //show). Only written when asked (--info), never by cm7. */
static void write_info(const char *prefix, const sound *s)
{
    char path[4096];
    snprintf(path, sizeof path, "%s.notes", prefix);
    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "length %u %u\n", s->length, audio.rate);
        for (uint32_t i = 0; s->marks && i < s->marks->count; i++) {
            const sound_mark *m = &s->marks->v[i];
            if (m->kind == MARK_SAMPLE) fprintf(f, "S %u %u %s\n", m->start, m->length, m->label);
            else fprintf(f, "N %u %u %u %u %u %u\n", m->start, m->length, m->pitch, edo_of(m->edo), m->velocity, m->kind);
        }
        fclose(f);
    }
    snprintf(path, sizeof path, "%s.show", prefix);
    f = fopen(path, "w");
    if (f) {
        for (int i = 0; i < n_shows; i++)
            fprintf(f, "%d\t%u\t%s\t%s\n", shows[i].line, shows[i].at, shows[i].name, shows[i].text);
        fclose(f);
    }
    for (int i = 0; i < n_shows; i++) free(shows[i].text);
    free(shows);
    shows = NULL; n_shows = cap_shows = 0;
}

/* For hosts running Cm7 in-process (the editor): //show values from the
 * interpreter, and the side files for //midi and //show. */
void cm7_show_text(int line, const char *name, const char *text) { show_add(line, name, "%s", text); }
void cm7_write_info(const char *prefix, const sound *s) { write_info(prefix, s); }

/* ---- the runner -------------------------------------------------- */

static int usage(const char *exe)
{
    fprintf(stderr, "usage: %s list | %s call <function> <out.wav|.mp3|...> [--info <prefix>]\n", exe, exe);
    return 2;
}

int cm7_run(int argc, char **argv, const cm7_entry *entries, int n)
{
    if (argc >= 2 && !strcmp(argv[1], "list")) {
        for (int i = 0; i < n; i++) printf("%s\n", entries[i].name);
        return 0;
    }
    if (argc < 4 || strcmp(argv[1], "call")) return usage(argv[0]);
    const char *info = argc >= 6 && !strcmp(argv[4], "--info") ? argv[5] : NULL;
    for (int i = 0; i < n; i++) {
        if (strcmp(entries[i].name, argv[2])) continue;
        audio.bpm = 120;
        the_song = song_new();
        sound s = entries[i].call();
        if (info) write_info(info, &s);           /* //show works for silent functions too */
        if (!s.frames) {
            sound_free(&s);
            fprintf(stderr, "%s() made no sound\n", argv[2]);
            return 3;
        }
        s = fx_limit(s, -1.0f);
        uint32_t frames = s.frames;
        int rc = sound_save(&s, argv[3]);
        sound_free(&s);
        if (rc != 0) { fprintf(stderr, "could not write %s\n", argv[3]); return 4; }
        fprintf(stderr, "%s(): %.2f s rendered\n", argv[2], (double)frames / audio.rate);
        return 0;
    }
    fprintf(stderr, "no playable function named %s()\n", argv[2]);
    return 5;
}
