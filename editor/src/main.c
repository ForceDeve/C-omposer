/*
 * main.c — the C-omposer window: tabs of documents, header bar, output
 * panel, status bar, projects sidebar.
 *
 * A window holds any number of documents (Doc), one per tab. Each Doc has
 * its own editor, file, build/run state and export path; everything else
 * (header bar, output, status bar, sidebar, run mode) belongs to the window.
 * Only the visible tab does live work (rebuilding //viz panels, animating a
 * background visualizer), so background tabs cost nothing.
 */
#include <gtk/gtk.h>
#include <string.h>

#include "editor.h"
#include "language.h"
#include "theme.h"
#include "settings.h"

#include "runner.h"
#include "runinfo.h"
#include "sidebar.h"
#include "prefs.h"
#include "audio.h"

#define COMPOSER_APP_ID "dev.composer.CComposer"   /* also the icon and .desktop name */

typedef enum { MODE_INTERPRETER, MODE_COMPILER } RunMode;

typedef struct Window Window;

typedef struct {
    Window         *w;
    ComposerEditor *editor;
    GtkTextBuffer  *buffer;          /* our own ref: outlives the editor in teardown */
    GtkWidget      *page;            /* the notebook page (the editor's widget) */
    GtkWidget      *tab_label;
    GFile          *file;
    Runner         *runner;
    char           *export_path;     /* where 🔨 writes; asked for once */
    guint           live_timer;
    guint           live_gen;        /* newer live updates make older renders stale */
    GPtrArray      *viz_queue;       /* function names still to render */
    gboolean        close_after_save;
} Doc;

struct Window {
    GtkApplication *app;
    GtkWidget      *window;
    GtkWidget      *title;
    GtkWidget      *status_pos;
    GtkWidget      *status_msg;
    GtkWidget      *notebook;
    gboolean        closing;         /* window close in progress: going through unsaved tabs */
    gboolean        destroying;      /* tearing down: ignore tab switches */

    RunMode         mode;
    GtkWidget      *play_button;     /* ▶ play live                             */
    GtkWidget      *build_button;    /* 🔨 compile to an audio file and play it */
    GMenu          *template_menu;   /* rebuilt when templates change          */
    GtkTextBuffer  *output;
    GtkWidget      *output_view;

    Sidebar        *sidebar;
    GtkWidget      *sidebar_toggle;
};

static GList *all_windows;          /* Window*: settings apply to every window */

/* Templates, generated at build time from the .cm7 files in editor/templates. */
extern const char TEMPLATE_basic[];
extern const char TEMPLATE_test_functions[];
extern const char TEMPLATE_synths[];
extern const char TEMPLATE_showcase[];

static const struct { const char *id, *label; const char *text; } templates[] = {
    { "basic",          "Basic C program", TEMPLATE_basic },
    { "test-functions", "Test functions",  TEMPLATE_test_functions },
    { "synths",         "Make a synth",    TEMPLATE_synths },
    { "showcase",       "Cm7 showcase",    TEMPLATE_showcase },
};

static Window *window_new(GtkApplication *app);
static Doc    *doc_new(Window *w, GFile *file, const char *text);
static void    close_doc(Doc *d);
static void    continue_closing(Window *w);
static void    schedule_live_update(Doc *d, guint delay_ms);

/* ------------------------------------------------------------------ */
/*  Small helpers                                                      */
/* ------------------------------------------------------------------ */

/* the editor looks up #include "x.cm7" next to the file */
static void doc_sync_path(Doc *d)
{
    char *path = d->file ? g_file_get_path(d->file) : NULL;
    composer_editor_set_path(d->editor, path);
    g_free(path);
}

static Doc *doc_of_page(GtkWidget *page) { return page ? g_object_get_data(G_OBJECT(page), "doc") : NULL; }

static Doc *current_doc(Window *w)
{
    int n = gtk_notebook_get_current_page(GTK_NOTEBOOK(w->notebook));
    return n < 0 ? NULL : doc_of_page(gtk_notebook_get_nth_page(GTK_NOTEBOOK(w->notebook), n));
}

static gboolean is_current(Doc *d) { return !d->w->destroying && current_doc(d->w) == d; }

/* Every tab, in order. Free the list (not the docs). */
static GList *docs(Window *w)
{
    GList *l = NULL;
    for (int i = gtk_notebook_get_n_pages(GTK_NOTEBOOK(w->notebook)) - 1; i >= 0; i--)
        l = g_list_prepend(l, doc_of_page(gtk_notebook_get_nth_page(GTK_NOTEBOOK(w->notebook), i)));
    return l;
}

static gboolean doc_modified(Doc *d) { return gtk_text_buffer_get_modified(d->buffer); }

/* An untitled tab nobody has typed in: opening a file can take its place. */
static gboolean doc_pristine(Doc *d) { return !d->file && !doc_modified(d); }

static char *doc_name(Doc *d)
{
    return d->file ? g_file_get_basename(d->file)
                   : g_strdup_printf("untitled.%s", language_get()->file_extension);
}

static void set_status(Window *w, const char *msg)
{
    gtk_label_set_text(GTK_LABEL(w->status_msg), msg ? msg : "");
}

static void update_title(Window *w)
{
    Doc *d = current_doc(w);
    if (!d) return;
    char *name = doc_name(d);
    char *title = g_strdup_printf("%s%s — C-omposer", doc_modified(d) ? "• " : "", name);
    gtk_label_set_text(GTK_LABEL(w->title), title);
    gtk_window_set_title(GTK_WINDOW(w->window), title);
    g_free(title);
    g_free(name);
}

static void update_tab(Doc *d)
{
    char *name = doc_name(d);
    char *text = g_strdup_printf("%s%s", doc_modified(d) ? "• " : "", name);
    gtk_label_set_text(GTK_LABEL(d->tab_label), text);
    char *path = d->file ? g_file_get_path(d->file) : NULL;
    gtk_widget_set_tooltip_text(gtk_widget_get_parent(d->tab_label), path ? path : name);
    g_free(path); g_free(text); g_free(name);
    if (is_current(d)) update_title(d->w);
}

static void show_cursor_position(Doc *d)
{
    GtkTextIter c;
    gtk_text_buffer_get_iter_at_mark(d->buffer, &c, gtk_text_buffer_get_insert(d->buffer));
    char text[64];
    g_snprintf(text, sizeof text, "Ln %d, Col %d", gtk_text_iter_get_line(&c) + 1, gtk_text_iter_get_line_offset(&c) + 1);
    gtk_label_set_text(GTK_LABEL(d->w->status_pos), text);
}

static void on_modified_changed(GtkTextBuffer *buf, gpointer data)
{
    (void)buf;
    update_tab(data);
}

static void on_cursor(ComposerEditor *ed, int line, int col, gpointer data)
{
    (void)ed;
    Doc *d = data;
    if (!is_current(d)) return;
    char text[64];
    g_snprintf(text, sizeof text, "Ln %d, Col %d", line, col);
    gtk_label_set_text(GTK_LABEL(d->w->status_pos), text);
}

static void focus_doc(Doc *d)
{
    int n = gtk_notebook_page_num(GTK_NOTEBOOK(d->w->notebook), d->page);
    if (n >= 0) gtk_notebook_set_current_page(GTK_NOTEBOOK(d->w->notebook), n);
    gtk_widget_grab_focus(GTK_WIDGET(composer_editor_view(d->editor)));
}

/* ------------------------------------------------------------------ */
/*  Files                                                              */
/* ------------------------------------------------------------------ */

static gboolean load_into(Doc *d, GFile *file)
{
    char *contents = NULL;
    gsize len = 0;
    GError *err = NULL;
    if (!g_file_load_contents(file, NULL, &contents, &len, NULL, &err)) {
        set_status(d->w, err->message);
        g_error_free(err);
        return FALSE;
    }
    if (!g_utf8_validate(contents, len, NULL)) {
        set_status(d->w, "Cannot open: file is not valid UTF-8 text");
        g_free(contents);
        return FALSE;
    }
    composer_editor_set_text(d->editor, contents);
    g_free(contents);
    g_set_object(&d->file, file);
    doc_sync_path(d);
    g_clear_pointer(&d->export_path, g_free);
    update_tab(d);
    set_status(d->w, NULL);
    return TRUE;
}

static gboolean save_doc(Doc *d, GFile *file)
{
    char *text = composer_editor_get_text(d->editor);
    GError *err = NULL;
    gboolean ok = g_file_replace_contents(file, text, strlen(text), NULL, FALSE,
                                          G_FILE_CREATE_NONE, NULL, NULL, &err);
    g_free(text);
    if (!ok) {
        set_status(d->w, err->message);
        g_error_free(err);
        return FALSE;
    }
    g_set_object(&d->file, file);
    doc_sync_path(d);
    gtk_text_buffer_set_modified(d->buffer, FALSE);
    update_tab(d);
    set_status(d->w, "Saved");
    return TRUE;
}

/* Open a file in this window: its tab if it's open already, else the
 * current tab if that's an untouched template, else a new tab. */
static void open_file(Window *w, GFile *file)
{
    GList *all = docs(w);
    for (GList *l = all; l; l = l->next) {
        Doc *d = l->data;
        if (d->file && g_file_equal(d->file, file)) {
            focus_doc(d);
            g_list_free(all);
            return;
        }
    }
    g_list_free(all);
    Doc *cur = current_doc(w);
    if (cur && doc_pristine(cur)) {
        if (load_into(cur, file)) focus_doc(cur);
    } else {
        doc_new(w, file, NULL);
    }
}

