/*
 * screenshot — opens a song_path in the real editor (interpreter mode), waits for
 * the live renders (//viz, //midi, //show), and saves the window as a PNG.
 * Nothing is played: "--at f s" pretends f() has been playing for s seconds,
 * to see playheads and //show values that follow the song_path.
 *
 *   xvfb-run -a ./build/editor/screenshot song.cm7 out.png [--at main 1.2] [--line 30]
 */
#define main composer_main
#include "../src/main.c"
#undef main

static void pump_for(double seconds)
{
    gint64 end = g_get_monotonic_time() + (gint64)(seconds * 1e6);
    while (g_get_monotonic_time() < end)
        if (!g_main_context_iteration(NULL, FALSE)) g_usleep(2000);
}

static const char *song_path, *out_png, *at_fn;
static double at_seconds;
static int scroll_line = -1;

static void activate(GApplication *app, gpointer data)
{
    (void)data;
    g_application_hold(app);
    Window *w = window_new(GTK_APPLICATION(app));
    gtk_window_set_default_size(GTK_WINDOW(w->window), 1300, 950);
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(w->sidebar_toggle), FALSE);
    GFile *f = g_file_new_for_commandline_arg(song_path);
    Doc *d = doc_new(w, f, NULL);
    char *dir = g_path_get_dirname(g_file_peek_path(f));
    if (d) runner_set_cwd(d->runner, dir);            /* load_sample("x.wav") next to the song_path */
    g_free(dir);
    g_object_unref(f);
    if (!d) { g_printerr("cannot open %s\n", song_path); g_application_release(app); return; }
    set_mode(w, MODE_INTERPRETER);

    /* wait for the live update: a build, then one render per function */
    pump_for(1.0);
    gint64 give_up = g_get_monotonic_time() + 60 * G_USEC_PER_SEC;
    while ((d->live_timer || d->viz_queue->len) && g_get_monotonic_time() < give_up) pump_for(0.2);
    pump_for(2.5);                                     /* the last render */

    if (scroll_line >= 0) {
        GtkTextIter it;
        gtk_text_buffer_get_iter_at_line(d->buffer, &it, scroll_line);
        gtk_text_view_scroll_to_iter(composer_editor_view(d->editor), &it, 0, TRUE, 0, 0);
        pump_for(0.5);
    }
    if (at_fn) {
        composer_editor_set_playing(d->editor, at_fn);
        pump_for(at_seconds);
    }

    GdkPaintable *paint = gtk_widget_paintable_new(w->window);
    int width = gtk_widget_get_width(w->window), height = gtk_widget_get_height(w->window);
    GtkSnapshot *snap = gtk_snapshot_new();
    gdk_paintable_snapshot(paint, snap, width, height);
    GskRenderNode *node = gtk_snapshot_free_to_node(snap);
    GskRenderer *renderer = gtk_native_get_renderer(GTK_NATIVE(w->window));
    GdkTexture *tex = gsk_renderer_render_texture(renderer, node, &GRAPHENE_RECT_INIT(0, 0, width, height));
    gdk_texture_save_to_png(tex, out_png);
    printf("saved %s (%dx%d)\n", out_png, width, height);
    g_object_unref(tex);
    gsk_render_node_unref(node);
    g_object_unref(paint);
    window_destroy(w);
    pump_for(0.3);
    g_application_release(app);
}

int main(int argc, char **argv)
{
    if (argc < 3) { g_printerr("usage: screenshot song.cm7 out.png [--at function seconds] [--line n]\n"); return 2; }
    song_path = argv[1];
    out_png = argv[2];
    for (int i = 3; i < argc; i++) {
        if (!strcmp(argv[i], "--at") && i + 2 < argc) { at_fn = argv[i + 1]; at_seconds = g_ascii_strtod(argv[i + 2], NULL); i += 2; }
        else if (!strcmp(argv[i], "--line") && i + 1 < argc) scroll_line = atoi(argv[++i]);
    }
    GtkApplication *app = gtk_application_new("dev.composer.Screenshot", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(app, "startup", G_CALLBACK(on_startup), NULL);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    g_application_run(G_APPLICATION(app), 1, argv);
    g_object_unref(app);
    return 0;
}
