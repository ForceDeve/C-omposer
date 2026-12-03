/*
 * test_completion — types into the real editor and checks what the "."
 * popup offers: the right fields for the variable that's in scope at the
 * cursor, arrays that insert [], computed things that aren't fields left out.
 * Needs a display: xvfb-run works.
 */
#include <gtk/gtk.h>
#include <glib/gstdio.h>
#include <string.h>

#include "completion.h"
#include "editor.h"
#include "language.h"
#include "lexer.h"
#include "symbols.h"
#include "theme.h"

static int failures, checks;

static void pump(void)
{
    for (int quiet = 0; quiet < 3;) {
        if (g_main_context_iteration(NULL, FALSE)) quiet = 0;
        else { quiet++; g_usleep(2000); }
    }
}

/* Put `before` in the editor (cursor at its end, `after` behind it), type
 * `typed` one character at a time and return the popup's labels, joined. */
static char *offered(ComposerEditor *ed, const char *before, const char *typed, const char *after)
{
    GtkTextBuffer *buf = composer_editor_buffer(ed);
    char *text = g_strconcat(before, after, NULL);
    composer_editor_set_text(ed, text);
    g_free(text);
    GtkTextIter it;
    gtk_text_buffer_get_iter_at_offset(buf, &it, (int)g_utf8_strlen(before, -1));
    gtk_text_buffer_place_cursor(buf, &it);
    gtk_widget_grab_focus(GTK_WIDGET(composer_editor_view(ed)));
    pump();
    for (const char *t = typed; *t; t++) {
        gtk_text_buffer_insert_interactive_at_cursor(buf, t, 1, TRUE);
        pump();
    }
    struct Completion *c = composer_editor_completion(ed);
    GString *s = g_string_new(NULL);
    for (guint i = 0; i < completion_count(c); i++) {
        if (i) g_string_append_c(s, ' ');
        g_string_append(s, completion_label(c, i));
    }
    return g_string_free(s, FALSE);
}

static gboolean has_word(const char *list, const char *w)
{
    char **v = g_strsplit(list, " ", -1);
    gboolean found = g_strv_contains((const char *const *)v, w);
    g_strfreev(v);
    return found;
}

static void expect(ComposerEditor *ed, int line, const char *before, const char *typed,
                   const char *want, const char *not_want)
{
    char *got = offered(ed, before, typed, "\n}\n");
    checks++;
    gboolean ok = TRUE;
    char **w = g_strsplit(want ? want : "", " ", -1);
    for (char **p = w; *p; p++) if (**p && !has_word(got, *p)) ok = FALSE;
    g_strfreev(w);
    if (!want && *got) ok = FALSE;                     /* expected no popup */
    char **n = g_strsplit(not_want ? not_want : "", " ", -1);
    for (char **p = n; *p; p++) if (**p && has_word(got, *p)) ok = FALSE;
    g_strfreev(n);
    if (!ok) {
        failures++;
        printf("FAIL line %d: typing \"%s\" after ...%s\n  offered: [%s]\n  wanted:  [%s]%s%s\n", line, typed,
               strrchr(before, '\n') ? strrchr(before, '\n') + 1 : before, got, want ? want : "(nothing)",
               not_want ? "  not: " : "", not_want ? not_want : "");
    }
    g_free(got);
}
#define EXPECT(before, typed, want, not_want) expect(ed, __LINE__, before, typed, want, not_want)