static void after_save_as(Doc *d, GFile *file)
{
    gboolean close = d->close_after_save;
    d->close_after_save = FALSE;
    if (save_doc(d, file) && close) {
        close_doc(d);
        if (d->w->closing) continue_closing(d->w);
    } else if (close) {
        d->w->closing = FALSE;
    }
}

static void save_cancelled(Doc *d)
{
    if (d->close_after_save) d->w->closing = FALSE;
    d->close_after_save = FALSE;
}

/* ------------------------------------------------------------------ */
/*  File dialogs (GtkFileDialog on 4.10+, GtkFileChooserNative before)  */
/* ------------------------------------------------------------------ */

#if GTK_CHECK_VERSION(4, 10, 0)

static GtkFileDialog *make_dialog(Doc *d, const char *title)
{
    GtkFileDialog *dlg = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dlg, title);
    GtkFileFilter *f = gtk_file_filter_new();
    char *pattern = g_strdup_printf("*.%s", language_get()->file_extension);
    gtk_file_filter_set_name(f, "Cm7 source");
    gtk_file_filter_add_pattern(f, pattern);
    GListStore *filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
    g_list_store_append(filters, f);
    GtkFileFilter *all = gtk_file_filter_new();
    gtk_file_filter_set_name(all, "All files");
    gtk_file_filter_add_pattern(all, "*");
    g_list_store_append(filters, all);
    gtk_file_dialog_set_filters(dlg, G_LIST_MODEL(filters));
    g_object_unref(filters);
    g_object_unref(f);
    g_object_unref(all);
    g_free(pattern);
    if (d && d->file)
        gtk_file_dialog_set_initial_file(dlg, d->file);
    return dlg;
}

static void open_done(GObject *src, GAsyncResult *res, gpointer data)
{
    GListModel *files = gtk_file_dialog_open_multiple_finish(GTK_FILE_DIALOG(src), res, NULL);
    if (!files) return;
    for (guint i = 0; i < g_list_model_get_n_items(files); i++) {
        GFile *f = g_list_model_get_item(files, i);
        open_file(data, f);
        g_object_unref(f);
    }
    g_object_unref(files);
}

static void save_done(GObject *src, GAsyncResult *res, gpointer data)
{
    GFile *file = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(src), res, NULL);
    if (file) {
        after_save_as(data, file);
        g_object_unref(file);
    } else {
        save_cancelled(data);
    }
}

static void show_open_dialog(Window *w)
{
    GtkFileDialog *dlg = make_dialog(current_doc(w), "Open composition");
    gtk_file_dialog_open_multiple(dlg, GTK_WINDOW(w->window), NULL, open_done, w);
    g_object_unref(dlg);
}

static void show_save_dialog(Doc *d)
{
    GtkFileDialog *dlg = make_dialog(d, "Save composition");
    if (!d->file) {
        char *name = doc_name(d);
        gtk_file_dialog_set_initial_name(dlg, name);
        g_free(name);
    }
    gtk_file_dialog_save(dlg, GTK_WINDOW(d->w->window), NULL, save_done, d);
    g_object_unref(dlg);
}

#else /* GTK < 4.10 */

typedef struct { Window *w; Doc *d; } ChooserJob;

static void chooser_response(GtkNativeDialog *dlg, int response, gpointer data)
{
    ChooserJob *j = data;
    gboolean saving = gtk_file_chooser_get_action(GTK_FILE_CHOOSER(dlg)) == GTK_FILE_CHOOSER_ACTION_SAVE;
    if (saving) {
        GFile *file = response == GTK_RESPONSE_ACCEPT ? gtk_file_chooser_get_file(GTK_FILE_CHOOSER(dlg)) : NULL;
        if (file) { after_save_as(j->d, file); g_object_unref(file); }
        else      save_cancelled(j->d);
    } else if (response == GTK_RESPONSE_ACCEPT) {
        GListModel *files = gtk_file_chooser_get_files(GTK_FILE_CHOOSER(dlg));
        for (guint i = 0; i < g_list_model_get_n_items(files); i++) {
            GFile *f = g_list_model_get_item(files, i);
            open_file(j->w, f);
            g_object_unref(f);
        }
        g_object_unref(files);
    }
    g_free(j);
    g_object_unref(dlg);
}

static void show_chooser(Window *w, Doc *d, gboolean save)
{
    GtkFileChooserNative *dlg = gtk_file_chooser_native_new(
        save ? "Save composition" : "Open composition", GTK_WINDOW(w->window),
        save ? GTK_FILE_CHOOSER_ACTION_SAVE : GTK_FILE_CHOOSER_ACTION_OPEN,
        save ? "_Save" : "_Open", "_Cancel");
    GtkFileFilter *f = gtk_file_filter_new();
    char *pattern = g_strdup_printf("*.%s", language_get()->file_extension);
    gtk_file_filter_set_name(f, "Cm7 source");
    gtk_file_filter_add_pattern(f, pattern);
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dlg), f);
    GtkFileFilter *all = gtk_file_filter_new();
    gtk_file_filter_set_name(all, "All files");
    gtk_file_filter_add_pattern(all, "*");
    gtk_file_chooser_add_filter(GTK_FILE_CHOOSER(dlg), all);
    g_object_unref(f);
    g_object_unref(all);
    g_free(pattern);
    if (save) {
        if (d->file) {
            gtk_file_chooser_set_file(GTK_FILE_CHOOSER(dlg), d->file, NULL);
        } else {
            char *name = doc_name(d);
            gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dlg), name);
            g_free(name);
        }
    } else {
        gtk_file_chooser_set_select_multiple(GTK_FILE_CHOOSER(dlg), TRUE);
    }
    ChooserJob *j = g_new0(ChooserJob, 1);
    *j = (ChooserJob){ w, d };
    g_signal_connect(dlg, "response", G_CALLBACK(chooser_response), j);
    gtk_native_dialog_show(GTK_NATIVE_DIALOG(dlg));
}

static void show_open_dialog(Window *w) { show_chooser(w, NULL, FALSE); }
static void show_save_dialog(Doc *d)    { show_chooser(d->w, d, TRUE); }

#endif

/* ------------------------------------------------------------------ */
/*  Actions: files and tabs                                            */
/* ------------------------------------------------------------------ */

static void act_open(GSimpleAction *a, GVariant *p, gpointer data)
{
    (void)a; (void)p;
    show_open_dialog(data);
}

static void act_save(GSimpleAction *a, GVariant *p, gpointer data)
{
    (void)a; (void)p;
    Doc *d = current_doc(data);
    if (!d) return;
    if (d->file) save_doc(d, d->file);
    else         show_save_dialog(d);
}

static void act_save_as(GSimpleAction *a, GVariant *p, gpointer data)
{
    (void)a; (void)p;
    Doc *d = current_doc(data);
    if (d) show_save_dialog(d);
}

static void act_new_tab(GSimpleAction *a, GVariant *p, gpointer data)
{
    (void)a; (void)p;
    doc_new(data, NULL, templates[0].text);
}

static void act_new_window(GSimpleAction *a, GVariant *p, gpointer data)
{
    (void)a; (void)p;
    Window *w = window_new(((Window *)data)->app);
    doc_new(w, NULL, templates[0].text);
}

static void act_close_tab(GSimpleAction *a, GVariant *p, gpointer data)
{
    (void)a; (void)p;
    Doc *d = current_doc(data);
    if (d) close_doc(d);
}

static void act_next_tab(GSimpleAction *a, GVariant *p, gpointer data)
{
    (void)a; (void)p;
    Window *w = data;
    GtkNotebook *nb = GTK_NOTEBOOK(w->notebook);
    int n = gtk_notebook_get_n_pages(nb);
    if (n > 1) gtk_notebook_set_current_page(nb, (gtk_notebook_get_current_page(nb) + 1) % n);
}

static void act_prev_tab(GSimpleAction *a, GVariant *p, gpointer data)
{
    (void)a; (void)p;
    Window *w = data;
    GtkNotebook *nb = GTK_NOTEBOOK(w->notebook);
    int n = gtk_notebook_get_n_pages(nb);
    if (n > 1) gtk_notebook_set_current_page(nb, (gtk_notebook_get_current_page(nb) + n - 1) % n);
}

/* Alt+1 .. Alt+9 (9 = last tab, as in browsers) */
static void act_goto_tab(GSimpleAction *a, GVariant *p, gpointer data)
{
    (void)a;
    Window *w = data;
    GtkNotebook *nb = GTK_NOTEBOOK(w->notebook);
    int i = g_variant_get_int32(p), n = gtk_notebook_get_n_pages(nb);
    if (i == 9 || i > n) i = n;
    if (i >= 1) gtk_notebook_set_current_page(nb, i - 1);
}

/* ------------------------------------------------------------------ */
/*  Templates                                                          */
/* ------------------------------------------------------------------ */

/* Your own templates: ~/.config/c-omposer/templates/<name>.cm7 */
static char *user_template_dir(void)
{
    char *dir = settings_dir();
    char *t = g_build_filename(dir, "templates", NULL);
    g_free(dir);
    return t;
}

static void use_template_text(Window *w, const char *text)
{
    Doc *d = current_doc(w);
    if (d && doc_pristine(d)) {                /* nothing to lose: reuse the tab */
        composer_editor_set_text(d->editor, text);
        update_tab(d);
    } else {
        doc_new(w, NULL, text);                /* never throw away work: a new tab */
    }
}

