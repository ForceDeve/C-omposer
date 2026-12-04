/*
 * editor.c — see editor.h.
 *
 * Every change schedules one high-priority idle "update" that runs before
 * the next frame is drawn:
 *     re-lex -> scan symbols -> re-apply tags -> brackets -> gutter -> completion
 * Re-lexing the whole buffer keeps things simple (block comments, types used
 * before their typedef, ...) and is fast enough for composition-sized files.
 */
#include "editor.h"
#include "completion.h"
#include "lexer.h"
#include "symbols.h"
#include "theme.h"

#include <math.h>
#include <string.h>

#include "source.h"
#include "sighelp.h"
#include "visuals.h"

#define VIZ_HEIGHT  92        /* inline visualiser, pixels */
#define VIZ_GAP     10
#define MAX_FUNCS   256

/* What a //viz panel shows. */
typedef struct {
    float     *lo, *hi;      /* per-column min/max of the waveform */
    int        n;
    double     seconds;
    float      peak;
    char      *state;        /* "rendering…", an error, ... or NULL */
    gint64     play_start;   /* monotonic µs, 0 = not playing */
    int        end_line;     /* line of the closing brace, -1 = not shown */
    gboolean   wave, midi;   /* which panels it has: //viz, //midi */
    EditorNote *notes;       /* //midi: what was played */
    int        n_notes;
    double     midi_seconds;
    gboolean   has_midi;     /* a render has reported its notes */
} Viz;

/* //show: the values one line reported, anchored to the line by a mark. */
typedef struct { double at; char *name, *text; } ShowVal;
typedef struct {
    GtkTextMark *mark;
    int          gen;
    char        *function;   /* the render they came from */
    GPtrArray   *vals;       /* ShowVal*, in the order they happened */
} ShowLine;
typedef struct { int line; graphene_rect_t r; } ShowPill;   /* drawn this frame (for tooltips) */
#define MAX_SHOWS 256

struct ComposerEditor {
    const Language *lang;
    char           *path;            /* the file (for #include "x.cm7" next to it), or NULL */
    GtkWidget      *scroller;
    GtkTextView    *view;
    GtkTextBuffer  *buffer;
    GtkWidget      *gutter;
    int             gutter_digits;

    GtkTextTag     *tags[TOK_COUNT];
    GtkTextTag     *bracket_tag;

    char           *text;      /* snapshot the tokens point into */
    GArray         *tokens;    /* Token */
    SymbolTable    *symbols;
    int             n_chars;   /* characters in `text` */
    /* characters edited since the last re-lex (current coordinates);
     * dirty_lo > dirty_hi = nothing, retag_all = everything */
    int             dirty_lo, dirty_hi;
    gboolean        retag_all;
    GtkTextMark    *bracket_marks[2];   /* where the bracket tag is now */

    Completion     *completion;
    guint           update_id;
    gboolean        text_dirty;
    gboolean        want_completion;
    gboolean        force_completion;

    EditorCursorCallback cursor_cb;
    gpointer             cursor_data;

    /* runnable functions, play buttons and //viz panels */
    src_function         funcs[MAX_FUNCS];
    int                  n_funcs;
    int                  icon_width;
    EditorPlayCallback   play_cb;
    gpointer             play_data;
    char                *busy_fn;       /* being built/rendered */
    char                *playing_fn;
    gboolean             viz_mode;
    GHashTable          *viz;           /* name -> Viz* */
    GtkTextTag          *panel_tags[2]; /* reserve space for 1 or 2 panels under a closing brace */
    GPtrArray           *viz_marks;     /* GtkTextMark at each line carrying a panel tag */
    GArray              *viz_counts;    /* panels on that line */
    src_show             src_shows[MAX_SHOWS];   /* the //show lines in the text */
    int                  n_src_shows;
    GPtrArray           *show_lines;    /* ShowLine* */
    int                  show_gen;
    GArray              *pills;         /* ShowPill */
    gint64               play_start;    /* when playing_fn started (µs) */
    double               play_length;   /* how long the playhead/live values need updating */
    guint                viz_layout_id;
    guint                playhead_tick;  /* redraws the view while something plays */
    GtkAdjustment       *vadj, *hadj;   /* ref'd: we disconnect from them on destroy */
    SigHelp             *sighelp;       /* parameter hints inside a call's () */
    Visuals             *visuals;       /* picture / visualizer behind the code */
};

static void schedule_viz_layout(ComposerEditor *ed);
static void viz_snapshot(ComposerEditor *ed, GtkSnapshot *snapshot);
static void editor_teardown(ComposerEditor *ed);

/* ------------------------------------------------------------------ */
/*  The text view: a GtkTextView that also draws the //viz panels in    */
/*  its above-text layer. That layer is in buffer coordinates, so the   */
/*  panels scroll and re-flow with the text by construction.            */
/* ------------------------------------------------------------------ */

typedef struct { GtkTextView parent; } ComposerTextView;
typedef struct { GtkTextViewClass parent_class; } ComposerTextViewClass;
G_DEFINE_TYPE(ComposerTextView, composer_text_view, GTK_TYPE_TEXT_VIEW)

static void composer_text_view_snapshot_layer(GtkTextView *tv, GtkTextViewLayer layer, GtkSnapshot *snapshot)
{
    GtkTextViewClass *parent = GTK_TEXT_VIEW_CLASS(composer_text_view_parent_class);
    if (parent->snapshot_layer)                    /* NULL in GTK itself */
        parent->snapshot_layer(tv, layer, snapshot);
    ComposerEditor *ed = g_object_get_data(G_OBJECT(tv), "composer-editor");
    if (ed && layer == GTK_TEXT_VIEW_LAYER_ABOVE_TEXT)
        viz_snapshot(ed, snapshot);
    if (ed && ed->visuals && layer == GTK_TEXT_VIEW_LAYER_BELOW_TEXT) {
        GdkRectangle r;
        gtk_text_view_get_visible_rect(tv, &r);
        graphene_rect_t vis = GRAPHENE_RECT_INIT(r.x, r.y, r.width, r.height);
        visuals_snapshot(ed->visuals, snapshot, &vis);
    }
}

/* Popovers parented to a widget have to be placed in its size_allocate. */
static void composer_text_view_size_allocate(GtkWidget *w, int width, int height, int baseline)
{
    GTK_WIDGET_CLASS(composer_text_view_parent_class)->size_allocate(w, width, height, baseline);
    ComposerEditor *ed = g_object_get_data(G_OBJECT(w), "composer-editor");
    if (ed && ed->sighelp) sighelp_present(ed->sighelp);
}

/* Everything attached to the view goes while the view is still alive.
 * (The parameter-hint popover in particular: GtkTextView's dispose can't
 * remove a child it didn't add itself and loops for ever warning about it.) */
static void composer_text_view_dispose(GObject *o)
{
    ComposerEditor *ed = g_object_get_data(o, "composer-editor");
    if (ed) editor_teardown(ed);
    G_OBJECT_CLASS(composer_text_view_parent_class)->dispose(o);
}

static void composer_text_view_class_init(ComposerTextViewClass *k)
{
    G_OBJECT_CLASS(k)->dispose = composer_text_view_dispose;
    GTK_TEXT_VIEW_CLASS(k)->snapshot_layer = composer_text_view_snapshot_layer;
    GTK_WIDGET_CLASS(k)->size_allocate = composer_text_view_size_allocate;
}

static void composer_text_view_init(ComposerTextView *self) { (void)self; }

/* ------------------------------------------------------------------ */
/*  Highlighting                                                        */
/* ------------------------------------------------------------------ */

/* Tags only change where tokens changed. Removing and re-applying tags
 * across the whole buffer would make GTK re-lay out every line (the theme's
 * bold/italic tags affect text size), which is what made typing slow. */
static gboolean same_span(const Token *a, const Token *b, int shift)
{
    return a->char_start + shift == b->char_start && a->char_length == b->char_length;
}

static void retag_range(ComposerEditor *ed, int from, int to)
{
    GtkTextIter a, b;
    gtk_text_buffer_get_iter_at_offset(ed->buffer, &a, from);
    gtk_text_buffer_get_iter_at_offset(ed->buffer, &b, to);
    for (int c = 0; c < TOK_COUNT; c++)
        gtk_text_buffer_remove_tag(ed->buffer, ed->tags[c], &a, &b);
}

static void tag_token(ComposerEditor *ed, const Token *t)
{
    if (t->category == TOK_PLAIN) return;
    GtkTextIter a, b;
    gtk_text_buffer_get_iter_at_offset(ed->buffer, &a, t->char_start);
    b = a;
    gtk_text_iter_forward_chars(&b, t->char_length);
    gtk_text_buffer_apply_tag(ed->buffer, ed->tags[t->category], &a, &b);
}

static void retag_token(ComposerEditor *ed, const Token *old, const Token *t)
{
    GtkTextIter a, b;
    gtk_text_buffer_get_iter_at_offset(ed->buffer, &a, t->char_start);
    b = a;
    gtk_text_iter_forward_chars(&b, t->char_length);
    if (old->category != TOK_PLAIN)
        gtk_text_buffer_remove_tag(ed->buffer, ed->tags[old->category], &a, &b);
    tag_token(ed, t);
}

