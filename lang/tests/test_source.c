/*
 * test_source.c — the translator (language extras -> C) and the function
 * scanner that the editor's ▶ buttons and //viz panels rely on.
 */
#include "source.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;

static void expect_translation(const char *in, const char *want, int line)
{
    char *got = src_translate(in);
    checks++;
    if (strcmp(got, want)) {
        failures++;
        printf("FAIL line %d:\n  in:   %s\n  got:  %s\n  want: %s\n", line, in, got, want);
    }
    free(got);
}
#define T(in, want) expect_translation(in, want, __LINE__)
#define CHECK(c, ...) do { checks++; if (!(c)) { failures++; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(void)
{
    /* note literals */
    T("beep(C4, x);", "beep(60, x);");
    T("F#3 Bb2 A4 C-1 Ebb4", "54 46 69 0 62");
    T("C4x CC4 c4 H4", "C4x CC4 c4 H4");                 /* not notes */
    T("s.E4 p->A4", "s.E4 p->A4");                       /* members stay */
    /* units */
    T("beep(C4, 1b); rest(0.5b);", "beep(60, BEATS(1)); rest(BEATS(0.5));");
    T("tempo(124bpm); x = 2bars + 1bar;", "tempo(124); x = BARS(2) + BARS(1);");
    T("250ms 2s", "MS(250) SECONDS(2)");
    T("1.5f 10u 0x1F 1e3 2E-1", "1.5f 10u 0x1F 1e3 2E-1");  /* plain C numbers */
    /* left alone */
    T("printf(\"C4 1b\"); // C4 2b\n/* A4 */ 'b'", "printf(\"C4 1b\"); // C4 2b\n/* A4 */ 'b'");
    T("#include <C4.h>\nC4", "#include <C4.h>\n60");
    T("#define ROOT C4\n", "#define ROOT 60\n");
    /* line structure is kept */
    char *multi = src_translate("a\nC4\n\n1b\n");
    int nl = 0;
    for (char *p = multi; *p; p++) nl += *p == '\n';
    CHECK(nl == 4, "translation changed the line count (%d)", nl);
    free(multi);

    /* scanning functions */
    const char *src =
        "#include <cm7.h>\n"                        /* 0 */
        "typedef struct { int a; } thing;\n"             /* 1 */
        "static sound beat(void) {\n"                    /* 2 */
        "    if (1) { }\n"                               /* 3 */
        "    return x;\n"                                /* 4 */
        "} //viz\n"                                      /* 5 */
        "sound lead(note n) { return y; }\n"             /* 6 */
        "sound pad(chord c, note n)\n{\n}\n"             /* 7-9 */
        "sound fx(sound s, float f) { return s; } // viz\n"  /* 10 */
        "chord am(void) { return c; }\n"                 /* 11 */
        "part tune() { \"}\"; }   //vizzz\n"             /* 12 */
        "int main(void) {\n  return 0;\n}\n";             /* 13-15 */
    src_function f[16];
    int n = src_scan_functions(src, f, 16);
    CHECK(n == 7, "found %d functions, expected 7", n);
    if (n == 7) {
        CHECK(!strcmp(f[0].name, "beat") && f[0].ret == RET_SOUND && f[0].playable && f[0].viz
              && f[0].header_line == 2 && f[0].end_line == 5, "beat");
        CHECK(!strcmp(f[1].name, "lead") && f[1].n_params == 1 && f[1].params[0] == PARAM_NOTE
              && f[1].playable && !f[1].viz, "lead");
        CHECK(!strcmp(f[2].name, "pad") && f[2].n_params == 2 && f[2].playable && f[2].end_line == 9, "pad");
        CHECK(!strcmp(f[3].name, "fx") && !f[3].playable && f[3].viz, "fx: not playable, '// viz' counts");
        CHECK(!strcmp(f[4].name, "am") && f[4].ret == RET_CHORD && f[4].playable, "am");
        CHECK(!strcmp(f[5].name, "tune") && f[5].ret == RET_PART && f[5].n_params == 0 && !f[5].viz,
              "tune: '}' in a string, and //vizzz isn't //viz");
        CHECK(!strcmp(f[6].name, "main") && f[6].ret == RET_OTHER && f[6].playable, "main");
    }
    {   /* a function giving back a number makes no sound: no play button */
        src_function g[4];
        int m = src_scan_functions("float gain(void) { return 0.5; }\nint tempo() { return 120; }\n", g, 4);
        CHECK(m == 2 && !g[0].playable && !g[1].playable, "number-returning helpers aren't playable");
    }

    /* //midi next to //viz, in any order */
    {
        src_function g[4];
        int m = src_scan_functions("sound a(void) {\n} //viz //midi\nsound b(void) {\n} // midi\n"
                                   "sound c(void) {\n    chord x = make_chord(\"C\"); //show\n}\n", g, 4);
        CHECK(m == 3 && g[0].viz && g[0].midi && !g[1].viz && g[1].midi && !g[0].has_show && g[2].has_show,
              "//midi markers and has_show");
    }

    /* synth voices: float/stereo f(voice v) play on a phrase; other voice uses don't */
    {
        src_function g[5];
        int m = src_scan_functions("float organ(voice v) {\n}\nstereo wide(voice v) {\n}\n"
                                   "double bad(voice v) {\n}\nfloat two(voice v, note n) {\n}\n"
                                   "float *ptr(voice v) {\n}\n", g, 5);
        CHECK(m == 5 && g[0].ret == RET_VOICE && g[0].playable && g[1].ret == RET_VOICE && g[1].playable
              && !g[2].playable && !g[3].playable && !g[4].playable, "voice functions");
        char *h = src_harness("float organ(voice v) {\n    return saw(v->hz);\n}\n", "t.cm7");
        CHECK(h && strstr(h, "return synth(organ, cm7_audition());"), "voice runner wrapper");
        free(h);
    }

    /* //show: what it shows */
    struct { const char *line; const char *names; bool placeable; } shows[] = {
        { "chord c = make_chord(\"Am7\"); //show",   "c",     true  },
        { "    c = chord_to_edo(c, 31);   // show",   "c",     true  },
        { "c.notes[1]--; //show",                     "c",     true  },
        { "n += 7; //show",                           "n",     true  },
        { "note n; //show",                           "n",     true  },
        { "mode_next(&s); //show",                    "s",     true  },
        { "for (int i = 0; i < 4; i++) { //show",     "i",     true  },
        { "return mix(a, b); //show a, b",            "a b",   true  },  /* goes before the return */
        { "return x; //show",                         "x",     true  },
        { "p->root = C4; //show",                     "p",     true  },
        { "if (a == b) { //show",                     "",      true  },
        { "x = y //show",                             "x",     false },
        { "play(beep(C4, 1b)); //show c.count, n",    "c.count n", true },
        { "x = 1; // shows nothing: not the word",    NULL,    false },
        { "printf(\"//show\"); x = 2;",               NULL,    false },
    };
    for (size_t i = 0; i < sizeof shows / sizeof *shows; i++) {
        src_show sh[2];
        int m = src_scan_shows(shows[i].line, sh, 2);
        if (!shows[i].names) { CHECK(m == 0, "\"%s\" isn't a //show line", shows[i].line); continue; }
        char got[256] = "";
        for (int k = 0; m == 1 && k < sh[0].n_names; k++) {
            if (k) strcat(got, " ");
            strcat(got, sh[0].names[k]);
        }
        CHECK(m == 1 && !strcmp(got, shows[i].names) && sh[0].placeable == shows[i].placeable,
              "\"%s\": shows \"%s\" (placeable %d), expected \"%s\"", shows[i].line, got,
              m == 1 && sh[0].placeable, shows[i].names);
    }

    /* //show: the recording call goes on the same line */
    T("chord c = make_chord(\"Am7\"); //show\n",
      "chord c = make_chord(\"Am7\"); cm7_show_(1, \"c\", (c));  //show\n");
    T("\nfor (int i = 0; i < 4; i++) { //show i\n",
      "\nfor (int i = 0; i < 4; i++) { cm7_show_(2, \"i\", (i));  //show i\n");
    T("return x; //show\n", " cm7_show_(1, \"x\", (x)); return x; //show\n");
    T("x = y //show\n", "x = y //show\n");                 /* nowhere to put it: left alone */
    T("note n = C4; //show\n", "note n = 60; cm7_show_(1, \"n\", (n));  //show\n");

    printf("%d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