/* id: a built-in's id, or "user:<file name>" */
static void act_template(GSimpleAction *a, GVariant *p, gpointer data)
{
    (void)a;
    Window *w = data;
    const char *id = g_variant_get_string(p, NULL);
    if (g_str_has_prefix(id, "user:")) {
        char *dir = user_template_dir();
        char *path = g_build_filename(dir, id + 5, NULL);
        char *text = NULL;
        if (g_file_get_contents(path, &text, NULL, NULL) && g_utf8_validate(text, -1, NULL))
            use_template_text(w, text);
        else
            set_status(w, "Couldn't read that template");
        g_free(text); g_free(path); g_free(dir);
        return;
    }
    for (size_t i = 0; i < G_N_ELEMENTS(templates); i++)
        if (!strcmp(templates[i].id, id)) use_template_text(w, templates[i].text);
}

static int by_string(gconstpointer a, gconstpointer b)
{
    return g_utf8_collate(*(char *const *)a, *(char *const *)b);
}

static void fill_template_menu(GMenu *m)
{
    g_menu_remove_all(m);
    GMenu *builtin = g_menu_new();
    for (size_t i = 0; i < G_N_ELEMENTS(templates); i++) {
        char *action = g_strdup_printf("win.template::%s", templates[i].id);
        g_menu_append(builtin, templates[i].label, action);
        g_free(action);
    }
    g_menu_append_section(m, NULL, G_MENU_MODEL(builtin));
    g_object_unref(builtin);

    GMenu *mine = g_menu_new();
    char *dir = user_template_dir();
    GDir *d = g_dir_open(dir, 0, NULL);
    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    const char *f;
    while (d && (f = g_dir_read_name(d)))
        if (g_str_has_suffix(f, ".cm7")) g_ptr_array_add(names, g_strdup(f));
    if (d) g_dir_close(d);
    g_ptr_array_sort(names, by_string);
    for (guint i = 0; i < names->len; i++) {
        const char *file = names->pdata[i];
        char *label = g_strndup(file, strlen(file) - 4);
        for (char *c = label; *c; c++) if (*c == '_') *c = ' ';
        GMenuItem *it = g_menu_item_new(NULL, NULL);
        g_menu_item_set_label(it, label);                 /* plain label: no mnemonic games */
        g_menu_item_set_action_and_target_value(it, "win.template", g_variant_new_printf("user:%s", file));
        g_menu_append_item(mine, it);
        g_object_unref(it);
        g_free(label);
    }
    g_ptr_array_unref(names);
    g_free(dir);
    g_menu_append_section(m, NULL, G_MENU_MODEL(mine));
    g_object_unref(mine);

    GMenu *manage = g_menu_new();
    g_menu_append(manage, "Save this file as a template…", "win.save-template");
    g_menu_append(manage, "Open my templates folder", "win.open-templates");
    g_menu_append_section(m, NULL, G_MENU_MODEL(manage));
    g_object_unref(manage);
}

static void refresh_template_menus(void)
{
    for (GList *l = all_windows; l; l = l->next)
        fill_template_menu(((Window *)l->data)->template_menu);
}

/* "Save as template": a small name prompt */
typedef struct { Window *w; char *text; GtkWidget *dialog, *entry; } TemplatePrompt;

static void save_template_now(GtkWidget *button, gpointer data)
{
    (void)button;
    TemplatePrompt *tp = data;
    const char *name = gtk_editable_get_text(GTK_EDITABLE(tp->entry));
    char *clean = g_strstrip(g_strdup(name));
    if (*clean) {
        for (char *c = clean; *c; c++)
            if (*c == '/' || *c == '\\' || *c == ' ') *c = '_';
        char *dir = user_template_dir();
        g_mkdir_with_parents(dir, 0755);
        char *file = g_strconcat(clean, ".cm7", NULL);
        char *path = g_build_filename(dir, file, NULL);
        GError *err = NULL;
        if (g_file_set_contents(path, tp->text, -1, &err)) {
            char *msg = g_strdup_printf("Saved template \"%s\"", name);
            set_status(tp->w, msg);
            g_free(msg);
            refresh_template_menus();
        } else {
            set_status(tp->w, err->message);
            g_error_free(err);
        }
        g_free(path); g_free(file); g_free(dir);
    }
    g_free(clean);
    gtk_window_destroy(GTK_WINDOW(tp->dialog));
}

static void template_prompt_free(gpointer data)
{
    TemplatePrompt *tp = data;
    g_free(tp->text);
    g_free(tp);
}

static void act_save_template(GSimpleAction *a, GVariant *p, gpointer data)
{
    (void)a; (void)p;
    Window *w = data;
    Doc *d = current_doc(w);
    if (!d) return;
    TemplatePrompt *tp = g_new0(TemplatePrompt, 1);
    tp->w = w;
    tp->text = composer_editor_get_text(d->editor);   /* the text as it is now */
    tp->dialog = gtk_window_new();
    gtk_window_set_title(GTK_WINDOW(tp->dialog), "Save as template");
    gtk_window_set_transient_for(GTK_WINDOW(tp->dialog), GTK_WINDOW(w->window));
    gtk_window_set_modal(GTK_WINDOW(tp->dialog), TRUE);
    gtk_window_set_default_size(GTK_WINDOW(tp->dialog), 360, -1);
    g_object_set_data_full(G_OBJECT(tp->dialog), "prompt", tp, template_prompt_free);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_add_css_class(box, "composer-prefs");
    GtkWidget *label = gtk_label_new("Template name (it shows up under ☰ → New from template):");
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    tp->entry = gtk_entry_new();
    char *base = d->file ? g_file_get_basename(d->file) : g_strdup("my template.cm7");
    char *dot = strrchr(base, '.');
    if (dot) *dot = '\0';
    gtk_editable_set_text(GTK_EDITABLE(tp->entry), base);
    g_free(base);
    GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_halign(buttons, GTK_ALIGN_END);
    GtkWidget *cancel = gtk_button_new_with_label("Cancel");
    GtkWidget *save = gtk_button_new_with_label("Save");
    gtk_widget_add_css_class(save, "suggested-action");
    g_signal_connect_swapped(cancel, "clicked", G_CALLBACK(gtk_window_destroy), tp->dialog);
    g_signal_connect(save, "clicked", G_CALLBACK(save_template_now), tp);
    g_signal_connect(tp->entry, "activate", G_CALLBACK(save_template_now), tp);
    gtk_box_append(GTK_BOX(buttons), cancel);
    gtk_box_append(GTK_BOX(buttons), save);
    gtk_box_append(GTK_BOX(box), label);
    gtk_box_append(GTK_BOX(box), tp->entry);
    gtk_box_append(GTK_BOX(box), buttons);
    gtk_window_set_child(GTK_WINDOW(tp->dialog), box);
    gtk_window_present(GTK_WINDOW(tp->dialog));
}

static void act_open_templates(GSimpleAction *a, GVariant *p, gpointer data)
{
    (void)a; (void)p;
    Window *w = data;
    char *dir = user_template_dir();
    g_mkdir_with_parents(dir, 0755);
    char *uri = g_filename_to_uri(dir, NULL, NULL);
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    gtk_show_uri(GTK_WINDOW(w->window), uri, GDK_CURRENT_TIME);
    G_GNUC_END_IGNORE_DEPRECATIONS
    g_free(uri); g_free(dir);
}

/* ------------------------------------------------------------------ */
/*  Closing tabs and windows with unsaved changes                      */
/* ------------------------------------------------------------------ */

static gboolean destroy_later(gpointer data)
{
    gtk_window_destroy(GTK_WINDOW(data));
    return G_SOURCE_REMOVE;
}

/* Deferred: we're often inside a dialog's response handler here, and that
 * dialog still points at this window until the handler returns. */
static void window_destroy(Window *w)
{
    if (w->destroying) return;
    w->destroying = TRUE;
    gtk_widget_set_visible(w->window, FALSE);
    g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, destroy_later, g_object_ref(w->window), g_object_unref);
}

static void remove_doc(Doc *d)
{
    Window *w = d->w;
    int n = gtk_notebook_page_num(GTK_NOTEBOOK(w->notebook), d->page);
    if (n < 0) return;
    gboolean last = gtk_notebook_get_n_pages(GTK_NOTEBOOK(w->notebook)) == 1;
    if (last && w->closing) {
        window_destroy(w);                     /* the doc goes with the window */
        return;
    }
    gtk_notebook_remove_page(GTK_NOTEBOOK(w->notebook), n);   /* frees the doc */
    if (last)                                  /* never an empty window */
        doc_new(w, NULL, templates[0].text);
}

G_GNUC_BEGIN_IGNORE_DEPRECATIONS   /* GtkMessageDialog: still fine, deprecated in 4.10 */

static void close_response(GtkDialog *dialog, int response, gpointer data)
{
    Doc *d = data;
    Window *w = d->w;
    gtk_window_destroy(GTK_WINDOW(dialog));
    if (response == GTK_RESPONSE_REJECT) {            /* discard */
        remove_doc(d);
        if (w->closing) continue_closing(w);
    } else if (response == GTK_RESPONSE_ACCEPT) {     /* save */
        if (d->file) {
            if (save_doc(d, d->file)) {
                remove_doc(d);
                if (w->closing) continue_closing(w);
            } else {
                w->closing = FALSE;
            }
        } else {
            d->close_after_save = TRUE;
            show_save_dialog(d);
        }
    } else {                                          /* cancel */
        w->closing = FALSE;
    }
}