static void relex(ComposerEditor *ed)
{
    GtkTextIter start, end;
    gtk_text_buffer_get_bounds(ed->buffer, &start, &end);

    GArray *old = ed->tokens;
    int old_chars = ed->n_chars;
    g_free(ed->text);
    symbols_free(ed->symbols);
    ed->text    = gtk_text_buffer_get_text(ed->buffer, &start, &end, TRUE);
    ed->n_chars = gtk_text_buffer_get_char_count(ed->buffer);
    ed->tokens  = lexer_tokenize(ed->lang, ed->text, -1);
    ed->symbols = symbols_scan_file(ed->lang, ed->text, ed->tokens, ed->path);   /* may recolour identifiers */

    const Token *n = (const Token *)ed->tokens->data;
    int nn = (int)ed->tokens->len;

    if (!old || ed->retag_all) {
        retag_range(ed, 0, ed->n_chars);
        for (int i = 0; i < nn; i++) tag_token(ed, &n[i]);
    } else {
        const Token *o = (const Token *)old->data;
        int no = (int)old->len, shift = ed->n_chars - old_chars;

        /* tokens at the same place before the edit, and after it (shifted) */
        int p = 0;
        while (p < no && p < nn && same_span(&o[p], &n[p], 0)) p++;
        int q = 0;
        while (q < no - p && q < nn - p && same_span(&o[no - 1 - q], &n[nn - 1 - q], shift)) q++;

        /* the changed stretch, widened to whatever was edited and to whole tokens */
        int lo = p > 0 ? n[p - 1].char_start + n[p - 1].char_length : 0;
        int hi = q > 0 ? n[nn - q].char_start : ed->n_chars;
        if (ed->dirty_lo <= ed->dirty_hi) { lo = MIN(lo, ed->dirty_lo); hi = MAX(hi, ed->dirty_hi); }
        lo = CLAMP(lo, 0, ed->n_chars);
        hi = CLAMP(hi, lo, ed->n_chars);
        int a = 0;
        while (a < nn && n[a].char_start + n[a].char_length <= lo) a++;
        int b = nn;
        while (b > a && n[b - 1].char_start >= hi) b--;
        if (a < nn) lo = MIN(lo, n[a].char_start);
        if (b > a)  hi = MAX(hi, n[b - 1].char_start + n[b - 1].char_length);

        if (hi > lo) retag_range(ed, lo, hi);
        for (int i = a; i < b; i++) tag_token(ed, &n[i]);

        /* same place but a new colour (e.g. a typedef appeared): just those */
        for (int i = 0; i < MIN(p, a); i++)
            if (o[i].category != n[i].category) retag_token(ed, &o[i], &n[i]);
        for (int k = 0; k < q; k++) {
            int i = nn - 1 - k;
            if (i < b) break;
            if (o[no - 1 - k].category != n[i].category) retag_token(ed, &o[no - 1 - k], &n[i]);
        }
    }
    if (old) g_array_unref(old);
    ed->dirty_lo = G_MAXINT; ed->dirty_hi = -1;
    ed->retag_all = FALSE;
}

/* Keep track of what was edited, so relex() can retag exactly that. */
static void on_insert_text(GtkTextBuffer *buf, GtkTextIter *loc, const char *text, int len, gpointer data)
{
    (void)buf;
    ComposerEditor *ed = data;
    int o = gtk_text_iter_get_offset(loc), n = (int)g_utf8_strlen(text, len);
    if (ed->dirty_lo <= ed->dirty_hi) {
        if (ed->dirty_lo > o)  ed->dirty_lo += n;
        if (ed->dirty_hi >= o) ed->dirty_hi += n;
    }
    ed->dirty_lo = MIN(ed->dirty_lo, o);
    ed->dirty_hi = MAX(ed->dirty_hi, o + n);
}

static int map_delete(int x, int a, int b) { return x <= a ? x : x >= b ? x - (b - a) : a; }

static void on_delete_range(GtkTextBuffer *buf, GtkTextIter *s, GtkTextIter *e, gpointer data)
{
    (void)buf;
    ComposerEditor *ed = data;
    int a = gtk_text_iter_get_offset(s), b = gtk_text_iter_get_offset(e);
    if (a > b) { int t = a; a = b; b = t; }
    if (ed->dirty_lo <= ed->dirty_hi) {
        ed->dirty_lo = map_delete(ed->dirty_lo, a, b);
        ed->dirty_hi = map_delete(ed->dirty_hi, a, b);
    }
    ed->dirty_lo = MIN(ed->dirty_lo, a);
    ed->dirty_hi = MAX(ed->dirty_hi, a);
}

/* ------------------------------------------------------------------ */
/*  Bracket matching                                                    */
/* ------------------------------------------------------------------ */

static int find_token_at(ComposerEditor *ed, int char_offset)
{
    const Token *t = (const Token *)ed->tokens->data;
    int lo = 0, hi = (int)ed->tokens->len - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (t[mid].char_start + t[mid].char_length <= char_offset) lo = mid + 1;
        else if (t[mid].char_start > char_offset)                 hi = mid - 1;
        else return mid;
    }
    return -1;
}

static char bracket_char(ComposerEditor *ed, int index)
{
    const Token *t = &g_array_index(ed->tokens, Token, index);
    if (t->category != TOK_PUNCTUATION || t->length != 1)
        return 0;
    char c = ed->text[t->start];
    return strchr("()[]{}", c) ? c : 0;
}

static void clear_brackets(ComposerEditor *ed)
{
    for (int k = 0; k < 2; k++) {
        GtkTextMark *m = ed->bracket_marks[k];
        if (!m || gtk_text_mark_get_deleted(m)) continue;
        GtkTextIter a, b;
        gtk_text_buffer_get_iter_at_mark(ed->buffer, &a, m);
        b = a;
        gtk_text_iter_forward_char(&b);
        gtk_text_buffer_remove_tag(ed->buffer, ed->bracket_tag, &a, &b);
        gtk_text_buffer_delete_mark(ed->buffer, m);
        ed->bracket_marks[k] = NULL;
    }
}

static void update_brackets(ComposerEditor *ed)
{
    GtkTextIter cursor;
    clear_brackets(ed);
    if (!ed->tokens)
        return;

    gtk_text_buffer_get_iter_at_mark(ed->buffer, &cursor, gtk_text_buffer_get_insert(ed->buffer));
    int off = gtk_text_iter_get_offset(&cursor);

    /* bracket right after the cursor, else right before it */
    int idx = find_token_at(ed, off);
    if (idx < 0 || !bracket_char(ed, idx))
        idx = off > 0 ? find_token_at(ed, off - 1) : -1;
    if (idx < 0 || !bracket_char(ed, idx))
        return;

    static const char *pairs = "()[]{}";
    char c = bracket_char(ed, idx);
    int p = (int)(strchr(pairs, c) - pairs);
    char open = pairs[p & ~1], close = pairs[p | 1];
    int dir = (c == open) ? 1 : -1, depth = 0, match = -1;

    for (int i = idx; i >= 0 && i < (int)ed->tokens->len; i += dir) {
        char b = bracket_char(ed, i);
        if (b == open)  depth += dir;
        if (b == close) depth -= dir;
        if (depth == 0) { match = i; break; }
    }
    if (match < 0)
        return;

    int both[2] = { idx, match };
    for (int k = 0; k < 2; k++) {
        const Token *t = &g_array_index(ed->tokens, Token, both[k]);
        GtkTextIter a, b;
        gtk_text_buffer_get_iter_at_offset(ed->buffer, &a, t->char_start);
        gtk_text_buffer_get_iter_at_offset(ed->buffer, &b, t->char_start + 1);
        gtk_text_buffer_apply_tag(ed->buffer, ed->bracket_tag, &a, &b);
        ed->bracket_marks[k] = gtk_text_buffer_create_mark(ed->buffer, NULL, &a, TRUE);
    }
}

/* ------------------------------------------------------------------ */
/*  Line-number gutter                                                  */
/* ------------------------------------------------------------------ */

static void update_gutter_width(ComposerEditor *ed)
{
    int lines = gtk_text_buffer_get_line_count(ed->buffer), digits = 1;
    while (lines >= 10) { lines /= 10; digits++; }
    digits = MAX(digits, 3);
    if (digits == ed->gutter_digits)
        return;
    ed->gutter_digits = digits;

    PangoLayout *layout = gtk_widget_create_pango_layout(GTK_WIDGET(ed->view), "0");
    int cw, ch;
    pango_layout_get_pixel_size(layout, &cw, &ch);
    g_object_unref(layout);
    ed->icon_width = 2 * cw + 6;
    gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(ed->gutter), (digits + 2) * cw + ed->icon_width);
}

static const src_function *playable_at_line(ComposerEditor *ed, int line)
{
    for (int i = 0; i < ed->n_funcs; i++)
        if (ed->funcs[i].playable && ed->funcs[i].header_line == line)
            return &ed->funcs[i];
    return NULL;
}

/* ▶ play, ■ playing (click to stop), ◌ building */
static void draw_play_icon(cairo_t *cr, double x, double y, double size, int state)
{
    if (state == 2) {                                   /* busy: three dots */
        for (int i = 0; i < 3; i++) {
            cairo_arc(cr, x + size * (0.2 + 0.3 * i), y + size / 2, size * 0.09, 0, 2 * G_PI);
            cairo_fill(cr);
        }
    } else if (state == 1) {                            /* playing: stop square */
        cairo_rectangle(cr, x + size * 0.18, y + size * 0.18, size * 0.64, size * 0.64);
        cairo_fill(cr);
    } else {                                            /* play triangle */
        cairo_move_to(cr, x + size * 0.18, y + size * 0.1);
        cairo_line_to(cr, x + size * 0.9, y + size * 0.5);
        cairo_line_to(cr, x + size * 0.18, y + size * 0.9);
        cairo_close_path(cr);
        cairo_fill(cr);
    }
}

static void draw_gutter(GtkDrawingArea *area, cairo_t *cr, int width, int height, gpointer data)
{
    (void)height;
    ComposerEditor *ed = data;
    const EditorTheme *th = theme_get();
    GdkRGBA normal, current;
    gdk_rgba_parse(&normal, th->gutter_foreground);
    gdk_rgba_parse(&current, th->gutter_current);

    GtkTextIter cursor, it;
    gtk_text_buffer_get_iter_at_mark(ed->buffer, &cursor, gtk_text_buffer_get_insert(ed->buffer));
    int cursor_line = gtk_text_iter_get_line(&cursor);

    GdkRectangle vis;
    gtk_text_view_get_visible_rect(ed->view, &vis);
    gtk_text_view_get_line_at_y(ed->view, &it, vis.y, NULL);

    PangoLayout *layout = gtk_widget_create_pango_layout(GTK_WIDGET(ed->view), NULL);
    for (;;) {
        int y, h, wy, tw, tht;
        gtk_text_view_get_line_yrange(ed->view, &it, &y, &h);
        if (y > vis.y + vis.height)
            break;
        gtk_text_view_buffer_to_window_coords(ed->view, GTK_TEXT_WINDOW_LEFT, 0, y, NULL, &wy);

        int line = gtk_text_iter_get_line(&it);
        char num[16];
        g_snprintf(num, sizeof num, "%d", line + 1);
        pango_layout_set_text(layout, num, -1);
        pango_layout_get_pixel_size(layout, &tw, &tht);

        gdk_cairo_set_source_rgba(cr, line == cursor_line ? &current : &normal);
        cairo_move_to(cr, width - tw - 8, wy);
        pango_cairo_show_layout(cr, layout);

        const src_function *f = playable_at_line(ed, line);
        if (f) {
            int state = ed->busy_fn && !strcmp(ed->busy_fn, f->name) ? 2
                      : ed->playing_fn && !strcmp(ed->playing_fn, f->name) ? 1 : 0;
            GdkRGBA play;
            gdk_rgba_parse(&play, state ? "#e5c07b" : "#7ec699");
            gdk_cairo_set_source_rgba(cr, &play);
            draw_play_icon(cr, 6, wy + (tht - tht * 0.8) / 2, tht * 0.8, state);
        }

        if (!gtk_text_iter_forward_line(&it))
            break;
    }
    g_object_unref(layout);
    (void)area;
}

