/*
 * source.c — scanning, translating and building song source (see source.h).
 */
#define _POSIX_C_SOURCE 200809L
#include "source.h"

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef CM7_INCLUDE_DIR
#define CM7_INCLUDE_DIR "."
#endif
#ifndef CM7_LIB_FILE
#define CM7_LIB_FILE "liblang_music.a"
#endif

/* ------------------------------------------------------------------ */
/*  Growable string                                                    */
/* ------------------------------------------------------------------ */

typedef struct { char *s; size_t len, cap; } str;

static void str_putn(str *b, const char *p, size_t n)
{
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (b->len + n + 1 > cap) cap *= 2;
        char *s = realloc(b->s, cap);
        if (!s) return;
        b->s = s; b->cap = cap;
    }
    memcpy(b->s + b->len, p, n);
    b->len += n;
    b->s[b->len] = '\0';
}
static void str_put(str *b, const char *p) { str_putn(b, p, strlen(p)); }
static void str_printf(str *b, const char *fmt, ...)
{
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n > 0) str_putn(b, tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1);
}
static char *str_take(str *b) { if (!b->s) { char *e = malloc(1); if (e) *e = 0; return e; } return b->s; }

static bool ident_start(int c) { return isalpha(c) || c == '_'; }
static bool ident_char(int c)  { return isalnum(c) || c == '_'; }

/* Skip a comment or string/char literal starting at p; returns the end, or
 * p itself if there is none. Counts newlines into *line. */
static const char *skip_inert(const char *p, int *line)
{
    if (p[0] == '/' && p[1] == '/') {
        while (*p && *p != '\n') p++;
        return p;
    }
    if (p[0] == '/' && p[1] == '*') {
        p += 2;
        while (*p && !(p[0] == '*' && p[1] == '/')) { if (*p == '\n') (*line)++; p++; }
        return *p ? p + 2 : p;
    }
    if (*p == '"' || *p == '\'') {
        char q = *p++;
        while (*p && *p != q && *p != '\n') { if (*p == '\\' && p[1]) p++; p++; }
        return *p == q ? p + 1 : p;
    }
    return p;
}

/* ------------------------------------------------------------------ */
/*  Translation                                                        */
/* ------------------------------------------------------------------ */

/* A note literal at p (letter, up to 2 accidentals, optional '-', one
 * octave digit, then a non-identifier char). Returns its length or 0. */
static int note_literal(const char *p, int *midi)
{
    static const int pc_of[7] = { 9, 11, 0, 2, 4, 5, 7 };    /* A..G */
    if (*p < 'A' || *p > 'G') return 0;
    int pc = pc_of[*p - 'A'], i = 1;
    for (int a = 0; a < 2 && (p[i] == '#' || p[i] == 'b'); a++, i++)
        pc += p[i] == '#' ? 1 : -1;
    bool neg = false;
    if (p[i] == '-') { neg = true; i++; }
    if (!isdigit((unsigned char)p[i])) return 0;
    int octave = p[i] - '0';
    i++;
    if (ident_char((unsigned char)p[i])) return 0;
    if (neg) octave = -octave;
    *midi = (octave + 1) * 12 + pc;
    return i;
}

/* ------------------------------------------------------------------ */
/*  //show                                                             */
/* ------------------------------------------------------------------ */

/* The "//" of a line's comment, skipping strings and block comments. */
static const char *line_comment(const char *p, const char *end)
{
    while (p < end) {
        if (p[0] == '/' && p[1] == '/') return p;
        if (p[0] == '/' && p[1] == '*') {
            const char *c = strstr(p + 2, "*/");
            if (!c || c >= end) return NULL;
            p = c + 2;
            continue;
        }
        if (*p == '"' || *p == '\'') {
            char q = *p++;
            while (p < end && *p != q) { if (*p == '\\' && p + 1 < end) p++; p++; }
            if (p < end) p++;
            continue;
        }
        p++;
    }
    return NULL;
}