static void ask_to_save(Doc *d)
{
    focus_doc(d);
    char *name = doc_name(d);
    GtkWidget *dlg = gtk_message_dialog_new(GTK_WINDOW(d->w->window), GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
                                            GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE,
                                            "Save changes to %s?", name);
    g_free(name);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dlg), "Unsaved changes will be lost.");
    gtk_dialog_add_buttons(GTK_DIALOG(dlg), "_Discard", GTK_RESPONSE_REJECT,
                           "_Cancel", GTK_RESPONSE_CANCEL, "_Save", GTK_RESPONSE_ACCEPT, NULL);
    gtk_dialog_set_default_response(GTK_DIALOG(dlg), GTK_RESPONSE_ACCEPT);
    g_signal_connect(dlg, "response", G_CALLBACK(close_response), d);
    gtk_window_present(GTK_WINDOW(dlg));
}

G_GNUC_END_IGNORE_DEPRECATIONS

static void close_doc(Doc *d)
{
    if (doc_modified(d)) ask_to_save(d);
    else                 remove_doc(d);
}

/* Closing the window: ask about each unsaved tab in turn, then go. */
static void continue_closing(Window *w)
{
    if (!w->closing) return;
    GList *all = docs(w);
    Doc *unsaved = NULL;
    for (GList *l = all; l && !unsaved; l = l->next)
        if (doc_modified(l->data)) unsaved = l->data;
    g_list_free(all);
    if (unsaved) ask_to_save(unsaved);
    else         window_destroy(w);
}

static gboolean on_close_request(GtkWindow *win, gpointer data)
{
    (void)win;
    Window *w = data;
    if (w->destroying) return FALSE;
    w->closing = TRUE;
    continue_closing(w);
    return TRUE;                                      /* we destroy it ourselves */
}

/* ------------------------------------------------------------------ */
/*  Output panel                                                       */
/* ------------------------------------------------------------------ */

static void output_append(Window *w, const char *text)
{
    if (!text || !*text) return;
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(w->output, &end);
    gtk_text_buffer_insert(w->output, &end, text, -1);
    if (text[strlen(text) - 1] != '\n') {
        gtk_text_buffer_get_end_iter(w->output, &end);
        gtk_text_buffer_insert(w->output, &end, "\n", 1);
    }
    gtk_text_buffer_get_end_iter(w->output, &end);
    GtkTextMark *m = gtk_text_buffer_create_mark(w->output, NULL, &end, FALSE);
    gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(w->output_view), m);
    gtk_text_buffer_delete_mark(w->output, m);
}

static void output_heading(Window *w, const char *fmt, const char *arg)
{
    GDateTime *now = g_date_time_new_now_local();
    char *time = g_date_time_format(now, "%H:%M:%S");
    char *what = g_strdup_printf(fmt, arg);
    char *line = g_strdup_printf("\n[%s] %s\n", time, what);
    output_append(w, line);
    g_free(line); g_free(what); g_free(time);
    g_date_time_unref(now);
}

static void act_clear_output(GSimpleAction *a, GVariant *p, gpointer data)
{
    (void)a; (void)p;
    Window *w = data;
    gtk_text_buffer_set_text(w->output, "", 0);
}

/* ------------------------------------------------------------------ */
/*  Running code: ▶ buttons, Run, Stop                                 */
/* ------------------------------------------------------------------ */

static const src_function *find_function(Doc *d, const char *name)
{
    const src_function *fn;
    int n = composer_editor_functions(d->editor, &fn);
    for (int i = 0; i < n; i++)
        if (!strcmp(fn[i].name, name)) return &fn[i];
    return NULL;
}

/* Load a render and show it in the function's //viz panel (if it has one). */
static double show_render(Doc *d, const char *function, const char *path, gboolean for_visualizer)
{
    sound s = sound_load(path);
    double seconds = s.frames ? (double)s.frames / audio.rate : 0;
    const src_function *f = function ? find_function(d, function) : NULL;
    if (s.frames && f && f->viz)
        composer_editor_set_viz_audio(d->editor, function, s.l, s.r, s.frames, audio.rate);
    Visuals *vis = composer_editor_visuals(d->editor);
    if (for_visualizer && s.frames && visuals_wants_audio(vis))
        visuals_set_audio(vis, s.l, s.r, s.frames, audio.rate);
    sound_free(&s);
    return seconds;
}

/* What a render reported besides audio: its notes (//midi) and //show values.
 * Read even when the render failed or was silent: //show still has values. */
static void load_info(Doc *d, const char *function, const char *path, gboolean replace)
{
    char *prefix = runner_info_prefix(d->runner, path);
    EditorNote *notes;
    int n;
    double seconds;
    if (runinfo_notes(prefix, &notes, &n, &seconds)) {
        composer_editor_set_midi(d->editor, function, notes, n, seconds);
        g_free(notes);
    }
    EditorShow *shows;
    if (runinfo_shows(prefix, &shows, &n)) {
        composer_editor_add_shows(d->editor, function, shows, n, replace);
        g_free(shows);
    }
    g_free(prefix);
}

/* Stop whatever any tab of this window is playing. */
static void stop_all(Window *w)
{
    GList *all = docs(w);
    for (GList *l = all; l; l = l->next) {
        Doc *d = l->data;
        runner_stop(d->runner);
        composer_editor_set_playing(d->editor, NULL);
        visuals_play_stopped(composer_editor_visuals(d->editor));
    }
    g_list_free(all);
}

typedef struct { Doc *d; char *function; char *path; gboolean started, failed; } Job;

static Job *job_new(Doc *d, const char *function, const char *path)
{
    Job *j = g_new0(Job, 1);
    j->d = d; j->function = g_strdup(function); j->path = g_strdup(path);
    return j;
}
static void job_free(gpointer p) { Job *j = p; g_free(j->function); g_free(j->path); g_free(j); }

static void playback_ended(gpointer data)
{
    Doc *d = data;
    composer_editor_set_playing(d->editor, NULL);
    visuals_play_stopped(composer_editor_visuals(d->editor));
    set_status(d->w, NULL);
}

static void play_rendered(gboolean ok, const char *out, const char *path, gpointer data)
{
    Job *j = data;
    Doc *d = j->d;
    output_append(d->w, out);
    composer_editor_set_busy(d->editor, NULL);
    load_info(d, j->function, path, TRUE);
    if (ok) {
        show_render(d, j->function, path, TRUE);
        char *err = NULL;
        stop_all(d->w);
        if (runner_play(d->runner, path, playback_ended, d, &err)) {
            composer_editor_set_playing(d->editor, j->function);
            visuals_play_started(composer_editor_visuals(d->editor));
            char *msg = g_strdup_printf("Playing %s()", j->function);
            set_status(d->w, msg);
            g_free(msg);
        } else {
            output_append(d->w, err);
            set_status(d->w, err);
            g_free(err);
        }
    } else {
        set_status(d->w, "Run failed — see Output");
    }
    job_free(j);
}

/* Live play: what the runner says while the song plays. */
static void live_event(RunnerLiveEvent ev, const char *text, const float *l, const float *r, guint frames, gpointer data)
{
    Job *j = data;
    Doc *d = j->d;
    Visuals *vis = composer_editor_visuals(d->editor);
    switch (ev) {
    case RUNNER_LIVE_OUTPUT:
        output_append(d->w, text);
        break;
    case RUNNER_LIVE_STARTED: {
        j->started = TRUE;
        composer_editor_set_busy(d->editor, NULL);
        load_info(d, j->function, j->path, TRUE);
        composer_editor_set_playing(d->editor, j->function);
        visuals_stream_start(vis, audio.rate);
        char *msg = g_strdup_printf("Playing %s() live", j->function);
        set_status(d->w, msg);
        g_free(msg);
        break;
    }
    case RUNNER_LIVE_AUDIO:
        visuals_stream_push(vis, l, r, frames);
        break;
    case RUNNER_LIVE_POSITION:                  /* where the sound really is: playheads follow it */
        composer_editor_sync_playhead(d->editor, frames / (double)audio.rate);
        visuals_stream_sync(vis, frames / (double)audio.rate);
        break;
    case RUNNER_LIVE_INFO:                      /* a loop() pass went in: its notes and //show values */
        load_info(d, j->function, j->path, FALSE);
        composer_editor_playing_grew(d->editor);
        break;
    case RUNNER_LIVE_FAILED:
        j->failed = TRUE;
        composer_editor_set_busy(d->editor, NULL);
        set_status(d->w, "Run failed — see Output");
        break;
    case RUNNER_LIVE_ENDED: {
        composer_editor_set_busy(d->editor, NULL);
        const char *playing = composer_editor_playing(d->editor);
        if (playing && !strcmp(playing, j->function)) {
            composer_editor_set_playing(d->editor, NULL);
            set_status(d->w, NULL);
        } else if (!j->started && !j->failed) {
            /* it ran, and nothing came out: say so, rather than seem to do nothing */
            char *msg = g_strdup_printf("%s() made no sound (nothing played, or an empty part / sound)", j->function);
            set_status(d->w, msg);
            output_append(d->w, msg);
            output_append(d->w, "\n");
            g_free(msg);
        }
        visuals_play_stopped(vis);
        break;
    }
    }
}