/* ------------------------------------------------------------------ */
/*  The update pipeline                                                 */
/* ------------------------------------------------------------------ */

static gboolean update_idle(gpointer data)
{
    ComposerEditor *ed = data;
    ed->update_id = 0;

    if (ed->text_dirty) {
        relex(ed);
        ed->n_funcs = src_scan_functions(ed->text, ed->funcs, MAX_FUNCS);
        int had = ed->n_src_shows;
        ed->n_src_shows = src_scan_shows(ed->text, ed->src_shows, MAX_SHOWS);
        if (had || ed->n_src_shows) gtk_widget_queue_draw(GTK_WIDGET(ed->view));
        ed->text_dirty = FALSE;
        schedule_viz_layout(ed);
    }
    update_brackets(ed);
    update_gutter_width(ed);
    gtk_widget_queue_draw(ed->gutter);

    if (ed->want_completion || completion_is_visible(ed->completion))
        completion_refresh(ed->completion, ed->lang, ed->symbols, ed->force_completion);
    ed->want_completion = ed->force_completion = FALSE;

    if (ed->sighelp && gtk_widget_has_focus(GTK_WIDGET(ed->view))) {
        GtkTextIter c;
        gtk_text_buffer_get_iter_at_mark(ed->buffer, &c, gtk_text_buffer_get_insert(ed->buffer));
        sighelp_update(ed->sighelp, ed->lang, ed->text, ed->tokens, gtk_text_iter_get_offset(&c),
                       ed->funcs, ed->n_funcs, ed->symbols);
    }

    if (ed->cursor_cb) {
        GtkTextIter c;
        gtk_text_buffer_get_iter_at_mark(ed->buffer, &c, gtk_text_buffer_get_insert(ed->buffer));
        ed->cursor_cb(ed, gtk_text_iter_get_line(&c) + 1, gtk_text_iter_get_line_offset(&c) + 1, ed->cursor_data);
    }
    return G_SOURCE_REMOVE;
}

static void schedule_update(ComposerEditor *ed)
{
    if (!ed->update_id)
        ed->update_id = g_idle_add_full(G_PRIORITY_HIGH_IDLE, update_idle, ed, NULL);
}

static void on_changed(GtkTextBuffer *buf, gpointer data)
{
    (void)buf;
    ComposerEditor *ed = data;
    ed->text_dirty = TRUE;
    schedule_update(ed);
}

static void on_insert_text_after(GtkTextBuffer *buf, GtkTextIter *loc, const char *text, int len, gpointer data)
{
    (void)buf; (void)loc;
    ComposerEditor *ed = data;
    if (completion_is_inserting(ed->completion))
        return;
    /* one typed character that may start/continue a word or a member access */
    if (len == 1 && (g_ascii_isalnum(text[0]) || text[0] == '_' || text[0] == '.' || text[0] == '>'))
        ed->want_completion = TRUE;
}

static void on_mark_set(GtkTextBuffer *buf, GtkTextIter *loc, GtkTextMark *mark, gpointer data)
{
    (void)loc;
    if (mark == gtk_text_buffer_get_insert(buf))
        schedule_update(data);
}

/* ------------------------------------------------------------------ */
/*  Typing helpers: indent, pairs, backspace                            */
/* ------------------------------------------------------------------ */

static int indent_width(ComposerEditor *ed) { return MAX(1, (int)strlen(ed->lang->indent)); }

/* Leading whitespace of the cursor's line (up to the cursor). */
static char *line_indent(const GtkTextIter *at)
{
    GtkTextIter i = *at;
    gtk_text_iter_set_line_offset(&i, 0);
    GString *s = g_string_new(NULL);
    while (gtk_text_iter_compare(&i, at) < 0) {
        gunichar c = gtk_text_iter_get_char(&i);
        if (c != ' ' && c != '\t')
            break;
        g_string_append_unichar(s, c);
        gtk_text_iter_forward_char(&i);
    }
    return g_string_free(s, FALSE);
}

static gboolean only_space_before(const GtkTextIter *at)
{
    GtkTextIter i = *at;
    gtk_text_iter_set_line_offset(&i, 0);
    for (; gtk_text_iter_compare(&i, at) < 0; gtk_text_iter_forward_char(&i)) {
        gunichar c = gtk_text_iter_get_char(&i);
        if (c != ' ' && c != '\t')
            return FALSE;
    }
    return TRUE;
}

static gunichar char_before(const GtkTextIter *at)
{
    GtkTextIter i = *at;
    return gtk_text_iter_backward_char(&i) ? gtk_text_iter_get_char(&i) : 0;
}

static void get_cursor(ComposerEditor *ed, GtkTextIter *it)
{
    gtk_text_buffer_get_iter_at_mark(ed->buffer, it, gtk_text_buffer_get_insert(ed->buffer));
}

static gboolean handle_newline(ComposerEditor *ed)
{
    GtkTextBuffer *buf = ed->buffer;
    gtk_text_buffer_begin_user_action(buf);
    gtk_text_buffer_delete_selection(buf, TRUE, TRUE);

    GtkTextIter cur;
    get_cursor(ed, &cur);
    char *indent = line_indent(&cur);

    /* last non-blank character before the cursor on this line */
    GtkTextIter back = cur;
    gunichar prev = 0;
    while (!gtk_text_iter_starts_line(&back) && gtk_text_iter_backward_char(&back)) {
        gunichar c = gtk_text_iter_get_char(&back);
        if (c != ' ' && c != '\t') { prev = c; break; }
    }
    gboolean open  = ed->lang->block_open && prev == (gunichar)ed->lang->block_open;
    gboolean close = ed->lang->block_close && gtk_text_iter_get_char(&cur) == (gunichar)ed->lang->block_close;

    char *first = g_strconcat("\n", indent, open ? ed->lang->indent : "", NULL);
    gtk_text_buffer_insert(buf, &cur, first, -1);
    if (open && close) {   /* {|}  ->  {\n    |\n} */
        GtkTextMark *m = gtk_text_buffer_create_mark(buf, NULL, &cur, TRUE);
        char *second = g_strconcat("\n", indent, NULL);
        gtk_text_buffer_insert(buf, &cur, second, -1);
        gtk_text_buffer_get_iter_at_mark(buf, &cur, m);
        gtk_text_buffer_place_cursor(buf, &cur);
        gtk_text_buffer_delete_mark(buf, m);
        g_free(second);
    }
    gtk_text_buffer_end_user_action(buf);
    gtk_text_view_scroll_mark_onscreen(ed->view, gtk_text_buffer_get_insert(buf));
    g_free(first);
    g_free(indent);
    return TRUE;
}

/* Indent / dedent every line touched by the selection (or the cursor line). */
static void shift_lines(ComposerEditor *ed, gboolean dedent)
{
    GtkTextIter s, e;
    gtk_text_buffer_get_selection_bounds(ed->buffer, &s, &e);
    int first = gtk_text_iter_get_line(&s), last = gtk_text_iter_get_line(&e);
    if (last > first && gtk_text_iter_get_line_offset(&e) == 0)
        last--;

    gtk_text_buffer_begin_user_action(ed->buffer);
    for (int line = first; line <= last; line++) {
        GtkTextIter a;
        gtk_text_buffer_get_iter_at_line(ed->buffer, &a, line);
        if (!dedent) {
            gtk_text_buffer_insert(ed->buffer, &a, ed->lang->indent, -1);
            continue;
        }
        GtkTextIter b = a;
        int n = 0;
        while (n < indent_width(ed) && gtk_text_iter_get_char(&b) == ' ') { gtk_text_iter_forward_char(&b); n++; }
        if (n == 0 && gtk_text_iter_get_char(&b) == '\t')
            gtk_text_iter_forward_char(&b);
        gtk_text_buffer_delete(ed->buffer, &a, &b);
    }
    gtk_text_buffer_end_user_action(ed->buffer);
}

static gboolean handle_tab(ComposerEditor *ed, gboolean shift)
{
    GtkTextIter s, e;
    gboolean sel = gtk_text_buffer_get_selection_bounds(ed->buffer, &s, &e);
    if (shift || (sel && gtk_text_iter_get_line(&s) != gtk_text_iter_get_line(&e))) {
        shift_lines(ed, shift);
        return TRUE;
    }
    gtk_text_buffer_begin_user_action(ed->buffer);
    gtk_text_buffer_delete_selection(ed->buffer, TRUE, TRUE);
    GtkTextIter cur;
    get_cursor(ed, &cur);
    /* pad to the next indent stop */
    int w = indent_width(ed), col = gtk_text_iter_get_line_offset(&cur);
    int n = (ed->lang->indent[0] == ' ') ? w - (col % w) : 1;
    char *pad = (ed->lang->indent[0] == ' ') ? g_strnfill(n, ' ') : g_strdup(ed->lang->indent);
    gtk_text_buffer_insert(ed->buffer, &cur, pad, -1);
    g_free(pad);
    gtk_text_buffer_end_user_action(ed->buffer);
    return TRUE;
}

static const char *pair_closer(ComposerEditor *ed, gunichar open)
{
    const char *p = ed->lang->auto_pairs;
    for (; p && p[0] && p[1]; p += 2)
        if ((gunichar)p[0] == open)
            return p + 1;
    return NULL;
}

static gboolean is_closer(ComposerEditor *ed, gunichar c)
{
    const char *p = ed->lang->auto_pairs;
    for (; p && p[0] && p[1]; p += 2)
        if ((gunichar)p[1] == c)
            return TRUE;
    return FALSE;
}

