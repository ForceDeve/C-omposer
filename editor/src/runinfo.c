/*
 * runinfo.c — see runinfo.h.
 */
#include "runinfo.h"
#include "music.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static char *read_file(const char *prefix, const char *ext)
{
    char *path = g_strconcat(prefix, ext, NULL), *text = NULL;
    g_file_get_contents(path, &text, NULL, NULL);
    g_free(path);
    return text;
}

gboolean runinfo_notes(const char *prefix, EditorNote **notes, int *n, double *seconds)
{
    *notes = NULL; *n = 0; *seconds = 0;
    char *text = read_file(prefix, ".notes");
    if (!text) return FALSE;
    GArray *out = g_array_new(FALSE, TRUE, sizeof(EditorNote));
    double rate = 48000;
    char **lines = g_strsplit(text, "\n", -1);
    for (char **l = lines; *l; l++) {
        unsigned a, b, c, d, e, f;
        EditorNote en = { 0 };
        if (sscanf(*l, "length %u %u", &a, &b) == 2 && b) {
            rate = b;
            *seconds = a / rate;
        } else if (sscanf(*l, "N %u %u %u %u %u %u", &a, &b, &c, &d, &e, &f) == 6) {
            en.start = a / rate;
            en.length = b / rate;
            /* any tuning, as 12-tone semitones: 69 + 12 log2(f / 440) */
            en.pitch = 69 + 12 * log2(note_freq_edo((note)c, (uint8_t)(d == 12 ? 0 : d)) / 440.0);
            en.velocity = (int)e;
            en.kind = f == 1 ? EDITOR_DRUM : f == 2 ? EDITOR_SAMPLE_NOTE : EDITOR_NOTE;
            g_array_append_val(out, en);
        } else if (sscanf(*l, "S %u %u", &a, &b) == 2) {
            en.start = a / rate;
            en.length = b / rate;
            en.kind = EDITOR_SAMPLE;
            en.velocity = 100;
            const char *name = *l;
            for (int field = 0; field < 3 && name; field++) name = strchr(name + (field ? 1 : 0), ' ');
            if (name) g_strlcpy(en.label, name + 1, sizeof en.label);
            g_array_append_val(out, en);
        }
    }
    g_strfreev(lines);
    g_free(text);
    *n = (int)out->len;
    *notes = (EditorNote *)g_array_free(out, out->len == 0);
    return TRUE;
}

gboolean runinfo_shows(const char *prefix, EditorShow **shows, int *n)
{
    *shows = NULL; *n = 0;
    char *text = read_file(prefix, ".show");
    if (!text) return FALSE;
    char *rate_text = read_file(prefix, ".notes");
    double rate = 48000;
    unsigned len, r;
    if (rate_text && sscanf(rate_text, "length %u %u", &len, &r) == 2 && r) rate = r;
    g_free(rate_text);

    GArray *out = g_array_new(FALSE, TRUE, sizeof(EditorShow));
    char **lines = g_strsplit(text, "\n", -1);
    for (char **l = lines; *l; l++) {
        char **f = g_strsplit(*l, "\t", 4);
        if (g_strv_length(f) == 4) {
            EditorShow s = { 0 };
            s.line = atoi(f[0]) - 1;
            s.at = g_ascii_strtod(f[1], NULL) / rate;
            g_strlcpy(s.name, f[2], sizeof s.name);
            g_strlcpy(s.text, f[3], sizeof s.text);
            g_array_append_val(out, s);
        }
        g_strfreev(f);
    }
    g_strfreev(lines);
    g_free(text);
    *n = (int)out->len;
    *shows = (EditorShow *)g_array_free(out, out->len == 0);
    return TRUE;
}