static void play_built(gboolean ok, const char *log, gpointer data)
{
    Job *j = data;
    Doc *d = j->d;
    output_append(d->w, log);
    if (!ok) {
        composer_editor_set_busy(d->editor, NULL);
        set_status(d->w, "The song has errors — see Output");
        job_free(j);
        return;
    }
    char *file = g_strdup_printf("play_%s.wav", j->function);
    char *path = g_build_filename(runner_dir(d->runner), file, NULL);
    g_free(file);
    /* live: it renders while it plays, so it starts at once */
    stop_all(d->w);
    composer_editor_set_busy(d->editor, j->function);
    g_free(j->path);
    j->path = path;
    char *err = NULL;
    if (runner_live(d->runner, j->function, path, live_event, j, job_free, &err)) return;
    output_append(d->w, err);                   /* no live audio here: render, then play the file */
    g_free(err);
    runner_render(d->runner, j->function, path, play_rendered, j, job_free);
}

/* ▶ next to a function (or ▶ Run: main), played live. */
static void play_function(Doc *d, const char *name)
{
    stop_all(d->w);
    composer_editor_set_busy(d->editor, name);
    output_heading(d->w, "Running %s()", name);
    set_status(d->w, "Starting…");
    char *text = composer_editor_get_text(d->editor);
    char *label = doc_name(d);
    runner_build(d->runner, text, label, play_built, job_new(d, name, NULL), job_free);
    g_free(text); g_free(label);
}

static void on_play_clicked(ComposerEditor *ed, const char *function, gpointer data)
{
    (void)ed;
    Doc *d = data;
    const char *playing = composer_editor_playing(d->editor);
    if (playing && !strcmp(playing, function)) {        /* ■ : stop */
        stop_all(d->w);
        set_status(d->w, "Stopped");
        return;
    }
    const src_function *f = find_function(d, function);
    if (f && f->n_params > 0)
        output_heading(d->w, "%s() takes a note/chord: playing it with C4 / C major", function);
    play_function(d, function);
}

static void act_stop(GSimpleAction *a, GVariant *p, gpointer data)
{
    (void)a; (void)p;
    stop_all(data);
    set_status(data, "Stopped");
}

/* ---- compiler mode: export the whole song --------------------------- */

static void export_rendered(gboolean ok, const char *out, const char *path, gpointer data)
{
    Job *j = data;
    Doc *d = j->d;
    output_append(d->w, out);
    load_info(d, "main", path, TRUE);
    if (ok) {
        char *label = doc_name(d);
        char *msg = g_strdup_printf("Wrote %s\n(from a terminal: cm7 %s -o %s)", path, label, path);
        output_append(d->w, msg);
        set_status(d->w, "Compiled");
        g_free(msg); g_free(label);
        /* 🔨 = compile and run: play what was just written */
        char *err = NULL;
        stop_all(d->w);
        if (runner_play(d->runner, path, playback_ended, d, &err)) {
            composer_editor_set_playing(d->editor, "main");
            set_status(d->w, "Compiled · playing");
        } else {
            output_append(d->w, err);
            g_free(err);
        }
    } else {
        set_status(d->w, "Export failed — see Output");
    }
    job_free(j);
}

static void export_built(gboolean ok, const char *log, gpointer data)
{
    Job *j = data;
    output_append(j->d->w, log);
    if (!ok) {
        set_status(j->d->w, "Build failed — see Output");
        job_free(j);
        return;
    }
    set_status(j->d->w, "Rendering…");
    runner_render(j->d->runner, "main", j->path, export_rendered, j, job_free);
}

static void compile_to(Doc *d, const char *path)
{
    stop_all(d->w);
    output_heading(d->w, "Compiling to %s", path);
    set_status(d->w, "Compiling…");
    char *text = composer_editor_get_text(d->editor);
    char *label = doc_name(d);
    runner_build(d->runner, text, label, export_built, job_new(d, "main", path), job_free);
    g_free(text); g_free(label);
}

static void start_export(Doc *d, GFile *file)
{
    char *path = g_file_get_path(file);
    if (!path) return;
    g_free(d->export_path);
    d->export_path = g_strdup(path);           /* 🔨 reuses it from now on */
    compile_to(d, path);
    g_free(path);
}

static char *export_name(Doc *d)
{
    char *label = doc_name(d);
    char *dot = strrchr(label, '.');
    if (dot) *dot = '\0';
    char *name = g_strconcat(label, ".mp3", NULL);
    g_free(label);
    return name;
}

#if GTK_CHECK_VERSION(4, 10, 0)
static void export_done(GObject *src, GAsyncResult *res, gpointer data)
{
    GFile *file = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(src), res, NULL);
    if (file) { start_export(data, file); g_object_unref(file); }
}

static void show_export_dialog(Doc *d)
{
    GtkFileDialog *dlg = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dlg, "Export audio (.mp3 .wav .flac .ogg .opus .m4a)");
    char *name = export_name(d);
    gtk_file_dialog_set_initial_name(dlg, name);
    g_free(name);
    gtk_file_dialog_save(dlg, GTK_WINDOW(d->w->window), NULL, export_done, d);
    g_object_unref(dlg);
}
#else
static void export_response(GtkNativeDialog *dlg, int response, gpointer data)
{
    if (response == GTK_RESPONSE_ACCEPT) {
        GFile *file = gtk_file_chooser_get_file(GTK_FILE_CHOOSER(dlg));
        if (file) { start_export(data, file); g_object_unref(file); }
    }
    g_object_unref(dlg);
}

static void show_export_dialog(Doc *d)
{
    GtkFileChooserNative *dlg = gtk_file_chooser_native_new(
        "Export audio (.mp3 .wav .flac .ogg .opus .m4a)", GTK_WINDOW(d->w->window),
        GTK_FILE_CHOOSER_ACTION_SAVE, "_Export", "_Cancel");
    char *name = export_name(d);
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dlg), name);
    g_free(name);
    g_signal_connect(dlg, "response", G_CALLBACK(export_response), d);
    gtk_native_dialog_show(GTK_NATIVE_DIALOG(dlg));
}
#endif

static void set_mode(Window *w, RunMode mode);

/* ▶ : live mode, play main() */
static void act_run(GSimpleAction *a, GVariant *p, gpointer data)
{
    (void)a; (void)p;
    Window *w = data;
    set_mode(w, MODE_INTERPRETER);
    Doc *d = current_doc(w);
    if (!d || !find_function(d, "main")) {
        set_status(w, "No main() to run");
        return;
    }
    play_function(d, "main");
}

/* 🔨 : compiler mode, build the song to an audio file and play it */
static void act_build(GSimpleAction *a, GVariant *p, gpointer data)
{
    (void)a; (void)p;
    Window *w = data;
    set_mode(w, MODE_COMPILER);
    Doc *d = current_doc(w);
    if (!d || !find_function(d, "main")) {
        set_status(w, "No main() to compile");
        return;
    }
    if (d->export_path) compile_to(d, d->export_path);
    else                show_export_dialog(d);       /* first time: where to? */
}

static void act_export_as(GSimpleAction *a, GVariant *p, gpointer data)
{
    (void)a; (void)p;
    Window *w = data;
    set_mode(w, MODE_COMPILER);
    Doc *d = current_doc(w);
    if (d) show_export_dialog(d);
}

/* ---- live mode: keep //viz panels live ----------------------------- */

typedef struct { Doc *d; guint gen; char *function; } VizJob;

static void viz_job_free(gpointer p) { VizJob *j = p; g_free(j->function); g_free(j); }

static void render_next_viz(Doc *d, guint gen);

static void viz_rendered(gboolean ok, const char *out, const char *path, gpointer data)
{
    VizJob *j = data;
    Doc *d = j->d;
    if (j->gen == d->live_gen) {
        load_info(d, j->function, path, FALSE);
        const src_function *f = find_function(d, j->function);
        if (ok) {
            if (f && f->viz) show_render(d, j->function, path, FALSE);
        } else if (f && !f->viz && !f->midi) {
            /* rendered only for its //show lines: a silent function is fine */
        } else {
            char *first = g_strdup(out && *out ? out : "render failed");
            char *nl = strchr(first, '\n');
            if (nl) *nl = '\0';
            composer_editor_set_viz_state(d->editor, j->function, first);
            output_heading(d->w, "%s() failed:", j->function);
            output_append(d->w, out);
            g_free(first);
        }
        render_next_viz(d, j->gen);
    }
    viz_job_free(j);
}

static void render_next_viz(Doc *d, guint gen)
{
    if (gen != d->live_gen) return;
    if (!d->viz_queue->len) {                  /* all rendered: drop //show values nobody reported */
        composer_editor_shows_end(d->editor);
        return;
    }
    char *name = g_ptr_array_steal_index(d->viz_queue, 0);
    composer_editor_set_viz_state(d->editor, name, "rendering…");
    char *file = g_strdup_printf("viz_%s.wav", name);
    char *path = g_build_filename(runner_dir(d->runner), file, NULL);
    VizJob *j = g_new0(VizJob, 1);
    *j = (VizJob){ d, gen, name };
    runner_render_background(d->runner, name, path, viz_rendered, j, viz_job_free);
    g_free(file); g_free(path);
}

static void live_built(gboolean ok, const char *log, gpointer data)
{
    VizJob *j = data;
    Doc *d = j->d;
    if (j->gen == d->live_gen) {
        if (ok) {
            render_next_viz(d, j->gen);
        } else {
            output_heading(d->w, "Errors (%s)", "live");
            output_append(d->w, log);
            for (guint i = 0; i < d->viz_queue->len; i++)
                composer_editor_set_viz_state(d->editor, g_ptr_array_index(d->viz_queue, i),
                                              "errors — see Output");
            g_ptr_array_set_size(d->viz_queue, 0);
        }
    }
    viz_job_free(j);
}