static bool is_word_at(const char *p, const char *word, const char *line)
{
    size_t n = strlen(word);
    return !strncmp(p, word, n) && !ident_char((unsigned char)p[n])
           && (p == line || !ident_char((unsigned char)p[-1]));
}

/* The base variable of the lvalue ending just before `end` (c in c.notes[1]). */
static bool lvalue_base(const char *line, const char *end, char *out, size_t size)
{
    const char *p = end;
    for (;;) {
        while (p > line && isspace((unsigned char)p[-1])) p--;
        if (p > line && p[-1] == ']') {                     /* [index] */
            int d = 0;
            while (p > line) {
                p--;
                if (*p == ']') d++;
                if (*p == '[' && --d == 0) break;
            }
            continue;
        }
        const char *e = p;
        while (p > line && ident_char((unsigned char)p[-1])) p--;
        if (p == e || !ident_start((unsigned char)*p)) return false;
        const char *b = p;
        while (b > line && isspace((unsigned char)b[-1])) b--;
        if (b > line && b[-1] == '.') { p = b - 1; continue; }
        if (b > line + 1 && b[-1] == '>' && b[-2] == '-') { p = b - 2; continue; }
        snprintf(out, size, "%.*s", (int)(e - p), p);
        return true;
    }
}

/* What a //show line shows and where the recording call goes (NULL: nowhere). */
static bool show_line(const char *line, const char *end, src_show *sh, const char **place)
{
    const char *c = line_comment(line, end);
    if (!c) return false;
    const char *w = c + 2;
    while (w < end && (*w == ' ' || *w == '\t')) w++;
    if (strncmp(w, "show", 4) || ident_char((unsigned char)w[4])) return false;
    w += 4;
    sh->n_names = 0;
    *place = NULL;

    /* names written after it */
    while (w < end && sh->n_names < SRC_SHOW_NAMES) {
        while (w < end && (*w == ' ' || *w == ',' || *w == '\t' || *w == '\r')) w++;
        const char *s = w;
        while (w < end && (ident_char((unsigned char)*w) || *w == '.' || *w == '[' || *w == ']'
                           || (*w == '-' && w[1] == '>') || (*w == '>' && w > s && w[-1] == '-'))) w++;
        if (w == s) break;
        if (ident_start((unsigned char)*s) && w - s < 64) {
            snprintf(sh->names[sh->n_names], 64, "%.*s", (int)(w - s), s);
            sh->n_names++;
        }
    }

    /* the code part: where can the call go? */
    const char *code = line, *last = c;
    while (code < c && isspace((unsigned char)*code)) code++;
    while (last > code && isspace((unsigned char)last[-1])) last--;
    bool returns = is_word_at(code, "return", line);
    sh->placeable = last > code && (last[-1] == ';' || last[-1] == '{');
    if (returns) *place = code;                         /* before the return */
    else if (sh->placeable) *place = last;              /* after ; or { */
    if (sh->n_names) return true;

    /* nothing named: the variable the line declares or changes */
    char name[64];
    if (returns) {                                      /* return x; */
        const char *v = code + 6;
        while (v < last && isspace((unsigned char)*v)) v++;
        const char *e = v;
        while (e < last && ident_char((unsigned char)*e)) e++;
        const char *after = e;
        while (after < last && isspace((unsigned char)*after)) after++;
        if (e > v && ident_start((unsigned char)*v) && after < last && *after == ';' && e - v < 64) {
            snprintf(sh->names[0], 64, "%.*s", (int)(e - v), v);
            sh->n_names = 1;
        }
        return true;
    }
    for (const char *q = code; q < last; q++) {         /* first assignment: x = / x += */
        if (*q == '"' || *q == '\'') {
            char qq = *q++;
            while (q < last && *q != qq) { if (*q == '\\') q++; q++; }
            continue;
        }
        if (*q != '=' || q[1] == '=') continue;
        if (q > code && strchr("=!<>", q[-1]) && !(q - 1 > code && q[-2] == q[-1])) continue;
        const char *e = q;
        if (e > code && strchr("+-*/%&|^<>", e[-1])) e--;
        if (e > code && (e[-1] == '<' || e[-1] == '>')) e--;   /* <<= >>= */
        if (lvalue_base(code, e, name, sizeof name)) {
            snprintf(sh->names[0], 64, "%s", name);
            sh->n_names = 1;
        }
        return true;
    }
    for (const char *q = code; q + 1 < last; q++) {     /* x++  ++x  x-- */
        if ((q[0] == '+' && q[1] == '+') || (q[0] == '-' && q[1] == '-')) {
            if (lvalue_base(code, q, name, sizeof name)) { snprintf(sh->names[0], 64, "%s", name); sh->n_names = 1; return true; }
            const char *v = q + 2, *e;
            while (v < last && isspace((unsigned char)*v)) v++;
            for (e = v; e < last && ident_char((unsigned char)*e); e++) {}
            if (e > v && ident_start((unsigned char)*v) && e - v < 64) {
                snprintf(sh->names[0], 64, "%.*s", (int)(e - v), v);
                sh->n_names = 1;
            }
            return true;
        }
    }
    for (const char *q = code; q + 1 < last; q++) {     /* f(&x): x changes */
        if (*q == '&' && q[1] != '&' && (q == code || q[-1] != '&')) {
            const char *v = q + 1, *e;
            while (v < last && isspace((unsigned char)*v)) v++;
            for (e = v; e < last && ident_char((unsigned char)*e); e++) {}
            if (e > v && ident_start((unsigned char)*v) && e - v < 64) {
                snprintf(sh->names[0], 64, "%.*s", (int)(e - v), v);
                sh->n_names = 1;
                return true;
            }
        }
    }
    if (last > code && last[-1] == ';' && lvalue_base(code, last - 1, name, sizeof name)) {
        /* "chord c;" — a declaration: the name after a type */
        const char *e = last - 1;
        while (e > code && isspace((unsigned char)e[-1])) e--;
        const char *v = e;
        while (v > code && ident_char((unsigned char)v[-1])) v--;
        const char *b = v;
        while (b > code && (isspace((unsigned char)b[-1]) || b[-1] == '*')) b--;
        if (b > code && ident_char((unsigned char)b[-1])) {
            snprintf(sh->names[0], 64, "%s", name);
            sh->n_names = 1;
        }
    }
    return true;
}