static gboolean handle_backspace(ComposerEditor *ed)
{
    if (gtk_text_buffer_get_has_selection(ed->buffer))
        return FALSE;
    GtkTextIter cur;
    get_cursor(ed, &cur);
    if (gtk_text_iter_starts_line(&cur))
        return FALSE;

    /* empty pair: (|)  ->  | */
    gunichar prev = char_before(&cur), next = gtk_text_iter_get_char(&cur);
    const char *closer = pair_closer(ed, prev);
    if (closer && (gunichar)*closer == next) {
        GtkTextIter a = cur, b = cur;
        gtk_text_iter_backward_char(&a);
        gtk_text_iter_forward_char(&b);
        gtk_text_buffer_delete(ed->buffer, &a, &b);
        return TRUE;
    }

    /* in leading spaces: delete back to the previous indent stop */
    if (ed->lang->indent[0] == ' ' && prev == ' ' && only_space_before(&cur)) {
        int col = gtk_text_iter_get_line_offset(&cur), w = indent_width(ed);
        int n = col % w ? col % w : w;
        GtkTextIter a = cur;
        gtk_text_iter_backward_chars(&a, n);
        gtk_text_buffer_delete(ed->buffer, &a, &cur);
        return TRUE;
    }
    return FALSE;
}

/* Auto-closing pairs, typing over closers, dedenting '}'. */
static gboolean handle_char(ComposerEditor *ed, gunichar ch)
{
    if (ch == 0 || ch > 127)
        return FALSE;
    GtkTextBuffer *buf = ed->buffer;
    GtkTextIter cur, s, e;
    get_cursor(ed, &cur);
    gunichar next = gtk_text_iter_get_char(&cur), prev = char_before(&cur);

    /* '}' on an otherwise empty line: remove one indent level first */
    if (ed->lang->block_close && ch == (gunichar)ed->lang->block_close &&
        only_space_before(&cur) && !gtk_text_iter_starts_line(&cur) && next != ch) {
        GtkTextIter a = cur;
        int col = gtk_text_iter_get_line_offset(&cur);
        gtk_text_iter_backward_chars(&a, MIN(col, indent_width(ed)));
        gtk_text_buffer_begin_user_action(buf);
        gtk_text_buffer_delete(buf, &a, &cur);
        gtk_text_buffer_insert(buf, &cur, (char[]){ (char)ch, 0 }, 1);
        gtk_text_buffer_end_user_action(buf);
        return TRUE;
    }

    /* type over an auto-inserted closer */
    if (is_closer(ed, ch) && next == ch && !gtk_text_buffer_get_has_selection(buf)) {
        gtk_text_iter_forward_char(&cur);
        gtk_text_buffer_place_cursor(buf, &cur);
        return TRUE;
    }

    const char *closer = pair_closer(ed, ch);
    if (!closer)
        return FALSE;

    /* wrap a selection: (selected) */
    if (gtk_text_buffer_get_selection_bounds(buf, &s, &e)) {
        char *inner = gtk_text_buffer_get_text(buf, &s, &e, TRUE);
        char *wrapped = g_strdup_printf("%c%s%c", (char)ch, inner, *closer);
        gtk_text_buffer_begin_user_action(buf);
        gtk_text_buffer_delete(buf, &s, &e);
        gtk_text_buffer_insert(buf, &s, wrapped, -1);
        gtk_text_buffer_end_user_action(buf);
        g_free(inner);
        g_free(wrapped);
        return TRUE;
    }

    /* only pair when the next character is "empty-ish" */
    gboolean quote = (gunichar)*closer == ch;
    gboolean room = next == 0 || g_unichar_isspace(next) || is_closer(ed, next) || next == ';' || next == ',';
    if (!room || (quote && (g_unichar_isalnum(prev) || prev == '_')))
        return FALSE;

    char pair[3] = { (char)ch, *closer, 0 };
    gtk_text_buffer_begin_user_action(buf);
    gtk_text_buffer_insert(buf, &cur, pair, 2);
    gtk_text_iter_backward_char(&cur);
    gtk_text_buffer_place_cursor(buf, &cur);
    gtk_text_buffer_end_user_action(buf);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/*  Input                                                               */
/* ------------------------------------------------------------------ */

static gboolean on_key_pressed(GtkEventControllerKey *ctl, guint keyval, guint keycode,
                               GdkModifierType state, gpointer data)
{
    (void)ctl; (void)keycode;
    ComposerEditor *ed = data;

    if (completion_handle_key(ed->completion, keyval, state))
        return TRUE;
    if (keyval == GDK_KEY_Escape && ed->sighelp && sighelp_visible(ed->sighelp)) {
        sighelp_hide(ed->sighelp);
        return TRUE;
    }

    if ((state & GDK_CONTROL_MASK) && keyval == GDK_KEY_space) {
        ed->want_completion = ed->force_completion = TRUE;
        schedule_update(ed);
        return TRUE;
    }
    if (state & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SUPER_MASK))
        return FALSE;

    switch (keyval) {
    case GDK_KEY_Return:
    case GDK_KEY_KP_Enter:
    case GDK_KEY_ISO_Enter:    return handle_newline(ed);
    case GDK_KEY_Tab:          return handle_tab(ed, FALSE);
    case GDK_KEY_ISO_Left_Tab: return handle_tab(ed, TRUE);
    case GDK_KEY_BackSpace:    return handle_backspace(ed);
    case GDK_KEY_Escape:       return FALSE;
    default:                   return handle_char(ed, gdk_keyval_to_unicode(keyval));
    }
}

static void on_click(GtkGestureClick *g, int n, double x, double y, gpointer data)
{
    (void)n;
    ComposerEditor *ed = data;
    GtkWidget *picked = gtk_widget_pick(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g)), x, y, GTK_PICK_DEFAULT);
    if (!completion_contains(ed->completion, picked))
        completion_hide(ed->completion);
}

static void on_focus_leave(GtkEventControllerFocus *f, gpointer data)
{
    (void)f;
    ComposerEditor *ed = data;
    completion_hide(ed->completion);
    if (ed->sighelp) sighelp_hide(ed->sighelp);
}

static void on_theme_changed(gpointer data)
{
    ComposerEditor *ed = data;
    gtk_widget_queue_draw(ed->gutter);
    gtk_widget_queue_draw(GTK_WIDGET(ed->view));
}

static void on_scrolled(GtkAdjustment *adj, gpointer data)
{
    (void)adj;
    ComposerEditor *ed = data;
    gtk_widget_queue_draw(ed->gutter);
    if (ed->sighelp) sighelp_reposition(ed->sighelp);
}

/* ------------------------------------------------------------------ */
/*  Play buttons                                                        */
/* ------------------------------------------------------------------ */

static void on_gutter_click(GtkGestureClick *g, int n, double x, double y, gpointer data)
{
    (void)n;
    ComposerEditor *ed = data;
    if (x > ed->icon_width + 4) return;
    int bx, by;
    gtk_text_view_window_to_buffer_coords(ed->view, GTK_TEXT_WINDOW_LEFT, (int)x, (int)y, &bx, &by);
    GtkTextIter it;
    gtk_text_view_get_line_at_y(ed->view, &it, by, NULL);
    const src_function *f = playable_at_line(ed, gtk_text_iter_get_line(&it));
    if (f && ed->play_cb) {
        gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
        ed->play_cb(ed, f->name, ed->play_data);
    }
}

/* Hand over a ▶, plain arrow elsewhere in the margin (not the text I-beam). */
static void on_gutter_motion(GtkEventControllerMotion *m, double x, double y, gpointer data)
{
    (void)m;
    ComposerEditor *ed = data;
    gboolean over_button = FALSE;
    if (x <= ed->icon_width + 4) {
        int bx, by;
        gtk_text_view_window_to_buffer_coords(ed->view, GTK_TEXT_WINDOW_LEFT, (int)x, (int)y, &bx, &by);
        GtkTextIter it;
        gtk_text_view_get_line_at_y(ed->view, &it, by, NULL);
        over_button = playable_at_line(ed, gtk_text_iter_get_line(&it)) != NULL;
    }
    gtk_widget_set_cursor_from_name(ed->gutter, over_button ? "pointer" : "default");
}

/* ------------------------------------------------------------------ */
/*  //viz panels                                                        */
/* ------------------------------------------------------------------ */

static void viz_free(gpointer p)
{
    Viz *v = p;
    g_free(v->lo); g_free(v->hi); g_free(v->state); g_free(v->notes);
    g_free(v);
}

static void draw_viz(cairo_t *cr, int w, int h, Viz *v)
{
    GdkRGBA fg;                                   /* tints follow the theme's text colour */
    if (!gdk_rgba_parse(&fg, theme_get()->foreground)) gdk_rgba_parse(&fg, "#ffffff");
#define FG(a) cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, (a))
    /* card */
    double r = 6;
    cairo_new_sub_path(cr);
    cairo_arc(cr, w - r - 0.5, r + 0.5, r, -G_PI / 2, 0);
    cairo_arc(cr, w - r - 0.5, h - r - 0.5, r, 0, G_PI / 2);
    cairo_arc(cr, r + 0.5, h - r - 0.5, r, G_PI / 2, G_PI);
    cairo_arc(cr, r + 0.5, r + 0.5, r, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
    FG(0.05);
    cairo_fill_preserve(cr);
    FG(0.14);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);

    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *font = pango_font_description_from_string("Sans 8");
    pango_layout_set_font_description(layout, font);
    pango_font_description_free(font);

    double mid = h / 2.0 + 6, amp = (h - 26) / 2.0;
    if (v->n > 0) {
        FG(0.14);
        cairo_move_to(cr, 8, mid); cairo_line_to(cr, w - 8, mid); cairo_stroke(cr);
        double x0 = 8, ww = w - 16;
        cairo_pattern_t *grad = cairo_pattern_create_linear(0, mid - amp, 0, mid + amp);
        cairo_pattern_add_color_stop_rgba(grad, 0.0, 0.49, 0.78, 0.60, 0.95);
        cairo_pattern_add_color_stop_rgba(grad, 0.5, 0.38, 0.69, 0.94, 0.95);
        cairo_pattern_add_color_stop_rgba(grad, 1.0, 0.49, 0.78, 0.60, 0.95);
        cairo_set_source(cr, grad);
        cairo_move_to(cr, x0, mid - v->hi[0] * amp);
        for (int i = 1; i < v->n; i++) cairo_line_to(cr, x0 + ww * i / (v->n - 1), mid - v->hi[i] * amp);
        for (int i = v->n - 1; i >= 0; i--) cairo_line_to(cr, x0 + ww * i / (v->n - 1), mid - v->lo[i] * amp);
        cairo_close_path(cr);
        cairo_fill(cr);
        cairo_pattern_destroy(grad);

        if (v->play_start) {                                        /* playhead */
            double t = (g_get_monotonic_time() - v->play_start) / 1e6;
            if (t <= v->seconds) {
                double px = x0 + ww * t / v->seconds;
                cairo_set_source_rgba(cr, 0.9, 0.75, 0.48, 0.95);
                cairo_set_line_width(cr, 1.5);
                cairo_move_to(cr, px, 16); cairo_line_to(cr, px, h - 4); cairo_stroke(cr);
            }
        }
        char info[96];
        g_snprintf(info, sizeof info, "%.2f s   peak %.1f dBFS", v->seconds,
                   v->peak > 0 ? 20 * log10(v->peak) : -120.0);
        pango_layout_set_text(layout, info, -1);
        FG(0.6);
        cairo_move_to(cr, 10, 3);
        pango_cairo_show_layout(cr, layout);
    }
    if (v->state || v->n == 0) {
        pango_layout_set_text(layout, v->state ? v->state : "waiting for a render…", -1);
        int tw, th;
        pango_layout_get_pixel_size(layout, &tw, &th);
        FG(0.65);
        cairo_move_to(cr, v->n ? w - tw - 10 : (w - tw) / 2.0, v->n ? 3 : (h - th) / 2.0);
        pango_cairo_show_layout(cr, layout);
    }
    g_object_unref(layout);
#undef FG
}