static gboolean live_update(gpointer data)
{
    Doc *d = data;
    d->live_timer = 0;
    if (d->w->mode != MODE_INTERPRETER || !is_current(d)) return G_SOURCE_REMOVE;
    d->live_gen++;
    g_ptr_array_set_size(d->viz_queue, 0);
    const src_function *fn;
    int n = composer_editor_functions(d->editor, &fn);
    gboolean need_main = FALSE;
    for (int i = 0; i < n; i++) {
        gboolean panel = fn[i].viz || fn[i].midi;
        if (!panel && !fn[i].has_show) continue;
        if (!fn[i].playable) {
            if (panel) composer_editor_set_viz_state(d->editor, fn[i].name, "can't play: takes arguments other than a note/chord");
            if (fn[i].has_show) need_main = TRUE;   /* its //show lines are reached through main() */
            continue;
        }
        g_ptr_array_add(d->viz_queue, g_strdup(fn[i].name));
        if (panel) composer_editor_set_viz_state(d->editor, fn[i].name, "starting…");
    }
    if (need_main) {
        const src_function *m = find_function(d, "main");
        gboolean queued = FALSE;
        for (guint i = 0; i < d->viz_queue->len; i++) queued |= !strcmp(g_ptr_array_index(d->viz_queue, i), "main");
        if (m && m->playable && !queued) g_ptr_array_add(d->viz_queue, g_strdup("main"));
    }
    if (!d->viz_queue->len) return G_SOURCE_REMOVE;
    composer_editor_shows_begin(d->editor);
    char *text = composer_editor_get_text(d->editor);
    char *label = doc_name(d);
    VizJob *j = g_new0(VizJob, 1);
    j->d = d; j->gen = d->live_gen;
    runner_build(d->runner, text, label, live_built, j, viz_job_free);
    g_free(text); g_free(label);
    return G_SOURCE_REMOVE;
}

static void schedule_live_update(Doc *d, guint delay_ms)
{
    if (d->w->mode != MODE_INTERPRETER) return;
    if (d->live_timer) g_source_remove(d->live_timer);
    d->live_timer = g_timeout_add(delay_ms, live_update, d);
}

static void on_text_changed(GtkTextBuffer *b, gpointer data)
{
    (void)b;
    schedule_live_update(data, 900);
}

/* Visuals animate only on the visible tab, and only in live mode. */
static void update_doc_activity(Window *w)
{
    Doc *cur = current_doc(w);
    GList *all = docs(w);
    for (GList *l = all; l; l = l->next) {
        Doc *d = l->data;
        visuals_set_active(composer_editor_visuals(d->editor), d == cur && w->mode == MODE_INTERPRETER);
    }
    g_list_free(all);
}

static void set_mode(Window *w, RunMode mode)
{
    w->mode = mode;
    GList *all = docs(w);
    for (GList *l = all; l; l = l->next)
        composer_editor_set_viz_mode(((Doc *)l->data)->editor, mode == MODE_INTERPRETER);
    g_list_free(all);
    update_doc_activity(w);
    /* the button of the current mode is lit */
    if (mode == MODE_INTERPRETER) {
        gtk_widget_add_css_class(w->play_button, "composer-mode-on");
        gtk_widget_remove_css_class(w->build_button, "composer-mode-on");
        Doc *d = current_doc(w);
        if (d) schedule_live_update(d, 50);
    } else {
        gtk_widget_add_css_class(w->build_button, "composer-mode-on");
        gtk_widget_remove_css_class(w->play_button, "composer-mode-on");
    }
}

/* ------------------------------------------------------------------ */
/*  Preferences, background visuals                                    */
/* ------------------------------------------------------------------ */

static void apply_visual_settings(Window *w)
{
    Settings *s = settings_get();
    GList *all = docs(w);
    for (GList *l = all; l; l = l->next)
        visuals_configure(composer_editor_visuals(((Doc *)l->data)->editor),
                          s->bg_image, s->bg_dim, s->visualizer, s->vis_intensity);
    g_list_free(all);
    update_doc_activity(w);
}

static void prefs_changed(gpointer data)
{
    (void)data;
    for (GList *l = all_windows; l; l = l->next) apply_visual_settings(l->data);
}

static void act_prefs(GSimpleAction *a, GVariant *p, gpointer data)
{
    (void)a; (void)p;
    Window *w = data;
    prefs_show(GTK_WINDOW(w->window), prefs_changed, NULL);
}

/* ------------------------------------------------------------------ */
/*  Projects sidebar                                                   */
/* ------------------------------------------------------------------ */

static void side_open(GFile *file, gpointer data) { open_file(data, file); }

static void side_play(GFile *file, gpointer data)
{
    Window *w = data;
    Doc *d = current_doc(w);
    char *path = g_file_get_path(file);
    if (!path || !d) { g_free(path); return; }
    char *err = NULL;
    stop_all(w);
    show_render(d, NULL, path, TRUE);
    if (runner_play(d->runner, path, playback_ended, d, &err)) {
        visuals_play_started(composer_editor_visuals(d->editor));
        char *base = g_path_get_basename(path);
        char *msg = g_strdup_printf("Previewing %s", base);
        set_status(w, msg);
        g_free(msg); g_free(base);
    } else {
        set_status(w, err);
        g_free(err);
    }
    g_free(path);
}

static void side_insert(const char *text, gpointer data)
{
    Doc *d = current_doc(data);
    if (!d) return;
    gtk_text_buffer_insert_at_cursor(d->buffer, text, -1);
    gtk_widget_grab_focus(GTK_WIDGET(composer_editor_view(d->editor)));
}

static void side_project_changed(const char *dir, gpointer data)
{
    Window *w = data;
    GList *all = docs(w);
    for (GList *l = all; l; l = l->next)
        runner_set_cwd(((Doc *)l->data)->runner, dir);   /* load_sample("samples/x.wav") works */
    g_list_free(all);
    Settings *s = settings_get();
    if (g_strcmp0(s->project_dir, dir)) {
        g_free(s->project_dir);
        s->project_dir = g_strdup(dir);
        settings_save();
    }
}

/* A new project: samples/, snippets/ and a main.cm7 to start from. */
static void create_project(Window *w, const char *dir)
{
    const char *sub[] = { "samples", "snippets" };
    for (size_t i = 0; i < G_N_ELEMENTS(sub); i++) {
        char *p = g_build_filename(dir, sub[i], NULL);
        g_mkdir_with_parents(p, 0755);
        g_free(p);
    }
    char *main_file = g_build_filename(dir, "main.cm7", NULL);
    if (!g_file_test(main_file, G_FILE_TEST_EXISTS))
        g_file_set_contents(main_file, templates[0].text, -1, NULL);
    char *snippet = g_build_filename(dir, "snippets", "four_on_the_floor.cm7", NULL);
    if (!g_file_test(snippet, G_FILE_TEST_EXISTS))
        g_file_set_contents(snippet,
            "sound four_on_the_floor(void) {\n"
            "    part p = pattern(\"x...x...x...x...\", KICK);\n"
            "    part_pattern(&p, \"....x.......x...\", CLAP, 0.25b, 100);\n"
            "    part_pattern(&p, \"..x...x...x...x.\", HAT, 0.25b, 90);\n"
            "    return drum_machine(KIT_808, p);\n"
            "}\n", -1, NULL);
    sidebar_set_project(w->sidebar, dir);
    GFile *f = g_file_new_for_path(main_file);
    open_file(w, f);
    g_object_unref(f);
    g_free(main_file); g_free(snippet);
}

typedef struct { Window *w; gboolean create; } FolderJob;

static void folder_chosen(FolderJob *j, GFile *folder)
{
    char *dir = folder ? g_file_get_path(folder) : NULL;
    if (dir) {
        if (j->create) create_project(j->w, dir);
        else           sidebar_set_project(j->w->sidebar, dir);
        if (!gtk_widget_get_visible(sidebar_widget(j->w->sidebar)))
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(j->w->sidebar_toggle), TRUE);
    }
    g_free(dir);
    g_free(j);
}

#if GTK_CHECK_VERSION(4, 10, 0)
static void folder_done(GObject *src, GAsyncResult *res, gpointer data)
{
    GFile *f = gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(src), res, NULL);
    folder_chosen(data, f);
    if (f) g_object_unref(f);
}
static void choose_folder(Window *w, gboolean create)
{
    FolderJob *j = g_new0(FolderJob, 1);
    *j = (FolderJob){ w, create };
    GtkFileDialog *d = gtk_file_dialog_new();
    gtk_file_dialog_set_title(d, create ? "New project: choose or create an empty folder" : "Open a project folder");
    gtk_file_dialog_select_folder(d, GTK_WINDOW(w->window), NULL, folder_done, j);
    g_object_unref(d);
}
#else
static void folder_response(GtkNativeDialog *d, int response, gpointer data)
{
    GFile *f = response == GTK_RESPONSE_ACCEPT ? gtk_file_chooser_get_file(GTK_FILE_CHOOSER(d)) : NULL;
    folder_chosen(data, f);
    if (f) g_object_unref(f);
    g_object_unref(d);
}
static void choose_folder(Window *w, gboolean create)
{
    FolderJob *j = g_new0(FolderJob, 1);
    *j = (FolderJob){ w, create };
    GtkFileChooserNative *d = gtk_file_chooser_native_new(
        create ? "New project: choose or create an empty folder" : "Open a project folder",
        GTK_WINDOW(w->window), GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER, create ? "_Create here" : "_Open", "_Cancel");
    g_signal_connect(d, "response", G_CALLBACK(folder_response), j);
    gtk_native_dialog_show(GTK_NATIVE_DIALOG(d));
}
#endif