int src_scan_shows(const char *text, src_show *out, int max)
{
    int n = 0, line = 0;
    for (const char *p = text; *p && n < max; line++) {
        const char *e = strchr(p, '\n');
        if (!e) e = p + strlen(p);
        const char *place;
        src_show sh = { .line = line };
        if (show_line(p, e, &sh, &place)) out[n++] = sh;
        p = *e ? e + 1 : e;
    }
    return n;
}

char *src_translate(const char *text)
{
    str out = { 0 };
    const char *p = text;
    int line = 0;
    bool line_start = true;
    char prev = 0;                         /* last non-space char written */

    const char *show_at = NULL;            /* where this line's //show call goes */
    src_show show = { 0 };

    while (*p) {
        if (line_start) {
            const char *e = strchr(p, '\n');
            if (!e) e = p + strlen(p);
            show_at = NULL;
            if (!show_line(p, e, &show, &show_at) || !show.n_names) show_at = NULL;
        }
        if (p == show_at) {
            for (int k = 0; k < show.n_names; k++)
                str_printf(&out, " cm7_show_(%d, \"%s\", (%s));", line + 1, show.names[k], show.names[k]);
            str_put(&out, " ");
            show_at = NULL;
        }
        /* #include lines stay as they are */
        if (line_start) {
            const char *q = p;
            while (*q == ' ' || *q == '\t') q++;
            if (*q == '#') {
                const char *d = q + 1;
                while (*d == ' ' || *d == '\t') d++;
                if (!strncmp(d, "include", 7)) {
                    const char *e = strchr(p, '\n');
                    size_t n = e ? (size_t)(e - p) : strlen(p);
                    str_putn(&out, p, n);
                    p += n;
                    continue;
                }
            }
        }
        line_start = false;

        const char *e = skip_inert(p, &line);
        if (e != p) { str_putn(&out, p, (size_t)(e - p)); p = e; prev = 'x'; continue; }

        if (*p == '\n') { str_putn(&out, p, 1); p++; line++; line_start = true; continue; }

        /* identifiers (and note literals) */
        if (ident_start((unsigned char)*p)) {
            int midi, n = 0;
            bool member = prev == '.' || prev == '>';
            if (!member && (n = note_literal(p, &midi)) > 0) {
                str_printf(&out, "%d", midi);
                p += n;
            } else {
                const char *s = p;
                while (ident_char((unsigned char)*p)) p++;
                /* a note literal containing '#' isn't an identifier: F#3 */
                str_putn(&out, s, (size_t)(p - s));
            }
            prev = 'x';
            continue;
        }

        /* numbers, with an optional unit */
        if (isdigit((unsigned char)*p) || (*p == '.' && isdigit((unsigned char)p[1]))) {
            const char *s = p;
            if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
                p += 2;
                while (isxdigit((unsigned char)*p)) p++;
            } else {
                while (isdigit((unsigned char)*p) || *p == '.') p++;
                if ((*p == 'e' || *p == 'E') && (isdigit((unsigned char)p[1]) ||
                    ((p[1] == '-' || p[1] == '+') && isdigit((unsigned char)p[2])))) {
                    p += 2;
                    while (isdigit((unsigned char)*p)) p++;
                }
            }
            const char *u = p;
            while (isalpha((unsigned char)*u)) u++;
            size_t ulen = (size_t)(u - p), nlen = (size_t)(p - s);
            const char *wrap = NULL;
            if      (ulen == 3 && !strncmp(p, "bpm", 3))  wrap = "";
            else if (ulen == 1 && *p == 'b')              wrap = "BEATS";
            else if ((ulen == 3 && !strncmp(p, "bar", 3)) || (ulen == 4 && !strncmp(p, "bars", 4))) wrap = "BARS";
            else if (ulen == 2 && !strncmp(p, "ms", 2))   wrap = "MS";
            else if (ulen == 1 && *p == 's')              wrap = "SECONDS";
            if (wrap) {
                if (*wrap) { str_put(&out, wrap); str_put(&out, "("); }
                str_putn(&out, s, nlen);
                if (*wrap) str_put(&out, ")");
                p = u;
            } else {
                while (ident_char((unsigned char)*p)) p++;   /* C suffixes: 1.0f, 10u */
                str_putn(&out, s, (size_t)(p - s));
            }
            prev = '0';
            continue;
        }

        str_putn(&out, p, 1);
        if (*p != ' ' && *p != '\t' && *p != '\r') prev = *p;
        p++;
    }
    return str_take(&out);
}