/* ---- //midi: piano roll ---------------------------------------------- */

static void draw_card(cairo_t *cr, int w, int h, const GdkRGBA *fg)
{
    double r = 6;
    cairo_new_sub_path(cr);
    cairo_arc(cr, w - r - 0.5, r + 0.5, r, -G_PI / 2, 0);
    cairo_arc(cr, w - r - 0.5, h - r - 0.5, r, 0, G_PI / 2);
    cairo_arc(cr, r + 0.5, h - r - 0.5, r, G_PI / 2, G_PI);
    cairo_arc(cr, r + 0.5, r + 0.5, r, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
    cairo_set_source_rgba(cr, fg->red, fg->green, fg->blue, 0.05);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, fg->red, fg->green, fg->blue, 0.14);
    cairo_set_line_width(cr, 1);
    cairo_stroke(cr);
}

static void pitch_label(double pitch, char *buf, size_t size)
{
    static const char *pc[12] = { "C", "C#", "D", "Eb", "E", "F", "F#", "G", "Ab", "A", "Bb", "B" };
    int p = (int)floor(pitch + 0.5);
    g_snprintf(buf, size, "%s%d", pc[((p % 12) + 12) % 12], (int)floor(p / 12.0) - 1);
}

static void draw_midi(cairo_t *cr, int w, int h, Viz *v, double elapsed)
{
    GdkRGBA fg;
    if (!gdk_rgba_parse(&fg, theme_get()->foreground)) gdk_rgba_parse(&fg, "#ffffff");
    draw_card(cr, w, h, &fg);
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *font = pango_font_description_from_string("Sans 8");
    pango_layout_set_font_description(layout, font);
    pango_font_description_free(font);

    double seconds = v->midi_seconds, lo = 1e9, hi = -1e9;
    int tones = 0, drums = 0, samples = 0;
    for (int i = 0; i < v->n_notes; i++) {
        const EditorNote *n = &v->notes[i];
        seconds = MAX(seconds, n->start + n->length);
        if (n->kind == EDITOR_DRUM) drums++;
        else if (n->kind == EDITOR_SAMPLE) samples++;
        else { tones++; lo = MIN(lo, n->pitch); hi = MAX(hi, n->pitch); }
    }
    char info[160];
    if (!v->has_midi) g_snprintf(info, sizeof info, "%s", v->state ? v->state : "MIDI: waiting for a render…");
    else if (!v->n_notes) g_snprintf(info, sizeof info, "MIDI: no notes (plain audio)");
    else {
        char a[16] = "", b[16] = "";
        if (tones) { pitch_label(lo, a, sizeof a); pitch_label(hi, b, sizeof b); }
        g_snprintf(info, sizeof info, "MIDI · %d note%s%s%s%s%s%s", tones, tones == 1 ? "" : "s",
                   tones ? " · " : "", a, tones ? "–" : "", b,
                   drums ? " · drums" : "");
        if (samples) g_strlcat(info, samples == 1 ? " · 1 sample" : " · samples", sizeof info);
    }
    pango_layout_set_text(layout, info, -1);
    cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.6);
    cairo_move_to(cr, 10, 3);
    pango_cairo_show_layout(cr, layout);

    if (v->has_midi && v->n_notes && seconds > 0) {
        double x0 = 8, ww = w - 16;
        double top = 18, bottom = h - 5;
        double sample_lane = samples ? 11 : 0, drum_lane = drums ? 10 : 0;
        double ptop = top + sample_lane + (samples ? 2 : 0), pbot = bottom - drum_lane - (drums ? 2 : 0);
        if (tones) { lo = floor(lo) - 1; hi = ceil(hi) + 1; }
        double span = MAX(hi - lo, 12), row = (pbot - ptop) / span;
#define X(t) (x0 + ww * (t) / seconds)
#define Y(p) (pbot - ((p) - lo) * row)
        if (tones) {                                         /* a faint line at every C */
            cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.07);
            for (double c = ceil(lo / 12) * 12; c <= hi; c += 12) {
                cairo_rectangle(cr, x0, Y(c) - 0.5, ww, 1);
                cairo_fill(cr);
            }
        }
        PangoLayout *l2 = NULL;                      /* sample labels: one layout for them all */
        for (int i = 0; i < v->n_notes; i++) {
            const EditorNote *n = &v->notes[i];
            double x = X(n->start), wd = MAX(1.5, X(n->start + n->length) - x - 0.5);
            if (x > w || x + wd < 0) continue;              /* outside the panel */
            double a = 0.45 + 0.55 * CLAMP(n->velocity, 1, 127) / 127.0;
            switch (n->kind) {
            case EDITOR_SAMPLE:                              /* "this is a sample": a bar with its name */
                cairo_set_source_rgba(cr, 0.78, 0.47, 0.92, 0.30);
                cairo_rectangle(cr, x, top, wd, sample_lane);
                cairo_fill(cr);
                cairo_save(cr);
                cairo_rectangle(cr, x, top, wd, sample_lane);
                cairo_clip(cr);
                {
                    if (!l2) {
                        l2 = pango_cairo_create_layout(cr);
                        PangoFontDescription *f2 = pango_font_description_from_string("Sans 6.5");
                        pango_layout_set_font_description(l2, f2);
                        pango_font_description_free(f2);
                    }
                    pango_layout_set_text(l2, n->label[0] ? n->label : "sample", -1);
                    cairo_set_source_rgba(cr, 0.95, 0.85, 1.0, 0.95);
                    cairo_move_to(cr, x + 3, top - 1);
                    pango_cairo_show_layout(cr, l2);
                }
                cairo_restore(cr);
                break;
            case EDITOR_DRUM:
                cairo_set_source_rgba(cr, 0.90, 0.60, 0.30, a);
                cairo_rectangle(cr, x, bottom - drum_lane, MIN(wd, 3), drum_lane);
                cairo_fill(cr);
                break;
            default: {
                double y = Y(n->pitch), hh = CLAMP(row * 0.9, 5, 10), r = MIN(2, hh / 2);
                if (n->kind == EDITOR_SAMPLE_NOTE) cairo_set_source_rgba(cr, 0.78, 0.47, 0.92, a);
                else                               cairo_set_source_rgba(cr, 0.38, 0.69, 0.94, a);
                cairo_new_sub_path(cr);                      /* a rounded note */
                cairo_arc(cr, x + wd - r, y - hh / 2 + r, r, -G_PI / 2, 0);
                cairo_arc(cr, x + wd - r, y + hh / 2 - r, r, 0, G_PI / 2);
                cairo_arc(cr, x + r, y + hh / 2 - r, r, G_PI / 2, G_PI);
                cairo_arc(cr, x + r, y - hh / 2 + r, r, G_PI, 3 * G_PI / 2);
                cairo_close_path(cr);
                cairo_fill(cr);
            } }
        }
        if (l2) g_object_unref(l2);
        if (elapsed >= 0 && elapsed <= seconds) {             /* playhead */
            cairo_set_source_rgba(cr, 0.9, 0.75, 0.48, 0.95);
            cairo_set_line_width(cr, 1.5);
            cairo_move_to(cr, X(elapsed), top); cairo_line_to(cr, X(elapsed), bottom); cairo_stroke(cr);
        }
#undef X
#undef Y
    }
    g_object_unref(layout);
}

/* ---- //show: values at the end of their line -------------------------- */

static ShowLine *show_line_at(ComposerEditor *ed, int line)
{
    for (guint i = 0; i < ed->show_lines->len; i++) {
        ShowLine *sl = g_ptr_array_index(ed->show_lines, i);
        GtkTextIter it;
        gtk_text_buffer_get_iter_at_mark(ed->buffer, &it, sl->mark);
        if (gtk_text_iter_get_line(&it) == line) return sl;
    }
    return NULL;
}

static double play_elapsed(ComposerEditor *ed)
{
    return ed->playing_fn && ed->play_start ? (g_get_monotonic_time() - ed->play_start) / 1e6 : -1;
}

/* What one name shows: its value, the value now (when playback moves
 * through a loop), or "?" when it took several values with no timing. */
static void show_value_text(ComposerEditor *ed, ShowLine *sl, const char *name, GString *out)
{
    ShowVal *first = NULL, *now = NULL;
    int count = 0, distinct = 0;
    gboolean timed = FALSE;
    double elapsed = sl && sl->function && !g_strcmp0(sl->function, ed->playing_fn) ? play_elapsed(ed) : -1;
    for (guint i = 0; sl && i < sl->vals->len; i++) {
        ShowVal *v = g_ptr_array_index(sl->vals, i);
        if (strcmp(v->name, name)) continue;
        if (!first) { first = v; distinct = 1; }
        else {
            if (strcmp(v->text, first->text)) distinct = MAX(distinct, 2);
            if (v->at != first->at) timed = TRUE;
        }
        if (elapsed >= 0 && v->at <= elapsed + 1e-6) now = v;
        count++;
    }
    if (!first)              g_string_append_printf(out, "%s: not reached", name);
    else if (distinct == 1) {
        g_string_append_printf(out, "%s = %s", name, first->text);
        if (count > 1) g_string_append_printf(out, "  (×%d)", count);
    }
    else if (timed && now)   g_string_append_printf(out, "%s = %s  ▸", name, now->text);
    else                     g_string_append_printf(out, "%s = ?  %d values in a loop (hover to see them)", name, count);
}