static void side_new_project(gpointer data)  { choose_folder(data, TRUE); }
static void side_open_project(gpointer data) { choose_folder(data, FALSE); }
static void act_new_project(GSimpleAction *a, GVariant *p, gpointer data)  { (void)a; (void)p; choose_folder(data, TRUE); }
static void act_open_project(GSimpleAction *a, GVariant *p, gpointer data) { (void)a; (void)p; choose_folder(data, FALSE); }

static void on_sidebar_toggled(GtkToggleButton *b, gpointer data)
{
    Window *w = data;
    gboolean on = gtk_toggle_button_get_active(b);
    gtk_widget_set_visible(sidebar_widget(w->sidebar), on);
    Settings *s = settings_get();
    if (s->sidebar != on) { s->sidebar = on; settings_save(); }
}

static void act_toggle_sidebar(GSimpleAction *a, GVariant *p, gpointer data)
{
    (void)a; (void)p;
    Window *w = data;
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(w->sidebar_toggle),
                                 !gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(w->sidebar_toggle)));
}

/* ------------------------------------------------------------------ */
/*  Documents (tabs)                                                   */
/* ------------------------------------------------------------------ */

static void doc_free(gpointer data)
{
    Doc *d = data;
    if (d->live_timer) g_source_remove(d->live_timer);
    g_signal_handlers_disconnect_by_data(d->buffer, d);
    runner_free(d->runner);                    /* drops its pending jobs */
    g_ptr_array_unref(d->viz_queue);
    g_free(d->export_path);
    g_clear_object(&d->file);
    g_object_unref(d->buffer);
    g_free(d);
}

static void on_tab_close_clicked(GtkButton *b, gpointer data)
{
    (void)b;
    close_doc(data);
}

/* middle-click on a tab closes it */
static void on_tab_pressed(GtkGestureClick *g, int n, double x, double y, gpointer data)
{
    (void)n; (void)x; (void)y;
    if (gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(g)) == GDK_BUTTON_MIDDLE) {
        gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
        close_doc(data);
    }
}

/* A new tab with a file, or with `text` (untitled), or empty. */
static Doc *doc_new(Window *w, GFile *file, const char *text)
{
    Doc *d = g_new0(Doc, 1);
    d->w = w;
    d->runner = runner_new();
    d->viz_queue = g_ptr_array_new_with_free_func(g_free);
    d->editor = composer_editor_new(language_get());
    d->buffer = g_object_ref(composer_editor_buffer(d->editor));
    d->page = composer_editor_widget(d->editor);
    g_object_set_data_full(G_OBJECT(d->page), "doc", d, doc_free);
    runner_set_cwd(d->runner, sidebar_project(w->sidebar));

    GtkWidget *tab = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    d->tab_label = gtk_label_new(NULL);
    GtkWidget *close = gtk_button_new_from_icon_name("window-close-symbolic");
    gtk_button_set_has_frame(GTK_BUTTON(close), FALSE);
    gtk_widget_set_focus_on_click(close, FALSE);
    gtk_widget_add_css_class(close, "composer-tab-close");
    gtk_widget_set_tooltip_text(close, "Close (Ctrl+W)");
    g_signal_connect(close, "clicked", G_CALLBACK(on_tab_close_clicked), d);
    gtk_box_append(GTK_BOX(tab), d->tab_label);
    gtk_box_append(GTK_BOX(tab), close);
    GtkGesture *mid = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(mid), GDK_BUTTON_MIDDLE);
    g_signal_connect(mid, "pressed", G_CALLBACK(on_tab_pressed), d);
    gtk_widget_add_controller(tab, GTK_EVENT_CONTROLLER(mid));

    composer_editor_set_cursor_callback(d->editor, on_cursor, d);
    composer_editor_set_play_callback(d->editor, on_play_clicked, d);
    g_signal_connect(d->buffer, "changed", G_CALLBACK(on_text_changed), d);
    g_signal_connect(d->buffer, "modified-changed", G_CALLBACK(on_modified_changed), d);

    Settings *s = settings_get();
    visuals_configure(composer_editor_visuals(d->editor), s->bg_image, s->bg_dim, s->visualizer, s->vis_intensity);
    composer_editor_set_viz_mode(d->editor, w->mode == MODE_INTERPRETER);

    int n = gtk_notebook_append_page(GTK_NOTEBOOK(w->notebook), d->page, tab);
    gtk_notebook_set_tab_reorderable(GTK_NOTEBOOK(w->notebook), d->page, TRUE);

    if (file) {
        if (!load_into(d, file)) {             /* couldn't read it: don't leave an empty tab */
            gtk_notebook_remove_page(GTK_NOTEBOOK(w->notebook), n);
            return NULL;
        }
    } else if (text) {
        composer_editor_set_text(d->editor, text);
    }
    update_tab(d);
    focus_doc(d);
    return d;
}

static void on_switch_page(GtkNotebook *nb, GtkWidget *page, guint n, gpointer data)
{
    (void)nb; (void)n;
    Window *w = data;
    if (w->destroying) return;
    Doc *d = doc_of_page(page);
    if (!d) return;
    update_doc_activity(w);
    update_title(w);
    show_cursor_position(d);
    set_status(w, NULL);
    if (w->mode == MODE_INTERPRETER) schedule_live_update(d, 50);   /* cached build: cheap */
}

/* ------------------------------------------------------------------ */
/*  Window                                                             */
/* ------------------------------------------------------------------ */

static void window_free(gpointer data)
{
    Window *w = data;
    all_windows = g_list_remove(all_windows, w);
    g_clear_object(&w->template_menu);
    g_free(w);
}

/* (GTK has already destroyed the children by now: only set the flag.) */
static void on_window_destroy(GtkWidget *win, gpointer data)
{
    (void)win;
    ((Window *)data)->destroying = TRUE;
}