/* ------------------------------------------------------------------ */
/*  Finding functions                                                  */
/* ------------------------------------------------------------------ */

typedef struct { const char *s; int len, line; } tok;

/* Tokenise into identifiers/numbers and single punctuation characters,
 * skipping comments, strings and preprocessor lines. */
static tok *tokenize(const char *text, int *count)
{
    int cap = 1024, n = 0, line = 0;
    tok *t = malloc(cap * sizeof *t);
    if (!t) { *count = 0; return NULL; }
    const char *p = text;
    bool line_start = true;
    while (*p) {
        if (*p == '\n') { line++; p++; line_start = true; continue; }
        if (isspace((unsigned char)*p)) { p++; continue; }
        if (line_start && *p == '#') {                 /* preprocessor: skip line (with \ continuations) */
            while (*p && *p != '\n') { if (*p == '\\' && p[1] == '\n') { p++; line++; } p++; }
            continue;
        }
        line_start = false;
        const char *e = skip_inert(p, &line);
        if (e != p) { p = e; continue; }
        if (n == cap) {
            tok *bigger = realloc(t, (cap *= 2) * sizeof *t);
            if (!bigger) break;
            t = bigger;
        }
        if (ident_char((unsigned char)*p)) {
            const char *s = p;
            while (ident_char((unsigned char)*p)) p++;
            t[n++] = (tok){ s, (int)(p - s), line };
        } else {
            t[n++] = (tok){ p, 1, line };
            p++;
        }
    }
    *count = n;
    return t;
}