static void shows_snapshot(ComposerEditor *ed, GtkSnapshot *snapshot)
{
    g_array_set_size(ed->pills, 0);
    if (!ed->n_src_shows) return;
    GdkRectangle vis;
    gtk_text_view_get_visible_rect(ed->view, &vis);
    GdkRGBA fg, warn = { 0.90, 0.75, 0.48, 1 };
    if (!gdk_rgba_parse(&fg, theme_get()->foreground)) gdk_rgba_parse(&fg, "#ffffff");
    int lines = gtk_text_buffer_get_line_count(ed->buffer);
    /* only the visible lines: asking where an off-screen line is makes GTK lay it out */
    GtkTextIter top_it, bottom_it;
    gtk_text_view_get_line_at_y(ed->view, &top_it, vis.y, NULL);
    gtk_text_view_get_line_at_y(ed->view, &bottom_it, vis.y + vis.height, NULL);
    int first = gtk_text_iter_get_line(&top_it), last = gtk_text_iter_get_line(&bottom_it);

    for (int k = 0; k < ed->n_src_shows; k++) {
        const src_show *sh = &ed->src_shows[k];
        if (sh->line >= lines || sh->line < first || sh->line > last) continue;
        GtkTextIter it;
        gtk_text_buffer_get_iter_at_line(ed->buffer, &it, sh->line);
        if (!gtk_text_iter_ends_line(&it)) gtk_text_iter_forward_to_line_end(&it);
        GdkRectangle loc;
        gtk_text_view_get_iter_location(ed->view, &it, &loc);
        if (loc.y > vis.y + vis.height || loc.y + loc.height < vis.y) continue;
        double x = loc.x + 18, avail = vis.x + vis.width - x - 10;
        if (avail < 80) continue;

        GString *text = g_string_new(NULL);
        gboolean warning = FALSE, dim = FALSE;
        ShowLine *sl = show_line_at(ed, sh->line);
        if (!sh->n_names) { g_string_append(text, "//show what? name it: //show x"); warning = TRUE; }
        else if (!sh->placeable) { g_string_append(text, "//show needs a line that ends with ; or {"); warning = TRUE; }
        else if (!sl) { g_string_append(text, ed->viz_mode ? "…" : "run ▶ to see"); dim = TRUE; }
        else for (int n = 0; n < sh->n_names; n++) {
            if (n) g_string_append(text, "     ");
            show_value_text(ed, sl, sh->names[n], text);
        }

        PangoLayout *layout = gtk_widget_create_pango_layout(GTK_WIDGET(ed->view), text->str);
        PangoFontDescription *font = pango_font_description_from_string("Sans 8.5");
        pango_layout_set_font_description(layout, font);
        pango_font_description_free(font);
        pango_layout_set_width(layout, (int)((avail - 12) * PANGO_SCALE));
        pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
        int tw, th;
        pango_layout_get_pixel_size(layout, &tw, &th);
        double ph = th + 2, py = loc.y + (loc.height - ph) / 2;
        graphene_rect_t r = GRAPHENE_RECT_INIT(x, py, tw + 12, ph);
        cairo_t *cr = gtk_snapshot_append_cairo(snapshot, &r);
        const GdkRGBA *c = warning ? &warn : &fg;
        double rad = ph / 2;
        cairo_new_sub_path(cr);
        cairo_arc(cr, x + tw + 12 - rad, py + rad, rad, -G_PI / 2, G_PI / 2);
        cairo_arc(cr, x + rad, py + rad, rad, G_PI / 2, 3 * G_PI / 2);
        cairo_close_path(cr);
        cairo_set_source_rgba(cr, c->red, c->green, c->blue, 0.10);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, c->red, c->green, c->blue, dim ? 0.45 : 0.80);
        cairo_move_to(cr, x + 6, py + 1);
        pango_cairo_show_layout(cr, layout);
        cairo_destroy(cr);
        g_object_unref(layout);
        g_string_free(text, TRUE);
        ShowPill pill = { sh->line, r };
        g_array_append_val(ed->pills, pill);
    }
}

/* Hovering a value: every value it took, and when. */
static gboolean on_query_tooltip(GtkWidget *w, int x, int y, gboolean keyboard, GtkTooltip *tip, gpointer data)
{
    (void)w;
    ComposerEditor *ed = data;
    if (keyboard) return FALSE;
    int bx, by;
    gtk_text_view_window_to_buffer_coords(ed->view, GTK_TEXT_WINDOW_WIDGET, x, y, &bx, &by);
    for (guint i = 0; i < ed->pills->len; i++) {
        ShowPill *p = &g_array_index(ed->pills, ShowPill, i);
        if (!graphene_rect_contains_point(&p->r, &GRAPHENE_POINT_INIT(bx, by))) continue;
        ShowLine *sl = show_line_at(ed, p->line);
        if (!sl || !sl->vals->len) return FALSE;
        GString *t = g_string_new(NULL);
        guint shown = MIN(sl->vals->len, 40);
        for (guint k = 0; k < shown; k++) {
            ShowVal *v = g_ptr_array_index(sl->vals, k);
            g_string_append_printf(t, "%s%s = %s   (at %.2f s)", k ? "\n" : "", v->name, v->text, v->at);
        }
        if (sl->vals->len > shown) g_string_append_printf(t, "\n… %u more", sl->vals->len - shown);
        gtk_tooltip_set_text(tip, t->str);
        g_string_free(t, TRUE);
        return TRUE;
    }
    return FALSE;
}

static void show_line_free(gpointer p)
{
    ShowLine *sl = p;
    if (!gtk_text_mark_get_deleted(sl->mark)) gtk_text_buffer_delete_mark(gtk_text_mark_get_buffer(sl->mark), sl->mark);
    g_object_unref(sl->mark);
    g_ptr_array_unref(sl->vals);
    g_free(sl->function);
    g_free(sl);
}

static void show_val_free(gpointer p)
{
    ShowVal *v = p;
    g_free(v->name); g_free(v->text); g_free(v);
}

/* ---- panels ---------------------------------------------------------- */

static int panels_of(const src_function *f) { return (f->viz ? 1 : 0) + (f->midi ? 1 : 0); }

/* Drawn on every frame from the lines' current positions: nothing to keep
 * in sync when the text scrolls or changes. */
static void viz_snapshot(ComposerEditor *ed, GtkSnapshot *snapshot)
{
    shows_snapshot(ed, snapshot);
    if (!ed->viz_mode) return;
    GdkRectangle vis;
    gtk_text_view_get_visible_rect(ed->view, &vis);
    int width = MAX(vis.width - 40, 320);
    int lines = gtk_text_buffer_get_line_count(ed->buffer);
    GHashTableIter hi;
    gpointer key, val;
    g_hash_table_iter_init(&hi, ed->viz);
    while (g_hash_table_iter_next(&hi, &key, &val)) {
        Viz *v = val;
        int panels = (v->wave ? 1 : 0) + (v->midi ? 1 : 0);
        if (v->end_line < 0 || v->end_line >= lines || !panels) continue;
        GtkTextIter it;
        int y, h;
        gtk_text_buffer_get_iter_at_line(ed->buffer, &it, v->end_line);
        gtk_text_view_get_line_yrange(ed->view, &it, &y, &h);
        int reserved = panels * (VIZ_HEIGHT + VIZ_GAP);
        if (h < reserved) continue;                  /* space not reserved (yet) */
        double elapsed = !g_strcmp0(ed->playing_fn, key) ? play_elapsed(ed) : -1;
        int top = y + h - reserved + VIZ_GAP / 2, x = vis.x + 14;
        for (int k = 0; k < 2; k++) {
            gboolean is_wave = k == 0;
            if (is_wave ? !v->wave : !v->midi) continue;
            if (top <= vis.y + vis.height && top + VIZ_HEIGHT >= vis.y) {
                graphene_rect_t rect = GRAPHENE_RECT_INIT(x, top, width, VIZ_HEIGHT);
                cairo_t *cr = gtk_snapshot_append_cairo(snapshot, &rect);
                cairo_translate(cr, x, top);
                if (is_wave) draw_viz(cr, width, VIZ_HEIGHT, v);
                else         draw_midi(cr, width, VIZ_HEIGHT, v, elapsed);
                cairo_destroy(cr);
            }
            top += VIZ_HEIGHT + VIZ_GAP;
        }
    }
}

static Viz *viz_get(ComposerEditor *ed, const char *name)
{
    Viz *v = g_hash_table_lookup(ed->viz, name);
    if (v) return v;
    v = g_new0(Viz, 1);
    v->end_line = -1;
    g_hash_table_insert(ed->viz, g_strdup(name), v);
    return v;
}

static void remove_panel_tags(ComposerEditor *ed, GtkTextIter *a, GtkTextIter *b)
{
    for (int k = 0; k < 2; k++) gtk_text_buffer_remove_tag(ed->buffer, ed->panel_tags[k], a, b);
}

