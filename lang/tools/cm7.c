/*
 * cm7 — the Cm7 compiler.
 *
 *   cm7 song.cm7                    render main() (then loop()) to song.mp3
 *   cm7 song.cm7 -o song.wav        any format: wav mp3 flac ogg opus m4a
 *   cm7 song.cm7 --call chorus      render one function on its own
 *   cm7 song.cm7 --loop-count 8     how many times loop() plays
 *   cm7 song.cm7 --check            only check the program
 *   cm7 song.cm7 --list             the playable functions
 *   cm7 song.cm7 --hash             a fingerprint of the rendered samples:
 *                                   the same song gives the same hash on
 *                                   any x86-64 machine (writes no file
 *                                   unless -o is given too)
 *   cm7 song.cm7 --threads 4        render on 4 threads instead of 2 (a
 *                                   long export; the sound is the same)
 *
 * Self-contained: Cm7's own front end checks the song and its interpreter
 * runs it. No C compiler is needed. (--gcc uses the old route through gcc.)
 */
#define _POSIX_C_SOURCE 200809L
#include "cm7lang.h"
#include "source.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *s = n >= 0 ? malloc((size_t)n + 1) : NULL;
    if (s && fread(s, 1, (size_t)n, f) != (size_t)n) { free(s); s = NULL; }
    if (s) s[n] = '\0';
    fclose(f);
    return s;
}

static int usage(void)
{
    fprintf(stderr, "usage: cm7 <song.cm7> [-o out.mp3] [--call function] [--loop-count n] [--check] [--list] [--hash] [--threads n]\n");
    return 2;
}

/* FNV-1a, 64 bits, over the sample rate, the frame count and every sample's
 * exact bits (left, right, frame by frame). The samples before encoding:
 * MP3 and Opus encoders don't promise the same bytes everywhere. */
static uint64_t pcm_hash(const sound *s)
{
    uint64_t h = 0xcbf29ce484222325ull;
    uint32_t head[2] = { (uint32_t)audio.rate, s->frames };
    const unsigned char *b = (const unsigned char *)head;
    for (size_t i = 0; i < sizeof head; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    for (uint32_t f = 0; f < s->frames; f++) {
        float lr[2] = { s->l[f], s->r[f] };
        b = (const unsigned char *)lr;
        for (size_t i = 0; i < sizeof lr; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    }
    return h;
}

/* the old route: translate to C, build with gcc, run */
static int via_gcc(const char *text, const char *in, const char *call, const char *out)
{
    char dir[] = "/tmp/cm7_XXXXXX";
    if (!mkdtemp(dir)) { perror("cm7"); return 1; }
    char exe[sizeof dir + 16];
    snprintf(exe, sizeof exe, "%s/song", dir);
    char *log = NULL;
    int rc = src_build(text, in, exe, &log);
    if (log && *log) fputs(log, stderr);
    free(log);
    if (rc == 0) {
        pid_t pid = fork();
        if (pid == 0) { execl(exe, exe, "call", call, out, (char *)NULL); _exit(127); }
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        rc = WIFEXITED(st) ? WEXITSTATUS(st) : 1;
    } else rc = 1;
    char c_file[sizeof exe + 4];
    snprintf(c_file, sizeof c_file, "%s.c", exe);
    unlink(exe); unlink(c_file); rmdir(dir);
    return rc;
}

int main(int argc, char **argv)
{
    const char *in = NULL, *out = NULL, *call = "main";
    int list = 0, check = 0, gcc = 0, loops = 0, hash = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-o") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--call") && i + 1 < argc) call = argv[++i];
        else if (!strcmp(argv[i], "--loop-count") && i + 1 < argc) loops = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--list")) list = 1;
        else if (!strcmp(argv[i], "--check")) check = 1;
        else if (!strcmp(argv[i], "--gcc")) gcc = 1;
        else if (!strcmp(argv[i], "--hash")) hash = 1;
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc) {
            int t = atoi(argv[++i]);
            if (t < 1) return usage();
            audio_set_render_threads(t);
        }
        else if (argv[i][0] == '-') return usage();
        else in = argv[i];
    }
    if (!in) return usage();
    char *text = read_file(in);
    if (!text) { fprintf(stderr, "cm7: cannot read %s: %s\n", in, strerror(errno)); return 1; }

    char default_out[4096];
    if (hash && gcc) { fprintf(stderr, "cm7: --hash needs Cm7's own renderer, not --gcc\n"); free(text); return 2; }
    bool write_file = !hash || out;
    if (!out) {                                 /* song.cm7 -> song.mp3 */
        snprintf(default_out, sizeof default_out, "%s", in);
        char *dot = strrchr(default_out, '.');
        char *slash = strrchr(default_out, '/');
        if (dot && (!slash || dot > slash)) *dot = '\0';
        if (strcmp(call, "main")) {
            strncat(default_out, "_", sizeof default_out - strlen(default_out) - 1);
            strncat(default_out, call, sizeof default_out - strlen(default_out) - 1);
        }
        strncat(default_out, ".mp3", sizeof default_out - strlen(default_out) - 1);
        out = default_out;
    }

    if (gcc) {
        int rc = via_gcc(text, in, call, out);
        free(text);
        if (rc == 0) printf("wrote %s\n", out);
        return rc;
    }

    cm7_program *p = cm7_compile(text, in);
    free(text);
    if (!cm7_ok(p)) {
        fputs(cm7_errors(p), stderr);
        cm7_free(p);
        return 1;
    }
    if (check) { cm7_free(p); return 0; }
    if (list) {
        cm7_function fn[512];
        int n = cm7_functions(p, fn, 512);
        static const char *kinds[] = { "sound", "part", "note", "chord", "voice", "song", "-" };
        for (int i = 0; i < n; i++) printf("%-24s line %-5d %s\n", fn[i].name, fn[i].line, kinds[fn[i].kind]);
        cm7_free(p);
        return 0;
    }
    cm7_set_loop_count(loops);
    sound s;
    /* mastered (-1 dBTP), by the same renderer live play uses */
    if (!cm7_master(p, call, &s)) {
        fprintf(stderr, "%s\n", cm7_last_error(p));
        cm7_free(p);
        return 3;
    }
    if (!s.frames) {
        fprintf(stderr, "cm7: %s() made no sound\n", call);
        sound_free(&s);
        cm7_free(p);
        return 3;
    }
    double secs = (double)s.frames / audio.rate;
    if (hash) printf("%016llx  %s(): %.2f s\n", (unsigned long long)pcm_hash(&s), call, secs);
    int rc = write_file ? sound_save(&s, out) : 0;
    sound_free(&s);
    cm7_free(p);
    if (rc != 0) { fprintf(stderr, "cm7: could not write %s\n", out); return 4; }
    if (write_file) printf("%s(): %.2f s · wrote %s\n", call, secs, out);
    return 0;
}