static bool tok_is(const tok *t, const char *s) { return t->len == (int)strlen(s) && !strncmp(t->s, s, t->len); }

static src_param param_kind(const tok *t, int a, int b)
{
    /* last identifier is the name; the rest is the type (no pointers) */
    int words = 0;
    bool ptr = false;
    const tok *type = NULL;
    for (int i = a; i < b; i++) {
        if (t[i].len == 1 && (t[i].s[0] == '*' || t[i].s[0] == '[')) ptr = true;
        if (ident_char((unsigned char)t[i].s[0]) && !tok_is(&t[i], "const")) {
            if (words == 0) type = &t[i];
            words++;
        }
    }
    if (ptr || !type) return PARAM_OTHER;
    if (tok_is(type, "note")) return PARAM_NOTE;
    if (tok_is(type, "chord")) return PARAM_CHORD;
    if (tok_is(type, "voice")) return PARAM_VOICE;
    return PARAM_OTHER;
}

/* parameter list (a, b) is a single int-like parameter */
static bool param_is_int(const tok *t, int a, int b)
{
    static const char *const ints[] = { "int", "uint8_t", "uint16_t", "uint32_t", "int32_t", "int64_t", "long", "unsigned" };
    for (int i = a; i < b; i++)
        if (t[i].len == 1 && (t[i].s[0] == ',' || t[i].s[0] == '*')) return false;
    if (b <= a) return false;
    for (size_t k = 0; k < sizeof ints / sizeof ints[0]; k++)
        if (tok_is(&t[a], ints[k])) return true;
    return false;
}

/* A marker word in the comment after a closing brace: } //viz //midi */
static bool rest_of_line_has(const tok *close, const char *word)
{
    const char *p = close->s + 1, *e = strchr(p, '\n');
    if (!e) e = p + strlen(p);
    const char *c = line_comment(p, e);
    for (const char *q = c; q && q < e; q++)
        if (is_word_at(q, word, p)) return true;
    return false;
}