/* Which functions have panels, and the space reserved under them. */
static gboolean viz_layout(gpointer data)
{
    ComposerEditor *ed = data;
    ed->viz_layout_id = 0;

    /* the lines that should carry panels, in order, and how many */
    GArray *want = g_array_new(FALSE, FALSE, sizeof(int)), *count = g_array_new(FALSE, FALSE, sizeof(int));
    if (ed->viz_mode)
        for (int i = 0; i < ed->n_funcs; i++) {
            int k = panels_of(&ed->funcs[i]);
            if (!k) continue;
            g_array_append_val(want, ed->funcs[i].end_line);
            g_array_append_val(count, k);
        }

    /* nothing moved: leave the tags alone (touching them re-lays out the text) */
    gboolean same = want->len == ed->viz_marks->len;
    for (guint i = 0; same && i < want->len; i++) {
        GtkTextIter it;
        gtk_text_buffer_get_iter_at_mark(ed->buffer, &it, g_ptr_array_index(ed->viz_marks, i));
        same = gtk_text_iter_get_line(&it) == g_array_index(want, int, i)
               && g_array_index(ed->viz_counts, int, i) == g_array_index(count, int, i);
    }
    if (!same) {
        for (guint i = 0; i < ed->viz_marks->len; i++) {
            GtkTextMark *m = g_ptr_array_index(ed->viz_marks, i);
            GtkTextIter a, b;
            gtk_text_buffer_get_iter_at_mark(ed->buffer, &a, m);
            gtk_text_iter_set_line_offset(&a, 0);
            b = a;
            if (!gtk_text_iter_ends_line(&b)) gtk_text_iter_forward_to_line_end(&b);
            remove_panel_tags(ed, &a, &b);
            gtk_text_buffer_delete_mark(ed->buffer, m);
        }
        g_ptr_array_set_size(ed->viz_marks, 0);
        g_array_set_size(ed->viz_counts, 0);
    }
    g_array_unref(want);
    g_array_unref(count);

    GHashTableIter hi;
    gpointer key, val;
    g_hash_table_iter_init(&hi, ed->viz);
    while (g_hash_table_iter_next(&hi, &key, &val))
        ((Viz *)val)->end_line = -1;

    if (ed->viz_mode) {
        for (int i = 0; i < ed->n_funcs; i++) {
            int k = panels_of(&ed->funcs[i]);
            if (!k) continue;
            Viz *v = viz_get(ed, ed->funcs[i].name);
            v->end_line = ed->funcs[i].end_line;
            v->wave = ed->funcs[i].viz;
            v->midi = ed->funcs[i].midi;
            if (same) continue;
            GtkTextIter a, b;
            gtk_text_buffer_get_iter_at_line(ed->buffer, &a, v->end_line);
            b = a;
            if (!gtk_text_iter_ends_line(&b)) gtk_text_iter_forward_to_line_end(&b);
            gtk_text_buffer_apply_tag(ed->buffer, ed->panel_tags[k - 1], &a, &b);
            g_ptr_array_add(ed->viz_marks, gtk_text_buffer_create_mark(ed->buffer, NULL, &a, TRUE));
            g_array_append_val(ed->viz_counts, k);
        }
    }
    gtk_widget_queue_draw(GTK_WIDGET(ed->view));
    return G_SOURCE_REMOVE;
}

static void on_layout_changed(GtkAdjustment *adj, gpointer data)
{
    (void)adj;
    gtk_widget_queue_draw(((ComposerEditor *)data)->gutter);
}

static void schedule_viz_layout(ComposerEditor *ed)
{
    if (!ed->viz_layout_id)
        ed->viz_layout_id = g_idle_add_full(G_PRIORITY_LOW, viz_layout, ed, NULL);
}

/* ------------------------------------------------------------------ */
/*  Lifetime                                                            */
/* ------------------------------------------------------------------ */

static void editor_free(gpointer data)
{
    ComposerEditor *ed = data;
    if (ed->update_id)
        g_source_remove(ed->update_id);
    if (ed->viz_layout_id)
        g_source_remove(ed->viz_layout_id);
    g_hash_table_unref(ed->viz);
    g_ptr_array_unref(ed->viz_marks);
    g_array_unref(ed->viz_counts);
    g_ptr_array_unref(ed->show_lines);
    g_array_unref(ed->pills);
    g_free(ed->busy_fn);
    g_free(ed->playing_fn);
    g_object_unref(ed->buffer);
    g_object_unref(ed->vadj);
    g_object_unref(ed->hadj);
    completion_free(ed->completion);
    symbols_free(ed->symbols);
    if (ed->tokens)
        g_array_unref(ed->tokens);
    g_free(ed->text);
    g_free(ed->path);
    g_free(ed);
}

static void editor_teardown(ComposerEditor *ed)
{
    g_signal_handlers_disconnect_by_data(ed->buffer, ed);
    g_signal_handlers_disconnect_by_data(ed->vadj, ed);
    g_signal_handlers_disconnect_by_data(ed->hadj, ed);
    if (ed->update_id) {
        g_source_remove(ed->update_id);
        ed->update_id = 0;
    }
    if (ed->viz_layout_id) {
        g_source_remove(ed->viz_layout_id);
        ed->viz_layout_id = 0;
    }
    if (ed->playhead_tick) {
        gtk_widget_remove_tick_callback(GTK_WIDGET(ed->view), ed->playhead_tick);
        ed->playhead_tick = 0;
    }
    theme_remove_listener(on_theme_changed, ed);
    if (ed->sighelp) { sighelp_free(ed->sighelp); ed->sighelp = NULL; }
    if (ed->visuals) { visuals_free(ed->visuals); ed->visuals = NULL; }
    g_object_set_data(G_OBJECT(ed->view), "composer-editor", NULL);
}

ComposerEditor *composer_editor_new(const Language *lang)
{
    ComposerEditor *ed = g_new0(ComposerEditor, 1);
    ed->lang = lang;

    ed->buffer = gtk_text_buffer_new(NULL);
    ed->view   = GTK_TEXT_VIEW(g_object_new(composer_text_view_get_type(), "buffer", ed->buffer, NULL));
    g_object_set_data(G_OBJECT(ed->view), "composer-editor", ed);
    /* the view owns the buffer; keep our own reference so it outlives the
     * view during teardown (we disconnect from it in on_destroy) */

    gtk_text_view_set_monospace(ed->view, TRUE);
    gtk_text_view_set_wrap_mode(ed->view, GTK_WRAP_NONE);
    gtk_text_view_set_left_margin(ed->view, 10);
    gtk_text_view_set_top_margin(ed->view, 6);
    gtk_text_view_set_bottom_margin(ed->view, 200);   /* let the last line scroll up */
    gtk_widget_add_css_class(GTK_WIDGET(ed->view), "composer-editor");

    theme_create_tags(ed->buffer, ed->tags);
    ed->bracket_tag = theme_create_bracket_tag(ed->buffer);

    ed->gutter = gtk_drawing_area_new();
    gtk_widget_add_css_class(ed->gutter, "composer-gutter");
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(ed->gutter), draw_gutter, ed, NULL);
    gtk_text_view_set_gutter(ed->view, GTK_TEXT_WINDOW_LEFT, ed->gutter);

    GtkGesture *gclick = gtk_gesture_click_new();
    g_signal_connect(gclick, "pressed", G_CALLBACK(on_gutter_click), ed);
    gtk_widget_add_controller(ed->gutter, GTK_EVENT_CONTROLLER(gclick));
    GtkEventController *gmotion = gtk_event_controller_motion_new();
    g_signal_connect(gmotion, "enter", G_CALLBACK(on_gutter_motion), ed);
    g_signal_connect(gmotion, "motion", G_CALLBACK(on_gutter_motion), ed);
    gtk_widget_add_controller(ed->gutter, gmotion);
    gtk_widget_set_cursor_from_name(ed->gutter, "default");

    ed->viz = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, viz_free);
    ed->viz_marks = g_ptr_array_new();   /* marks belong to the buffer */
    ed->dirty_lo = G_MAXINT; ed->dirty_hi = -1;
    ed->panel_tags[0] = gtk_text_buffer_create_tag(ed->buffer, "panel-space-1",
                                                   "pixels-below-lines", VIZ_HEIGHT + VIZ_GAP, NULL);
    ed->panel_tags[1] = gtk_text_buffer_create_tag(ed->buffer, "panel-space-2",
                                                   "pixels-below-lines", 2 * (VIZ_HEIGHT + VIZ_GAP), NULL);
    ed->viz_counts = g_array_new(FALSE, FALSE, sizeof(int));
    ed->show_lines = g_ptr_array_new_with_free_func(show_line_free);
    ed->pills = g_array_new(FALSE, FALSE, sizeof(ShowPill));
    gtk_widget_set_has_tooltip(GTK_WIDGET(ed->view), TRUE);
    g_signal_connect(ed->view, "query-tooltip", G_CALLBACK(on_query_tooltip), ed);

    ed->scroller = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(ed->scroller), GTK_WIDGET(ed->view));
    gtk_widget_set_vexpand(ed->scroller, TRUE);
    gtk_widget_set_hexpand(ed->scroller, TRUE);
    ed->vadj = g_object_ref(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(ed->scroller)));
    g_signal_connect(ed->vadj, "value-changed", G_CALLBACK(on_scrolled), ed);
    /* "changed" = the document height changed, i.e. lines were re-laid out */
    g_signal_connect(ed->vadj, "changed", G_CALLBACK(on_layout_changed), ed);
    ed->hadj = g_object_ref(gtk_scrolled_window_get_hadjustment(GTK_SCROLLED_WINDOW(ed->scroller)));
    g_signal_connect(ed->hadj, "value-changed", G_CALLBACK(on_scrolled), ed);

    ed->completion = completion_new(ed->view);
    ed->sighelp = sighelp_new(ed->view);
    ed->visuals = visuals_new(GTK_WIDGET(ed->view));
    theme_add_listener(on_theme_changed, ed);

    g_signal_connect(ed->buffer, "changed", G_CALLBACK(on_changed), ed);
    g_signal_connect(ed->buffer, "insert-text", G_CALLBACK(on_insert_text), ed);
    g_signal_connect(ed->buffer, "delete-range", G_CALLBACK(on_delete_range), ed);
    g_signal_connect_after(ed->buffer, "insert-text", G_CALLBACK(on_insert_text_after), ed);
    g_signal_connect(ed->buffer, "mark-set", G_CALLBACK(on_mark_set), ed);

    GtkEventController *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key_pressed), ed);
    gtk_widget_add_controller(GTK_WIDGET(ed->view), keys);

    GtkGesture *click = gtk_gesture_click_new();
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(click), GTK_PHASE_CAPTURE);
    g_signal_connect(click, "pressed", G_CALLBACK(on_click), ed);
    gtk_widget_add_controller(GTK_WIDGET(ed->view), GTK_EVENT_CONTROLLER(click));

    GtkEventController *focus = gtk_event_controller_focus_new();
    g_signal_connect(focus, "leave", G_CALLBACK(on_focus_leave), ed);
    gtk_widget_add_controller(GTK_WIDGET(ed->view), focus);

    g_object_set_data_full(G_OBJECT(ed->scroller), "composer-editor", ed, editor_free);

    ed->text_dirty = TRUE;
    schedule_update(ed);
    return ed;
}