static Window *window_new(GtkApplication *app)
{
    Window *w = g_new0(Window, 1);
    w->app = app;
    w->window = gtk_application_window_new(app);
    gtk_window_set_default_size(GTK_WINDOW(w->window), 1000, 720);
    g_object_set_data_full(G_OBJECT(w->window), "composer-window", w, window_free);

    static const GActionEntry actions[] = {
        { .name = "new",        .activate = act_new_tab },
        { .name = "new-window", .activate = act_new_window },
        { .name = "open",       .activate = act_open    },
        { .name = "save",       .activate = act_save    },
        { .name = "save-as",    .activate = act_save_as },
        { .name = "close-tab",  .activate = act_close_tab },
        { .name = "next-tab",   .activate = act_next_tab },
        { .name = "prev-tab",   .activate = act_prev_tab },
        { .name = "goto-tab",   .activate = act_goto_tab, .parameter_type = "i" },
        { .name = "template",   .activate = act_template, .parameter_type = "s" },
        { .name = "run",        .activate = act_run      },
        { .name = "build",      .activate = act_build    },
        { .name = "export-as",  .activate = act_export_as },
        { .name = "save-template",  .activate = act_save_template },
        { .name = "open-templates", .activate = act_open_templates },
        { .name = "stop",           .activate = act_stop     },
        { .name = "clear-output",   .activate = act_clear_output },
        { .name = "preferences",    .activate = act_prefs },
        { .name = "new-project",    .activate = act_new_project },
        { .name = "open-project",   .activate = act_open_project },
        { .name = "toggle-sidebar", .activate = act_toggle_sidebar },
    };
    all_windows = g_list_prepend(all_windows, w);
    g_action_map_add_action_entries(G_ACTION_MAP(w->window), actions, G_N_ELEMENTS(actions), w);

    /* header bar */
    GtkWidget *header = gtk_header_bar_new();
    w->title = gtk_label_new(NULL);
    gtk_widget_add_css_class(w->title, "title");
    gtk_header_bar_set_title_widget(GTK_HEADER_BAR(header), w->title);

    w->sidebar_toggle = gtk_toggle_button_new();
    gtk_button_set_icon_name(GTK_BUTTON(w->sidebar_toggle), "sidebar-show-symbolic");
    gtk_widget_set_tooltip_text(w->sidebar_toggle, "Project sidebar (F9)");
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), w->sidebar_toggle);

    GtkWidget *open = gtk_button_new_with_label("Open");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(open), "win.open");
    gtk_widget_set_tooltip_text(open, "Open (Ctrl+O)");
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), open);

    GtkWidget *newtab = gtk_button_new_from_icon_name("tab-new-symbolic");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(newtab), "win.new");
    gtk_widget_set_tooltip_text(newtab, "New tab (Ctrl+N)");
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), newtab);

    /* ▶ play live · 🔨 compile & run · ■ stop */
    GtkWidget *runbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(runbox, "linked");
    w->play_button = gtk_button_new_from_icon_name("media-playback-start-symbolic");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(w->play_button), "win.run");
    gtk_widget_set_tooltip_text(w->play_button, "Play main() live (F5): it starts at once and sounds exactly like the compiled file\n//viz panels and ▶ buttons stay live as you type");
    w->build_button = gtk_button_new_from_icon_name("composer-hammer-symbolic");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(w->build_button), "win.build");
    gtk_widget_set_tooltip_text(w->build_button, "Compile the song to an audio file and play it (Ctrl+B)\nAsks where the first time; ☰ → Export as… to change");
    gtk_box_append(GTK_BOX(runbox), w->play_button);
    gtk_box_append(GTK_BOX(runbox), w->build_button);
    GtkWidget *stop = gtk_button_new_from_icon_name("media-playback-stop-symbolic");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(stop), "win.stop");
    gtk_widget_set_tooltip_text(stop, "Stop (Shift+F5)");
    gtk_box_append(GTK_BOX(runbox), stop);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), runbox);

    GMenu *menu = g_menu_new();
    g_menu_append(menu, "New tab", "win.new");
    g_menu_append(menu, "New window", "win.new-window");
    g_menu_append(menu, "Save as…", "win.save-as");
    g_menu_append(menu, "Close tab", "win.close-tab");
    g_menu_append(menu, "Export audio as…", "win.export-as");
    g_menu_append(menu, "Clear output", "win.clear-output");
    w->template_menu = g_menu_new();
    fill_template_menu(w->template_menu);
    GMenu *tsec = g_menu_new();
    g_menu_append_submenu(tsec, "New from template", G_MENU_MODEL(w->template_menu));
    g_menu_append_section(menu, NULL, G_MENU_MODEL(tsec));
    g_object_unref(tsec);
    GMenu *proj = g_menu_new();
    g_menu_append(proj, "New project…", "win.new-project");
    g_menu_append(proj, "Open project folder…", "win.open-project");
    g_menu_append_section(menu, NULL, G_MENU_MODEL(proj));
    g_object_unref(proj);
    GMenu *prefs = g_menu_new();
    g_menu_append(prefs, "Preferences…", "win.preferences");
    g_menu_append_section(menu, NULL, G_MENU_MODEL(prefs));
    g_object_unref(prefs);
    GtkWidget *menu_btn = gtk_menu_button_new();
    gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(menu_btn), "open-menu-symbolic");
    gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(menu_btn), G_MENU_MODEL(menu));
    g_object_unref(menu);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), menu_btn);

    GtkWidget *save = gtk_button_new_with_label("Save");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(save), "win.save");
    gtk_widget_set_tooltip_text(save, "Save (Ctrl+S)");
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), save);

    gtk_window_set_titlebar(GTK_WINDOW(w->window), header);

    /* tabs + status bar */
    w->notebook = gtk_notebook_new();
    gtk_notebook_set_scrollable(GTK_NOTEBOOK(w->notebook), TRUE);
    gtk_notebook_set_show_border(GTK_NOTEBOOK(w->notebook), FALSE);
    gtk_widget_add_css_class(w->notebook, "composer-tabs");
    gtk_widget_set_vexpand(w->notebook, TRUE);

    GtkWidget *status = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
    gtk_widget_add_css_class(status, "composer-status");
    w->status_pos = gtk_label_new("Ln 1, Col 1");
    w->status_msg = gtk_label_new(NULL);
    gtk_widget_set_hexpand(w->status_msg, TRUE);
    gtk_label_set_xalign(GTK_LABEL(w->status_msg), 0);
    gtk_label_set_ellipsize(GTK_LABEL(w->status_msg), PANGO_ELLIPSIZE_END);
    GtkWidget *hint = gtk_label_new("F5 run   ·   Ctrl+Space autocomplete   ·   Ctrl+PgUp/PgDn tabs");
    gtk_box_append(GTK_BOX(status), w->status_pos);
    gtk_box_append(GTK_BOX(status), w->status_msg);
    gtk_box_append(GTK_BOX(status), hint);

    /* output panel, like an IDE's build/run console */
    w->output_view = gtk_text_view_new();
    w->output = gtk_text_view_get_buffer(GTK_TEXT_VIEW(w->output_view));
    gtk_text_view_set_editable(GTK_TEXT_VIEW(w->output_view), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(w->output_view), TRUE);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(w->output_view), 8);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(w->output_view), 4);
    gtk_widget_add_css_class(w->output_view, "composer-output");
    GtkWidget *out_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(out_scroll), w->output_view);
    gtk_widget_set_vexpand(out_scroll, TRUE);
    GtkWidget *out_title = gtk_label_new("Output");
    gtk_label_set_xalign(GTK_LABEL(out_title), 0);
    gtk_widget_add_css_class(out_title, "composer-output-title");
    GtkWidget *out_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(out_box), out_title);
    gtk_box_append(GTK_BOX(out_box), out_scroll);

    GtkWidget *paned = gtk_paned_new(GTK_ORIENTATION_VERTICAL);
    gtk_paned_set_start_child(GTK_PANED(paned), w->notebook);
    gtk_paned_set_end_child(GTK_PANED(paned), out_box);
    gtk_paned_set_resize_end_child(GTK_PANED(paned), FALSE);
    gtk_paned_set_shrink_end_child(GTK_PANED(paned), TRUE);
    gtk_paned_set_position(GTK_PANED(paned), 540);
    gtk_widget_set_vexpand(paned, TRUE);

    /* projects sidebar | (tabs / output) */
    SidebarCallbacks cb = { side_open, side_play, side_insert, side_project_changed,
                            side_new_project, side_open_project, w };
    w->sidebar = sidebar_new(&cb);
    GtkWidget *hpaned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_paned_set_start_child(GTK_PANED(hpaned), sidebar_widget(w->sidebar));
    gtk_paned_set_end_child(GTK_PANED(hpaned), paned);
    gtk_paned_set_resize_start_child(GTK_PANED(hpaned), FALSE);
    gtk_paned_set_shrink_start_child(GTK_PANED(hpaned), FALSE);
    gtk_paned_set_position(GTK_PANED(hpaned), 230);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(box), hpaned);
    gtk_box_append(GTK_BOX(box), status);
    gtk_window_set_child(GTK_WINDOW(w->window), box);

    g_signal_connect_after(w->notebook, "switch-page", G_CALLBACK(on_switch_page), w);  /* after: the page is current */
    g_signal_connect(w->sidebar_toggle, "toggled", G_CALLBACK(on_sidebar_toggled), w);
    Settings *st = settings_get();
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(w->sidebar_toggle), st->sidebar);
    gtk_widget_set_visible(sidebar_widget(w->sidebar), st->sidebar);
    sidebar_set_project(w->sidebar, st->project_dir);
    g_signal_connect(w->window, "close-request", G_CALLBACK(on_close_request), w);
    g_signal_connect(w->window, "destroy", G_CALLBACK(on_window_destroy), w);

    set_mode(w, MODE_INTERPRETER);
    gtk_window_present(GTK_WINDOW(w->window));
    return w;
}

/* ------------------------------------------------------------------ */

static void on_startup(GApplication *app, gpointer data)
{
    (void)data;
    gtk_icon_theme_add_search_path(gtk_icon_theme_get_for_display(gdk_display_get_default()),
                                   COMPOSER_ICON_DIR);        /* the hammer, the app icon */
    gtk_window_set_default_icon_name(COMPOSER_APP_ID);  /* icons/hicolor/scalable/apps/<id>.svg */
    if (!theme_apply(settings_get()->theme))       /* CSS, colours, light/dark */
        theme_apply("c-omposer-dark");

    struct { const char *action; const char *accel[3]; } accels[] = {
        { "win.new",        { "<Ctrl>n", "<Ctrl>t" } },
        { "win.new-window", { "<Ctrl><Shift>n" } },
        { "win.open",       { "<Ctrl>o" } },
        { "win.save",       { "<Ctrl>s" } },
        { "win.save-as",    { "<Ctrl><Shift>s" } },
        { "win.close-tab",  { "<Ctrl>w" } },
        { "win.next-tab",   { "<Ctrl>Page_Down", "<Ctrl>Tab" } },
        { "win.prev-tab",   { "<Ctrl>Page_Up", "<Ctrl><Shift>ISO_Left_Tab" } },
        { "win.run",        { "F5" } },
        { "win.build",      { "<Ctrl>b" } },
        { "win.stop",       { "<Shift>F5" } },
        { "win.toggle-sidebar", { "F9" } },
        { "win.preferences",    { "<Ctrl>comma" } },
    };
    for (size_t i = 0; i < G_N_ELEMENTS(accels); i++)
        gtk_application_set_accels_for_action(GTK_APPLICATION(app), accels[i].action, accels[i].accel);
    for (int i = 1; i <= 9; i++) {
        char action[32], accel[16];
        g_snprintf(action, sizeof action, "win.goto-tab(%d)", i);
        g_snprintf(accel, sizeof accel, "<Alt>%d", i);
        gtk_application_set_accels_for_action(GTK_APPLICATION(app), action, (const char *[]){ accel, NULL });
    }
}

static void on_activate(GApplication *app, gpointer data)
{
    (void)data;
    Window *w = window_new(GTK_APPLICATION(app));
    doc_new(w, NULL, templates[0].text);
}

/* Files from the command line: all in one window, one tab each. */
static void on_open(GApplication *app, GFile **files, int n, const char *hint, gpointer data)
{
    (void)hint; (void)data;
    Window *w = window_new(GTK_APPLICATION(app));
    for (int i = 0; i < n; i++)
        doc_new(w, files[i], NULL);
    if (!gtk_notebook_get_n_pages(GTK_NOTEBOOK(w->notebook)))
        doc_new(w, NULL, templates[0].text);
}

int main(int argc, char **argv)
{
    GtkApplication *app = gtk_application_new(COMPOSER_APP_ID,
                                              G_APPLICATION_HANDLES_OPEN | G_APPLICATION_NON_UNIQUE);
    g_signal_connect(app, "startup", G_CALLBACK(on_startup), NULL);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), NULL);
    g_signal_connect(app, "open", G_CALLBACK(on_open), NULL);
    int status = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return status;
}