int src_scan_functions(const char *text, src_function *out, int max)
{
    int n_tok, found = 0;
    tok *t = tokenize(text, &n_tok);
    if (!t) return 0;
    int stmt_start = 0;                    /* first token of the current top-level statement */
    for (int i = 0; i < n_tok && found < max; i++) {
        char c = t[i].len == 1 ? t[i].s[0] : 0;
        if (c == ';' || c == '}') { stmt_start = i + 1; continue; }
        if (c != '{') continue;

        /* top-level '{': a function body if it follows ')' */
        int body = i;
        int close = i - 1;
        bool is_function = close >= 0 && t[close].len == 1 && t[close].s[0] == ')';
        int d = 0, open = close;
        if (is_function) {
            for (; open >= stmt_start; open--) {
                if (t[open].len == 1 && t[open].s[0] == ')') d++;
                if (t[open].len == 1 && t[open].s[0] == '(' && --d == 0) break;
            }
            is_function = open > stmt_start && ident_start((unsigned char)t[open - 1].s[0]);
        }
        if (!is_function) {
            /* struct/enum/initialiser: skip to its matching brace */
            d = 0;
            for (; i < n_tok; i++) {
                if (t[i].len == 1 && t[i].s[0] == '{') d++;
                if (t[i].len == 1 && t[i].s[0] == '}' && --d == 0) break;
            }
            continue;
        }
        int name_i = open - 1;

        src_function f = { 0 };
        snprintf(f.name, sizeof f.name, "%.*s", t[name_i].len, t[name_i].s);
        f.header_line = t[name_i].line;

        /* return type: words before the name, minus storage qualifiers */
        bool ptr = false;
        for (int k = stmt_start; k < name_i; k++) {
            if (t[k].len == 1 && t[k].s[0] == '*') { ptr = true; continue; }
            if (tok_is(&t[k], "static") || tok_is(&t[k], "inline") || tok_is(&t[k], "extern")
                || tok_is(&t[k], "const")) continue;
            snprintf(f.ret_type, sizeof f.ret_type, "%.*s", t[k].len, t[k].s);
        }
        if (ptr)                               f.ret = RET_OTHER;
        else if (!strcmp(f.ret_type, "sound")) f.ret = RET_SOUND;
        else if (!strcmp(f.ret_type, "part"))  f.ret = RET_PART;
        else if (!strcmp(f.ret_type, "note"))  f.ret = RET_NOTE;
        else if (!strcmp(f.ret_type, "chord")) f.ret = RET_CHORD;
        else if (!strcmp(f.ret_type, "void"))  f.ret = RET_VOID;
        else                                   f.ret = RET_OTHER;

        /* parameters: the text as written, whitespace collapsed */
        {
            const char *from = t[open].s + 1, *to = t[close].s;
            size_t o = 0;
            bool space = false;
            for (const char *q = from; q < to && o + 1 < sizeof f.param_text; q++) {
                if (isspace((unsigned char)*q)) { space = o > 0; continue; }
                if (space && o + 2 < sizeof f.param_text) f.param_text[o++] = ' ';
                space = false;
                f.param_text[o++] = *q;
            }
            f.param_text[o] = '\0';
        }
        /* parameters */
        bool all_known = true;
        int a = open + 1;
        if (!(close == a || (close == a + 1 && tok_is(&t[a], "void")))) {
            int pd = 0;
            for (int k = open + 1; k <= close; k++) {
                char ch = t[k].len == 1 ? t[k].s[0] : 0;
                if (ch == '(') pd++;
                if ((ch == ',' && pd == 0) || k == close) {
                    src_param pk = param_kind(t, a, k);
                    if (f.n_params < SRC_MAX_PARAMS) f.params[f.n_params] = pk;
                    f.n_params++;
                    if (pk == PARAM_OTHER) all_known = false;
                    a = k + 1;
                }
                if (ch == ')') pd--;
            }
        }
        /* loop(int pass): one pass of the song's loop */
        if (!strcmp(f.name, "loop") && f.n_params == 1 && param_is_int(t, open + 1, close)) {
            f.params[0] = PARAM_OTHER;
            all_known = true;
            f.n_params = 0;                      /* played with pass 0 */
        }
        /* a synth voice: played on a short phrase through synth() */
        if (f.n_params == 1 && f.params[0] == PARAM_VOICE
            && (!strcmp(f.ret_type, "float") || !strcmp(f.ret_type, "stereo")) && !ptr) {
            f.ret = RET_VOICE;
            f.playable = true;
        } else {
            for (int k = 0; k < f.n_params && k < SRC_MAX_PARAMS; k++)
                if (f.params[k] == PARAM_VOICE) all_known = false;
            f.playable = all_known && f.n_params <= SRC_MAX_PARAMS;
            /* a function giving back a number, a pointer, a struct ... makes
             * no sound of its own: no play button that would do nothing */
            if (f.ret == RET_OTHER && strcmp(f.name, "main")) f.playable = false;   /* main: the song, whatever it gives back */
        }

        /* body: find the closing brace */
        d = 0;
        for (i = body; i < n_tok; i++) {
            if (t[i].len == 1 && t[i].s[0] == '{') d++;
            if (t[i].len == 1 && t[i].s[0] == '}' && --d == 0) break;
        }
        if (i >= n_tok) { f.end_line = t[n_tok - 1].line; i = n_tok - 1; }
        else { f.end_line = t[i].line; f.viz = rest_of_line_has(&t[i], "viz"); f.midi = rest_of_line_has(&t[i], "midi"); }
        out[found++] = f;
        stmt_start = i + 1;
    }
    free(t);

    src_show shows[256];
    int n_shows = src_scan_shows(text, shows, 256);
    for (int k = 0; k < n_shows; k++)
        for (int fi = 0; fi < found; fi++)
            if (shows[k].line > out[fi].header_line && shows[k].line < out[fi].end_line) out[fi].has_show = true;
    return found;
}

/* ------------------------------------------------------------------ */
/*  The runner                                                         */
/* ------------------------------------------------------------------ */