GtkWidget     *composer_editor_widget(ComposerEditor *ed) { return ed->scroller; }
GtkTextBuffer *composer_editor_buffer(ComposerEditor *ed) { return ed->buffer; }
GtkTextView   *composer_editor_view(ComposerEditor *ed)   { return ed->view; }

void composer_editor_set_text(ComposerEditor *ed, const char *text)
{
    completion_hide(ed->completion);
    ed->retag_all = TRUE;
    gtk_text_buffer_begin_irreversible_action(ed->buffer);
    gtk_text_buffer_set_text(ed->buffer, text, -1);
    gtk_text_buffer_end_irreversible_action(ed->buffer);
    GtkTextIter start;
    gtk_text_buffer_get_start_iter(ed->buffer, &start);
    gtk_text_buffer_place_cursor(ed->buffer, &start);
    gtk_text_buffer_set_modified(ed->buffer, FALSE);
}

char *composer_editor_get_text(ComposerEditor *ed)
{
    GtkTextIter s, e;
    gtk_text_buffer_get_bounds(ed->buffer, &s, &e);
    return gtk_text_buffer_get_text(ed->buffer, &s, &e, TRUE);
}

void composer_editor_set_cursor_callback(ComposerEditor *ed, EditorCursorCallback cb, gpointer user_data)
{
    ed->cursor_cb = cb;
    ed->cursor_data = user_data;
}

/* ------------------------------------------------------------------ */
/*  Running functions                                                   */
/* ------------------------------------------------------------------ */

void composer_editor_set_play_callback(ComposerEditor *ed, EditorPlayCallback cb, gpointer user_data)
{
    ed->play_cb = cb;
    ed->play_data = user_data;
}

int composer_editor_functions(ComposerEditor *ed, const src_function **out)
{
    if (ed->text_dirty) {                      /* make sure the list is current */
        char *text = composer_editor_get_text(ed);  /* (ed->text backs the tokens: leave it) */
        ed->n_funcs = src_scan_functions(text, ed->funcs, MAX_FUNCS);
        g_free(text);
    }
    *out = ed->funcs;
    return ed->n_funcs;
}

void composer_editor_set_viz_mode(ComposerEditor *ed, gboolean on)
{
    ed->viz_mode = on;
    schedule_viz_layout(ed);
}

void composer_editor_set_busy(ComposerEditor *ed, const char *function)
{
    g_free(ed->busy_fn);
    ed->busy_fn = g_strdup(function);
    gtk_widget_queue_draw(ed->gutter);
}

void composer_editor_set_viz_state(ComposerEditor *ed, const char *function, const char *state)
{
    Viz *v = viz_get(ed, function);
    g_free(v->state);
    v->state = g_strdup(state);
    gtk_widget_queue_draw(GTK_WIDGET(ed->view));
}

void composer_editor_set_viz_audio(ComposerEditor *ed, const char *function,
                                   const float *l, const float *r, guint frames, guint rate)
{
    Viz *v = viz_get(ed, function);
    g_free(v->lo); g_free(v->hi);
    v->n = 600;
    v->lo = g_new0(float, v->n);
    v->hi = g_new0(float, v->n);
    v->peak = 0;
    v->seconds = rate ? (double)frames / rate : 0;
    for (int c = 0; c < v->n; c++) {
        guint a = (guint)((guint64)frames * c / v->n), b = (guint)((guint64)frames * (c + 1) / v->n);
        float lo = 0, hi = 0;
        for (guint i = a; i < b; i++) {
            float x = (l[i] + r[i]) * 0.5f;
            if (x < lo) lo = x;
            if (x > hi) hi = x;
            v->peak = MAX(v->peak, MAX(fabsf(l[i]), fabsf(r[i])));
        }
        v->lo[c] = lo; v->hi[c] = hi;
    }
    /* draw the shape at full height; the label shows the real level */
    float m = 0;
    for (int c = 0; c < v->n; c++) m = MAX(m, MAX(-v->lo[c], v->hi[c]));
    if (m > 1e-6f)
        for (int c = 0; c < v->n; c++) { v->lo[c] /= m; v->hi[c] /= m; }
    g_free(v->state);
    v->state = NULL;
    gtk_widget_queue_draw(GTK_WIDGET(ed->view));
}

/* Redraws while something plays: the waveform and MIDI playheads, and
 * //show values that follow the song through a loop. */
static gboolean playhead_tick(GtkWidget *w, GdkFrameClock *clock, gpointer data)
{
    (void)clock;
    ComposerEditor *ed = data;
    gtk_widget_queue_draw(w);
    if (!ed->playing_fn || play_elapsed(ed) > ed->play_length + 0.25) {
        ed->playhead_tick = 0;
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

/* How long anything moves with the playback of the playing function (its
 * waveform, its notes, //show values that follow the song), and keep the
 * view redrawing that long. */
static void playing_measure(ComposerEditor *ed)
{
    const char *function = ed->playing_fn;
    if (!function) return;
    ed->play_length = 0;
    Viz *v = g_hash_table_lookup(ed->viz, function);
    if (v && v->n) { v->play_start = ed->play_start; ed->play_length = MAX(ed->play_length, v->seconds); }
    if (v && v->has_midi && v->midi) ed->play_length = MAX(ed->play_length, v->midi_seconds);
    for (guint i = 0; i < ed->show_lines->len; i++) {
        ShowLine *sl = g_ptr_array_index(ed->show_lines, i);
        if (g_strcmp0(sl->function, function)) continue;
        for (guint k = 0; k < sl->vals->len; k++)
            ed->play_length = MAX(ed->play_length, ((ShowVal *)g_ptr_array_index(sl->vals, k))->at);
    }
    if (ed->play_length > 0 && !ed->playhead_tick)
        ed->playhead_tick = gtk_widget_add_tick_callback(GTK_WIDGET(ed->view), playhead_tick, ed, NULL);
}

void composer_editor_set_playing(ComposerEditor *ed, const char *function)
{
    if (ed->playing_fn) {                          /* stop the previous playhead */
        Viz *old = g_hash_table_lookup(ed->viz, ed->playing_fn);
        if (old) old->play_start = 0;
    }
    g_free(ed->playing_fn);
    ed->playing_fn = g_strdup(function);
    ed->play_start = function ? g_get_monotonic_time() : 0;
    ed->play_length = 0;
    playing_measure(ed);
    gtk_widget_queue_draw(GTK_WIDGET(ed->view));
    gtk_widget_queue_draw(ed->gutter);
}

void composer_editor_playing_grew(ComposerEditor *ed)
{
    playing_measure(ed);
    gtk_widget_queue_draw(GTK_WIDGET(ed->view));
}

/* Playheads go by the clock between updates; this sets them to what is
 * actually heard. Small differences are left alone so they move smoothly. */
void composer_editor_sync_playhead(ComposerEditor *ed, double seconds)
{
    if (!ed->playing_fn || !ed->play_start) return;
    gint64 start = g_get_monotonic_time() - (gint64)(seconds * G_USEC_PER_SEC);
    if (ABS(start - ed->play_start) < 15000) return;
    ed->play_start = start;
    Viz *v = g_hash_table_lookup(ed->viz, ed->playing_fn);
    if (v && v->play_start) v->play_start = start;
}

void composer_editor_set_midi(ComposerEditor *ed, const char *function, const EditorNote *notes, int n, double seconds)
{
    Viz *v = viz_get(ed, function);
    g_free(v->notes);
    v->notes = n ? g_memdup2(notes, (gsize)n * sizeof *notes) : NULL;
    v->n_notes = n;
    v->midi_seconds = seconds;
    v->has_midi = TRUE;
    gtk_widget_queue_draw(GTK_WIDGET(ed->view));
}

void composer_editor_shows_begin(ComposerEditor *ed) { ed->show_gen++; }

void composer_editor_add_shows(ComposerEditor *ed, const char *function, const EditorShow *shows, int n, gboolean replace)
{
    int lines = gtk_text_buffer_get_line_count(ed->buffer);
    GHashTable *done = g_hash_table_new(g_direct_hash, g_direct_equal);   /* lines this call refilled */
    for (int i = 0; i < n; i++) {
        int line = shows[i].line;
        if (line < 0 || line >= lines) continue;
        ShowLine *sl = show_line_at(ed, line);
        if (!g_hash_table_contains(done, GINT_TO_POINTER(line + 1))) {
            if (sl && !replace && sl->gen == ed->show_gen) continue;     /* someone reported it first */
            if (!sl) {
                sl = g_new0(ShowLine, 1);
                GtkTextIter it;
                gtk_text_buffer_get_iter_at_line(ed->buffer, &it, line);
                sl->mark = g_object_ref(gtk_text_buffer_create_mark(ed->buffer, NULL, &it, TRUE));
                sl->vals = g_ptr_array_new_with_free_func(show_val_free);
                g_ptr_array_add(ed->show_lines, sl);
            }
            g_ptr_array_set_size(sl->vals, 0);
            g_free(sl->function);
            sl->function = g_strdup(function);
            sl->gen = ed->show_gen;
            g_hash_table_add(done, GINT_TO_POINTER(line + 1));
        }
        ShowVal *v = g_new0(ShowVal, 1);
        v->at = shows[i].at;
        v->name = g_strdup(shows[i].name);
        v->text = g_strdup(shows[i].text);
        g_ptr_array_add(sl->vals, v);
    }
    g_hash_table_unref(done);
    gtk_widget_queue_draw(GTK_WIDGET(ed->view));
}

void composer_editor_shows_end(ComposerEditor *ed)
{
    for (guint i = ed->show_lines->len; i-- > 0;)
        if (((ShowLine *)g_ptr_array_index(ed->show_lines, i))->gen < ed->show_gen)
            g_ptr_array_remove_index(ed->show_lines, i);
    gtk_widget_queue_draw(GTK_WIDGET(ed->view));
}

const char *composer_editor_playing(ComposerEditor *ed) { return ed->playing_fn; }

Visuals *composer_editor_visuals(ComposerEditor *ed) { return ed->visuals; }

struct Completion *composer_editor_completion(ComposerEditor *ed) { return ed->completion; }

void composer_editor_set_path(ComposerEditor *ed, const char *path)
{
    if (!g_strcmp0(ed->path, path)) return;
    g_free(ed->path);
    ed->path = g_strdup(path);
    relex(ed);                      /* what its includes declare may differ now */
}
