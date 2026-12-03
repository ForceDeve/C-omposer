/*
 * runinfo.h — reads what a render reports besides its audio: the notes
 * it played (for //midi panels) and the //show values.
 * The runner writes them as <prefix>.notes and <prefix>.show.
 */
#pragma once

#include <glib.h>
#include "editor.h"

/* Notes in a render (empty when there's nothing to read). Free with g_free.
 * *seconds is the render's musical length. Returns FALSE if there was no file. */
gboolean runinfo_notes(const char *prefix, EditorNote **notes, int *n, double *seconds);

/* //show values, lines 0-based. Free with g_free. FALSE if there was no file. */
gboolean runinfo_shows(const char *prefix, EditorShow **shows, int *n);
