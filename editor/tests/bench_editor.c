/*
 * bench_editor — times the editor's hot paths on the real widget.
 *
 *   xvfb-run -a ./build/editor/bench_editor [file.cm7] [copies]
 *
 * The file (default: the test_functions template) is repeated `copies`
 * times (default 1 and 25) with its functions renamed, so you see both a
 * normal song and a big one. Each step is timed until GTK has nothing left
 * to do (re-highlighting, layout, redraw).
 */
#include <gtk/gtk.h>
#include <string.h>
#include <sys/resource.h>

#include "editor.h"
#include "language.h"
#include "theme.h"

extern const char TEMPLATE_test_functions[];

static int busy_pumps;

/* Run until idle, including the frame clock's layout/draw. Gives up after
 * 3 s, which means something keeps the main loop busy for ever. */
static void pump(void)
{
    gint64 start = g_get_monotonic_time();
    for (int quiet = 0; quiet < 3;) {
        if (g_main_context_iteration(NULL, FALSE)) quiet = 0;
        else { quiet++; g_usleep(2000); }
        if (g_get_monotonic_time() - start > 3000000) { busy_pumps++; return; }
    }
}

static double now_ms(void) { return g_get_monotonic_time() / 1000.0; }
static double cpu_ms(void)
{
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
    return (u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1e3 + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e3;
}

static char *make_text(const char *base, int copies)
{
    GString *s = g_string_new(NULL);
    for (int i = 0; i < copies; i++) {
        char suffix[16];
        g_snprintf(suffix, sizeof suffix, "_%d(", i);
        char **parts = g_strsplit(base, "(", -1);   /* crude rename: name( -> name_i( */
        for (int k = 0; parts[k]; k++) {
            g_string_append(s, parts[k]);
            if (parts[k + 1]) {
                /* only rename definitions: a '(' right after an identifier at line start type */
                const char *nl = strrchr(parts[k], '\n');
                const char *line = nl ? nl + 1 : parts[k];
                gboolean def = (g_str_has_prefix(line, "sound ") || g_str_has_prefix(line, "part ") ||
                                g_str_has_prefix(line, "chord ") || g_str_has_prefix(line, "int main"))
                               && !strchr(line, '=');
                g_string_append(s, def && i ? suffix : "(");
            }
        }
        g_strfreev(parts);
    }
    return g_string_free(s, FALSE);
}

typedef struct { double total, max, cpu; int n; } Stat;
static double cpu0;
static void stat_add(Stat *s, double v) { s->total += v; s->n++; if (v > s->max) s->max = v; s->cpu += cpu_ms() - cpu0; }
static void stat_print(const char *what, Stat *s)
{
    printf("  %-22s wall avg %7.2f ms  max %7.2f ms   cpu avg %7.2f ms  (%d runs)\n", what, s->total / s->n, s->max, s->cpu / s->n, s->n);
}

static void run(GtkWidget *win, ComposerEditor *ed, const char *text, const char *other)
{
    GtkTextBuffer *buf = composer_editor_buffer(ed);
    double t0 = now_ms(); cpu0 = cpu_ms();
    composer_editor_set_text(ed, text);
    pump();
    int lines = gtk_text_buffer_get_line_count(buf);
    printf("%d lines, %zu bytes\n", lines, strlen(text));
    printf("  %-22s wall     %7.2f ms                 cpu     %7.2f ms\n", "open (set text)", now_ms() - t0, cpu_ms() - cpu0);

    Stat type = { 0 }, move = { 0 }, enter = { 0 }, sw = { 0 };
    GtkTextIter it;
    for (int i = 0; i < 40; i++) {                       /* type in the middle of the file */
        gtk_text_buffer_get_iter_at_line(buf, &it, lines / 2);
        gtk_text_iter_forward_to_line_end(&it);
        gtk_text_buffer_place_cursor(buf, &it);
        pump();
        t0 = now_ms(); cpu0 = cpu_ms();
        gtk_text_buffer_insert_interactive_at_cursor(buf, "x", 1, TRUE);
        pump();
        stat_add(&type, now_ms() - t0);
    }
    for (int i = 0; i < 10; i++) {
        t0 = now_ms(); cpu0 = cpu_ms();
        gtk_text_buffer_insert_interactive_at_cursor(buf, "\n", 1, TRUE);
        pump();
        stat_add(&enter, now_ms() - t0);
    }
    for (int i = 0; i < 40; i++) {                       /* cursor moves */
        gtk_text_buffer_get_iter_at_line(buf, &it, (i * 37) % lines);
        t0 = now_ms(); cpu0 = cpu_ms();
        gtk_text_buffer_place_cursor(buf, &it);
        pump();
        stat_add(&move, now_ms() - t0);
    }
    for (int i = 0; i < 6; i++) {                        /* "switching files" by replacing the text */
        t0 = now_ms(); cpu0 = cpu_ms();
        composer_editor_set_text(ed, i % 2 ? text : other);
        pump();
        stat_add(&sw, now_ms() - t0);
    }
    stat_print("type a character", &type);
    stat_print("press Enter", &enter);
    stat_print("move the cursor", &move);
    stat_print("replace whole text", &sw);
    (void)win;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IONBF, 0);   /* results show up even if GTK hangs later */
    gtk_init();
    theme_apply("c-omposer-dark");
    char *base = NULL;
    if (argc > 1 && !g_file_get_contents(argv[1], &base, NULL, NULL)) {
        g_printerr("cannot read %s\n", argv[1]);
        return 1;
    }
    if (!base) base = g_strdup(TEMPLATE_test_functions);
    int big = argc > 2 ? atoi(argv[2]) : 25;

    GtkWidget *win = gtk_window_new();
    gtk_window_set_default_size(GTK_WINDOW(win), 1000, 720);
    ComposerEditor *ed = composer_editor_new(language_get());
    gtk_window_set_child(GTK_WINDOW(win), composer_editor_widget(ed));
    gtk_window_present(GTK_WINDOW(win));
    composer_editor_set_viz_mode(ed, TRUE);
    pump();
    if (busy_pumps) printf("!! the main loop never goes idle (something redraws or re-runs for ever)\n");

    char *small = make_text(base, 1), *large = make_text(base, big);
    run(win, ed, small, large);
    run(win, ed, large, small);

    if (busy_pumps) printf("!! %d steps hit the 3 s cap: the main loop never went idle\n", busy_pumps);
    gtk_window_destroy(GTK_WINDOW(win));
    pump();
    g_free(small); g_free(large); g_free(base);
    return 0;
}
