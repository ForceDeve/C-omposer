/*
 * editor.h — the code editor widget: GtkTextView + syntax highlighting,
 * line-number gutter, autocompletion, auto-indent, auto-closed brackets and
 * bracket matching.
 */
#pragma once

#include <gtk/gtk.h>
#include "language.h"
#include "source.h"
#include "visuals.h"

typedef struct ComposerEditor ComposerEditor;

typedef void (*EditorCursorCallback)(ComposerEditor *editor, int line, int column, gpointer user_data);
/* A ▶ in the margin was clicked. */
typedef void (*EditorPlayCallback)(ComposerEditor *editor, const char *function, gpointer user_data);

/* The editor is freed automatically when its widget is destroyed. */
ComposerEditor *composer_editor_new(const Language *lang);
GtkWidget      *composer_editor_widget(ComposerEditor *editor);
GtkTextBuffer  *composer_editor_buffer(ComposerEditor *editor);
GtkTextView    *composer_editor_view(ComposerEditor *editor);

/* Replaces the whole text (not undoable, clears the modified flag). */
void            composer_editor_set_text(ComposerEditor *editor, const char *text);
char           *composer_editor_get_text(ComposerEditor *editor);

void            composer_editor_set_cursor_callback(ComposerEditor *editor, EditorCursorCallback cb, gpointer user_data);

/* --- running code ------------------------------------------------ */

void composer_editor_set_play_callback(ComposerEditor *editor, EditorPlayCallback cb, gpointer user_data);
/* The functions in the document (up to date). */
int  composer_editor_functions(ComposerEditor *editor, const src_function **out);
/* Live mode: show //viz panels under functions marked with it. */
void composer_editor_set_viz_mode(ComposerEditor *editor, gboolean on);
/* Gutter state: which function is being built/rendered or is playing. */
void composer_editor_set_busy(ComposerEditor *editor, const char *function);
void composer_editor_set_playing(ComposerEditor *editor, const char *function);
/* Live play: more of the song is known (a loop() pass went in): playheads go further. */
void composer_editor_playing_grew(ComposerEditor *editor);
/* Live play: the playheads follow what is actually heard (seconds since it started). */
void composer_editor_sync_playhead(ComposerEditor *editor, double seconds);
const char *composer_editor_playing(ComposerEditor *editor);   /* NULL if nothing */
/* Panel contents for a //viz function. */
void composer_editor_set_viz_state(ComposerEditor *editor, const char *function, const char *state);
void composer_editor_set_viz_audio(ComposerEditor *editor, const char *function,
                                   const float *l, const float *r, guint frames, guint rate);

/* --- //midi: a piano roll of what a function played ----------------- */

typedef enum { EDITOR_NOTE, EDITOR_DRUM, EDITOR_SAMPLE_NOTE, EDITOR_SAMPLE } EditorNoteKind;
typedef struct {
    double start, length;   /* seconds                                              */
    double pitch;           /* 12-tone semitones, MIDI-style (fractional in other EDOs) */
    int    velocity, kind;  /* EditorNoteKind                                       */
    char   label[20];       /* EDITOR_SAMPLE: file name                             */
} EditorNote;
void composer_editor_set_midi(ComposerEditor *editor, const char *function,
                              const EditorNote *notes, int n, double seconds);

/* --- //show: values next to the lines that asked for them ------------- */

typedef struct { int line; double at; char name[64]; char text[512]; } EditorShow;  /* line 0-based, at in s */
/* A live update starts a generation; lines it doesn't report are dropped at its end. */
void composer_editor_shows_begin(ComposerEditor *editor);
/* Values from one render of `function`. replace = FALSE: within a generation the
 * first render to report a line keeps it (a helper shown from two functions). */
void composer_editor_add_shows(ComposerEditor *editor, const char *function,
                               const EditorShow *shows, int n, gboolean replace);
void composer_editor_shows_end(ComposerEditor *editor);

/* The autocompletion popup (tests look at what it offers). */
struct Completion *composer_editor_completion(ComposerEditor *editor);
/* The file being edited (NULL: not saved yet): #include "x.cm7" is looked up next to it. */
void composer_editor_set_path(ComposerEditor *editor, const char *path);

/* What's drawn behind the code (live mode). */
Visuals *composer_editor_visuals(ComposerEditor *editor);
