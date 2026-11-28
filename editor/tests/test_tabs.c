/*
 * test_tabs — drives the real window code (main.c, included below) through
 * opening, reusing, switching and closing tabs, including the "save
 * changes?" prompts. Needs a display: xvfb-run works.
 */
#define main composer_main
#include "../src/main.c"
#include <glib/gstdio.h>
#undef main

static int failures;
#define CHECK(cond) do { if (!(cond)) { g_printerr("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static void pump(void)
{
    for (int quiet = 0; quiet < 3;) {
        if (g_main_context_iteration(NULL, FALSE)) quiet = 0;
        else { quiet++; g_usleep(2000); }
    }
}

static int n_tabs(Window *w) { return gtk_notebook_get_n_pages(GTK_NOTEBOOK(w->notebook)); }

/* The open "Save changes?" dialog, if any. */
static GtkDialog *prompt(void)
{
    GListModel *tops = gtk_window_get_toplevels();
    GtkDialog *found = NULL;
    for (guint i = 0; i < g_list_model_get_n_items(tops) && !found; i++) {
        GtkWidget *t = g_list_model_get_item(tops, i);
        if (GTK_IS_DIALOG(t) && gtk_widget_get_visible(t)) found = GTK_DIALOG(t);
        g_object_unref(t);
    }
    return found;
}

static GFile *write_file(const char *dir, const char *name, const char *text)
{
    char *path = g_build_filename(dir, name, NULL);
    g_file_set_contents(path, text, -1, NULL);
    GFile *f = g_file_new_for_path(path);
    g_free(path);
    return f;
}

static gboolean window_alive;
static void on_gone(gpointer data, GObject *where) { (void)data; (void)where; window_alive = FALSE; }

static void run_tests(GtkApplication *app)
{
    char *dir = g_dir_make_tmp("test_tabs_XXXXXX", NULL);
    GFile *a = write_file(dir, "a.cm7", "sound a(void) { return beep(C4, 1b); }\n");
    GFile *b = write_file(dir, "b.cm7", "sound b(void) { return beep(E4, 1b); }\n");

    Window *w = window_new(app);
    set_mode(w, MODE_COMPILER);                 /* no background builds in this test */
    doc_new(w, NULL, templates[0].text);
    pump();
    CHECK(n_tabs(w) == 1);
    CHECK(doc_pristine(current_doc(w)));

    /* an untouched template tab is reused for the first file */
    open_file(w, a);
    pump();
    CHECK(n_tabs(w) == 1);
    CHECK(current_doc(w)->file && g_file_equal(current_doc(w)->file, a));

    /* another file: a new tab, never a new window */
    guint windows = g_list_length(all_windows);
    open_file(w, b);
    pump();
    CHECK(n_tabs(w) == 2);
    CHECK(g_list_length(all_windows) == windows);
    Doc *db = current_doc(w);
    CHECK(db->file && g_file_equal(db->file, b));

    /* opening an open file just switches to it */
    open_file(w, a);
    pump();
    CHECK(n_tabs(w) == 2);
    Doc *da = current_doc(w);
    CHECK(g_file_equal(da->file, a));
    CHECK(strstr(gtk_window_get_title(GTK_WINDOW(w->window)), "a.cm7") != NULL);

    /* typing marks the tab; switching tabs updates the title */
    gtk_text_buffer_insert_at_cursor(db->buffer, "// edit\n", -1);
    pump();
    CHECK(g_str_has_prefix(gtk_label_get_text(GTK_LABEL(db->tab_label)), "• "));
    act_next_tab(NULL, NULL, w);
    pump();
    CHECK(current_doc(w) == db);
    CHECK(g_str_has_prefix(gtk_window_get_title(GTK_WINDOW(w->window)), "• b.cm7"));
    act_goto_tab(NULL, g_variant_new_int32(1), w);
    pump();
    CHECK(current_doc(w) == da);

    /* a modified file isn't reused for opening another one */
    GFile *c = write_file(dir, "c.cm7", "int main(void) { return 0; }\n");
    act_goto_tab(NULL, g_variant_new_int32(2), w);
    open_file(w, c);
    pump();
    CHECK(n_tabs(w) == 3);
    act_close_tab(NULL, NULL, w);                /* c: unmodified, closes at once */
    pump();
    CHECK(n_tabs(w) == 2);
    CHECK(prompt() == NULL);

    /* closing a modified tab asks; Cancel keeps it, Discard closes it */
    close_doc(db);
    pump();
    CHECK(prompt() != NULL);
    if (prompt()) gtk_dialog_response(prompt(), GTK_RESPONSE_CANCEL);
    pump();
    CHECK(n_tabs(w) == 2);
    close_doc(db);
    pump();
    if (prompt()) gtk_dialog_response(prompt(), GTK_RESPONSE_REJECT);
    pump();
    CHECK(n_tabs(w) == 1);

    /* Save writes the file */
    gtk_text_buffer_insert_at_cursor(da->buffer, "// saved\n", -1);
    close_doc(da);
    pump();
    if (prompt()) gtk_dialog_response(prompt(), GTK_RESPONSE_ACCEPT);
    pump();
    char *saved = NULL;
    g_file_load_contents(a, NULL, &saved, NULL, NULL, NULL);
    CHECK(saved && strstr(saved, "// saved"));
    g_free(saved);
    /* the last tab closed: a fresh one takes its place */
    CHECK(n_tabs(w) == 1);
    CHECK(doc_pristine(current_doc(w)));

    /* closing the window goes through the unsaved tabs; Cancel stops it */
    open_file(w, a);
    open_file(w, b);
    pump();
    gtk_text_buffer_insert_at_cursor(current_doc(w)->buffer, "x", -1);
    window_alive = TRUE;
    g_object_weak_ref(G_OBJECT(w->window), on_gone, NULL);
    gtk_window_close(GTK_WINDOW(w->window));
    pump();
    CHECK(prompt() != NULL);
    if (prompt()) gtk_dialog_response(prompt(), GTK_RESPONSE_CANCEL);
    pump();
    CHECK(window_alive);
    gtk_window_close(GTK_WINDOW(w->window));
    pump();
    if (prompt()) gtk_dialog_response(prompt(), GTK_RESPONSE_REJECT);
    pump();
    CHECK(!window_alive);

    /* a window with live builds in flight closes cleanly (jobs are dropped) */
    Window *w2 = window_new(app);
    doc_new(w2, NULL, templates[1].text);          /* has //viz functions */
    set_mode(w2, MODE_INTERPRETER);
    live_update(current_doc(w2));                   /* start a build now */
    pump();
    window_destroy(w2);
    pump();

    GFile *files[] = { a, b, c };
    for (int i = 0; i < 3; i++) { g_file_delete(files[i], NULL, NULL); g_object_unref(files[i]); }
    g_rmdir(dir);
    g_free(dir);
}

static void activate(GApplication *app, gpointer data)
{
    (void)data;
    g_application_hold(app);
    run_tests(GTK_APPLICATION(app));
    g_application_release(app);
}

int main(int argc, char **argv)
{
    (void)argc;
    GtkApplication *app = gtk_application_new("dev.composer.TestTabs", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(app, "startup", G_CALLBACK(on_startup), NULL);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    g_application_run(G_APPLICATION(app), 1, argv);
    g_object_unref(app);
    if (failures) { g_printerr("%d check(s) failed\n", failures); return 1; }
    printf("test_tabs: all checks passed\n");
    return 0;
}