char *src_harness(const char *text, const char *label)
{
    src_function fn[256];
    int n = src_scan_functions(text, fn, 256);
    char *body = src_translate(text);
    str h = { 0 };

    str_put(&h, "/* generated by cm7: your code plus a runner */\n");
    str_put(&h, "#include <cm7.h>\n");
    str_put(&h, "#define main cm7_user_main\n");
    str_printf(&h, "#line 1 \"%s\"\n", label);
    str_put(&h, body ? body : "");
    free(body);
    str_put(&h, "\n#undef main\n\n");

    /* one wrapper per playable function: call it, turn the result into sound */
    int entries = 0;
    for (int i = 0; i < n; i++) {
        if (!fn[i].playable) continue;
        bool is_main = !strcmp(fn[i].name, "main");
        const char *callee = is_main ? "cm7_user_main" : fn[i].name;
        str_printf(&h, "static sound cm7_call_%d(void) {\n    ", i);
        str str_args = { 0 };
        for (int k = 0; k < fn[i].n_params; k++) {
            if (k) str_put(&str_args, ", ");
            str_put(&str_args, fn[i].params[k] == PARAM_NOTE ? "cm7_default_note()" : "cm7_default_chord()");
        }
        char *args = str_take(&str_args);
        switch (fn[i].ret) {
        case RET_SOUND: str_printf(&h, "return %s(%s);\n", callee, args); break;
        case RET_PART:  str_printf(&h, "return beep_part(%s(%s));\n", callee, args); break;
        case RET_NOTE:  str_printf(&h, "return beep(%s(%s), BEATS(1));\n", callee, args); break;
        case RET_CHORD: str_printf(&h, "return beep_chord(%s(%s), BEATS(2));\n", callee, args); break;
        case RET_VOICE: str_printf(&h, "return synth(%s, cm7_audition());\n", callee); break;
        default:        str_printf(&h, "%s(%s);\n    return cm7_take_song();\n", callee, args); break;
        }
        free(args);
        str_put(&h, "}\n");
        entries++;
    }
    str_put(&h, "\nstatic const cm7_entry cm7_entries[] = {\n");
    for (int i = 0; i < n; i++)
        if (fn[i].playable)
            str_printf(&h, "    { \"%s\", cm7_call_%d },\n", fn[i].name, i);
    str_put(&h, "    { 0, 0 }\n};\n\n");
    str_printf(&h, "int main(int argc, char **argv)\n{\n    return cm7_run(argc, argv, cm7_entries, %d);\n}\n", entries);
    return str_take(&h);
}

int src_build(const char *text, const char *label, const char *exe, char **log)
{
    *log = NULL;
    char *harness = src_harness(text, label);
    if (!harness) return -1;

    char cpath[4096];
    snprintf(cpath, sizeof cpath, "%s.c", exe);
    FILE *f = fopen(cpath, "w");
    if (!f) { free(harness); *log = strdup("cannot write the generated source\n"); return -1; }
    fputs(harness, f);
    fclose(f);
    free(harness);

    char *argv[] = {
        "gcc", "-std=gnu2x", "-O1", "-fdiagnostics-color=never", "-Wno-main",
        "-I", CM7_INCLUDE_DIR, "-o", (char *)exe, cpath, CM7_LIB_FILE, "-lm", NULL
    };
    int pipefd[2];
    if (pipe(pipefd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(pipefd[0]); close(pipefd[1]); return -1; }
    if (pid == 0) {
        dup2(pipefd[1], 1); dup2(pipefd[1], 2);
        close(pipefd[0]); close(pipefd[1]);
        execvp(argv[0], argv);
        fprintf(stderr, "could not run gcc: %s\n", strerror(errno));
        _exit(127);
    }
    close(pipefd[1]);
    str out = { 0 };
    char buf[4096];
    ssize_t got;
    while ((got = read(pipefd[0], buf, sizeof buf)) > 0) str_putn(&out, buf, (size_t)got);
    close(pipefd[0]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    *log = str_take(&out);
    return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1;
}