int main(void)
{
    gtk_init();
    theme_apply("c-omposer-dark");
    GtkWidget *win = gtk_window_new();
    gtk_window_set_default_size(GTK_WINDOW(win), 900, 600);
    ComposerEditor *ed = composer_editor_new(language_get());
    gtk_window_set_child(GTK_WINDOW(win), composer_editor_widget(ed));
    gtk_window_present(GTK_WINDOW(win));
    pump();

    /* chord fields; root/name are computed, not fields */
    EXPECT("sound f(void) {\n    chord c = make_chord(\"Am7\");\n    c", ".", "notes count edo", "root name");
    /* a parameter */
    EXPECT("sound pad(chord c) {\n    c", ".", "notes count edo", NULL);
    /* the same name declared as something else earlier: the one in scope wins */
    EXPECT("int f(void) {\n    int c = 3;\n    return c;\n}\n"
           "sound g(void) {\n    chord c = make_chord(\"C\");\n    c", ".", "notes count edo", NULL);
    EXPECT("sound g(void) {\n    chord c = make_chord(\"C\");\n}\n"
           "int f(void) {\n    int c = 3;\n    c", ".", NULL, NULL);
    /* a loop variable doesn't leak past its loop */
    EXPECT("sound g(chord c) {\n    for (part c = part_new(1b); 0;) {}\n    c", ".", "notes", "events");
    /* a single note: a number, no fields */
    EXPECT("sound f(chord c) {\n    c.notes[1]", ".", NULL, NULL);
    /* a part's notes, and one of them */
    EXPECT("sound f(void) {\n    part p = part_new(4b);\n    p", ".", "events count length", NULL);
    EXPECT("sound f(void) {\n    part p = part_new(4b);\n    p.events[0]", ".", "pitch velocity start length edo", NULL);
    /* calls, arrays, pointers */
    EXPECT("sound f(void) {\n    make_chord(\"C\")", ".", "notes", NULL);
    EXPECT("sound f(void) {\n    chord prog[4];\n    prog[1]", ".", "notes", NULL);
    EXPECT("sound f(chord c) {\n    chord *cp = &c;\n    cp-", ">", "notes count", NULL);
    /* synth settings, one oscillator, drum kit */
    EXPECT("sound f(void) {\n    synth_patch s = synth_preset(PATCH_PLUCK);\n    s", ".", "osc cutoff amp_env", NULL);
    EXPECT("sound f(void) {\n    synth_patch s = synth_preset(PATCH_PLUCK);\n    s.osc[0]", ".", "wave level unison", NULL);
    EXPECT("sound f(void) {\n    synth_patch s = synth_preset(PATCH_PLUCK);\n    s.amp_env", ".", "attack release", NULL);
    EXPECT("sound f(void) {\n    drum_kit k = drums_preset(KIT_808);\n    k", ".", "kick_tune snare_snap", NULL);
    /* your own struct */
    EXPECT("typedef struct { chord c; int bars; } section;\nsound f(void) {\n    section s;\n    s.c", ".", "notes", NULL);

    /* #include <guitar>: its types, fields and functions; not its helpers */
    EXPECT("#include <guitar>\nsound f(void) {\n    guitar g = acoustic();\n    g", ".", "palm fingers let_ring pickup capo", NULL);
    EXPECT("#include <guitar>\nsound f(void) {\n    ", "strum", "strum strum_pattern", "gt_setup");
    EXPECT("#include <guitar>\nsound f(void) {\n    ", "gt_s", NULL, NULL);
    EXPECT("sound f(void) {\n    ", "strum_p", NULL, NULL);                   /* not included: not there */
    /* #include "file.cm7": next to the song */
    {
        char *dir = g_dir_make_tmp("cm7compXXXXXX", NULL);
        char *lib = g_build_filename(dir, "drums.cm7", NULL), *song = g_build_filename(dir, "song.cm7", NULL);
        g_file_set_contents(lib, "typedef struct { int hits; float swing; } groove;\n"
                                 "/* a rock beat */\nsound backbeat(groove g, int bars) { return sound_silence(1b); }\n", -1, NULL);
        composer_editor_set_path(ed, song);
        EXPECT("#include \"drums.cm7\"\nsound f(void) {\n    groove g;\n    g", ".", "hits swing", NULL);
        EXPECT("#include \"drums.cm7\"\nsound f(void) {\n    ", "backb", "backbeat", NULL);
        composer_editor_set_path(ed, NULL);
        g_remove(lib); g_remove(dir);
        g_free(lib); g_free(song); g_free(dir);
    }

    /* what signature help and the popup's doc show for a library function */
    {
        const char *src = "#include <guitar>\n";
        GArray *toks = lexer_tokenize(language_get(), src, -1);
        SymbolTable *t = symbols_scan_file(language_get(), src, toks, NULL);
        const Symbol *f = symbols_lookup(t, "fingerpick");
        checks++;
        if (!f || !f->params || !strstr(f->params, "string pattern") || !f->doc || !strstr(f->doc, "Fingerpicking")
            || g_strcmp0(f->origin, "<guitar>") || symbols_lookup(t, "gt_setup")) {
            failures++;
            printf("FAIL: fingerpick from <guitar>: params %s, origin %s, doc %s\n", f ? f->params : "-", f ? f->origin : "-", f ? f->doc : "-");
        }
        symbols_free(t);
        g_array_unref(toks);
    }

    /* completing tab writes out a whole tab, six strings in standard tuning */
    {
        char *got = offered(ed, "#include <guitar>\nsound f(void) {\n    guitar g = electric(PICKUP_NECK);\n    ", "tab", "\n}\n");
        struct Completion *c = composer_editor_completion(ed);
        guint pick = G_MAXUINT;
        for (guint i = 0; i < completion_count(c); i++) if (!strcmp(completion_label(c, i), "tab")) pick = i;
        checks++;
        if (pick == G_MAXUINT) { failures++; printf("FAIL: no tab to complete (offered [%s])\n", got); }
        else {
            completion_accept(c, pick);
            pump();
            GtkTextBuffer *buf = composer_editor_buffer(ed);
            gtk_text_buffer_insert_interactive_at_cursor(buf, "&g", 2, TRUE);
            char *text = composer_editor_get_text(ed);
            const char *want = "    tab(&g, 0, 0.25b,\n"
                               "        \"e|----------------|\\n\"\n"
                               "        \"B|----------------|\\n\"\n"
                               "        \"G|----------------|\\n\"\n"
                               "        \"D|----------------|\\n\"\n"
                               "        \"A|----------------|\\n\"\n"
                               "        \"E|----------------|\");\n";
            checks++;
            if (!strstr(text, want)) { failures++; printf("FAIL: completing tab gave:\n%s\n", text); }
            g_free(text);
        }
        g_free(got);
    }

    /* picking an array field puts the cursor between [ ] */
    {
        char *got = offered(ed, "sound f(chord c) {\n    c", ".", "\n}\n");
        struct Completion *c = composer_editor_completion(ed);
        guint pick = G_MAXUINT;
        for (guint i = 0; i < completion_count(c); i++) if (!strcmp(completion_label(c, i), "notes")) pick = i;
        checks++;
        if (pick == G_MAXUINT) { failures++; printf("FAIL: no notes to pick (offered [%s])\n", got); }
        else {
            completion_accept(c, pick);
            pump();
            GtkTextBuffer *buf = composer_editor_buffer(ed);
            gtk_text_buffer_insert_interactive_at_cursor(buf, "1", 1, TRUE);
            char *text = composer_editor_get_text(ed);
            checks++;
            if (!strstr(text, "c.notes[1]")) { failures++; printf("FAIL: picking notes gave:\n%s\n", text); }
            g_free(text);
        }
        g_free(got);
    }

    gtk_window_destroy(GTK_WINDOW(win));
    pump();
    printf("%d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
