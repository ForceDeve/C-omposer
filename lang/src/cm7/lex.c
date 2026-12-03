/*
 * lex.c — Cm7 text to tokens.
 *
 * Besides C's tokens it reads the language's own literals:
 *   notes      C4 F#3 Bb2 Ebb4 C-1          -> TK_NOTE (MIDI number)
 *   durations  1b 0.5b 2bars 250ms 2s       -> TK_DURATION
 *   numbers    120bpm 440hz                 -> plain numbers
 * Keywords and units come from syntax.def.
 */
#include "cm7i.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const kw_spelling[KW_COUNT] = {
#define KW(id, s) s,
#include "syntax.def"
#undef KW
};

static const struct { const char *s; UnitKind k; } units[] = {
#define UNIT(id, s, k) { s, k },
#include "syntax.def"
#undef UNIT
};

void diag(Diags *d, Pos p, const char *fmt, ...)
{
    char msg[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    char line[800];
    int n = snprintf(line, sizeof line, "%s:%d:%d: %s\n", p.file ? p.file : "?", p.line, p.col, msg);
    if (n < 0) return;
    if ((size_t)n >= sizeof line) n = sizeof line - 1;
    if (d->len + (size_t)n + 1 > d->cap) {
        size_t cap = d->cap ? d->cap * 2 : 1024;
        while (cap < d->len + (size_t)n + 1) cap *= 2;
        char *t = realloc(d->text, cap);
        if (!t) return;
        d->text = t; d->cap = cap;
    }
    memcpy(d->text + d->len, line, (size_t)n + 1);
    d->len += (size_t)n;
    d->count++;
    if (d->count >= 50 && d->bail) longjmp(*d->bail, 1);
}

static void push(Tokens *t, Token k)
{
    if (t->n == t->cap) {
        int cap = t->cap ? t->cap * 2 : 256;
        Token *v = realloc(t->v, (size_t)cap * sizeof *v);
        if (!v) abort();
        t->v = v; t->cap = cap;
    }
    t->v[t->n++] = k;
}

static void add_show(Tokens *t, int line)
{
    int *v = realloc(t->show_lines, (size_t)(t->n_show + 1) * sizeof *v);
    if (!v) return;
    t->show_lines = v;
    t->show_lines[t->n_show++] = line;
}

void tokens_free(Tokens *t)
{
    for (int i = 0; i < t->n; i++) free(t->v[i].str);
    free(t->v);
    free(t->show_lines);
    memset(t, 0, sizeof *t);
}

static bool ident_start(int c) { return isalpha(c) || c == '_'; }
static bool ident_char(int c)  { return isalnum(c) || c == '_'; }

/* A note literal at s (length len of the identifier-ish run, and maybe a
 * following "-digit"): returns the MIDI number or -1. */
static int note_literal(const char *s, int *len_out)
{
    static const int pc[7] = { 9, 11, 0, 2, 4, 5, 7 };   /* A B C D E F G */
    if (*s < 'A' || *s > 'G') return -1;
    int i = 1, acc = 0;
    if (s[i] == '#') { acc = 1; i++; if (s[i] == '#') { acc = 2; i++; } }
    else if (s[i] == 'b') { acc = -1; i++; if (s[i] == 'b') { acc = -2; i++; } }
    int sign = 1;
    if (s[i] == '-' && isdigit((unsigned char)s[i + 1])) { sign = -1; i++; }
    if (!isdigit((unsigned char)s[i])) return -1;
    int oct = 0;
    while (isdigit((unsigned char)s[i])) oct = oct * 10 + (s[i++] - '0');
    if (ident_char((unsigned char)s[i])) return -1;       /* C4x is a name */
    oct *= sign;
    int midi = (oct + 1) * 12 + pc[*s - 'A'] + acc;
    if (midi < 0 || midi > 127) return -2;
    *len_out = i;
    return midi;
}

static int punct(const char *s, int *len)
{
    static const struct { const char *s; int id; } multi[] = {
        { "...", P_ELLIPSIS }, { "<<=", P_SHL_EQ }, { ">>=", P_SHR_EQ },
        { "->", P_ARROW }, { "++", P_INC }, { "--", P_DEC }, { "<<", P_SHL },
        { ">>", P_SHR }, { "<=", P_LE }, { ">=", P_GE }, { "==", P_EQ },
        { "!=", P_NE }, { "&&", P_AND }, { "||", P_OR }, { "+=", P_ADD_EQ },
        { "-=", P_SUB_EQ }, { "*=", P_MUL_EQ }, { "/=", P_DIV_EQ },
        { "%=", P_MOD_EQ }, { "&=", P_AND_EQ }, { "|=", P_OR_EQ }, { "^=", P_XOR_EQ },
    };
    for (size_t i = 0; i < sizeof multi / sizeof multi[0]; i++) {
        size_t n = strlen(multi[i].s);
        if (!strncmp(s, multi[i].s, n)) { *len = (int)n; return multi[i].id; }
    }
    if (strchr("+-*/%<>=!&|^~?:;,.()[]{}#", *s)) { *len = 1; return (unsigned char)*s; }
    return 0;
}

static int escape(const char **pp)
{
    const char *p = *pp;
    int c = *p++;
    switch (c) {
    case 'n': c = '\n'; break;
    case 't': c = '\t'; break;
    case 'r': c = '\r'; break;
    case '0': c = 0; break;
    case 'a': c = 7; break;
    case 'x': {
        c = 0;
        while (isxdigit((unsigned char)*p)) {
            int d = *p++;
            c = c * 16 + (isdigit(d) ? d - '0' : (tolower(d) - 'a' + 10));
        }
        break;
    }
    default: break;                         /* \\ \" \' and anything else: itself */
    }
    *pp = p;
    return c;
}

bool lex(const char *text, const char *file, Tokens *out, Diags *d)
{
    const char *s = text;
    int line = 1;
    const char *line_start = s;
    bool bol = true;
    int errors0 = d->count;
#define POS(at) ((Pos){ file, line, (int)((at) - line_start) + 1 })

    while (*s) {
        unsigned char c = (unsigned char)*s;
        if (c == '\n') { line++; s++; line_start = s; bol = true; continue; }
        if (isspace(c)) { s++; continue; }

        /* comments, and the editor's markers in them */
        if (s[0] == '/' && s[1] == '/') {
            const char *e = strchr(s, '\n');
            if (!e) e = s + strlen(s);
            const char *m = s + 2;
            while (m < e && (*m == ' ' || *m == '\t')) m++;
            if (e - m >= 4 && !strncmp(m, "show", 4) && (m + 4 == e || !ident_char((unsigned char)m[4])))
                add_show(out, line);
            s = e;
            continue;
        }
        if (s[0] == '/' && s[1] == '*') {
            Pos p = POS(s);
            s += 2;
            while (*s && !(s[0] == '*' && s[1] == '/')) {
                if (*s == '\n') { line++; line_start = s + 1; }
                s++;
            }
            if (!*s) { diag(d, p, "this comment is never closed (*/ missing)"); break; }
            s += 2;
            continue;
        }

        Token t = { 0 };
        t.s = s;
        t.pos = POS(s);
        t.bol = bol;
        bol = false;

        /* note literals (not after '.' or '->': those are member names) */
        bool after_member = out->n && out->v[out->n - 1].k == TK_PUNCT
                            && (out->v[out->n - 1].id == '.' || out->v[out->n - 1].id == P_ARROW);
        if (c >= 'A' && c <= 'G' && !after_member) {
            int len;
            int midi = note_literal(s, &len);
            if (midi == -2) {
                diag(d, t.pos, "note %.*s is out of range (C-1 .. G9)", 6, s);
                midi = 60;
                len = 1;
                while (ident_char((unsigned char)s[len]) || s[len] == '#' || s[len] == '-') len++;
            }
            if (midi >= 0) {
                t.k = TK_NOTE; t.ival = midi; t.len = len;
                s += len;
                push(out, t);
                continue;
            }
        }

        if (ident_start(c)) {
            const char *e = s;
            while (ident_char((unsigned char)*e)) e++;
            t.len = (int)(e - s);
            t.k = TK_IDENT;
            for (int k = 0; k < KW_COUNT; k++)
                if ((int)strlen(kw_spelling[k]) == t.len && !strncmp(kw_spelling[k], s, (size_t)t.len)) {
                    t.k = TK_KEYWORD; t.id = k; break;
                }
            s = e;
            push(out, t);
            continue;
        }

        if (isdigit(c) || (c == '.' && isdigit((unsigned char)s[1]))) {
            const char *e = s;
            bool is_float = false;
            if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
                e = s + 2;
                uint64_t v = 0;
                while (isxdigit((unsigned char)*e)) {
                    int h = *e++;
                    v = v * 16 + (uint64_t)(isdigit(h) ? h - '0' : (tolower(h) - 'a' + 10));
                }
                t.ival = (int64_t)v;
            } else {
                while (isdigit((unsigned char)*e)) e++;
                if (*e == '.' && e[1] != '.') { is_float = true; e++; while (isdigit((unsigned char)*e)) e++; }
                if ((*e == 'e' || *e == 'E') && (isdigit((unsigned char)e[1])
                    || ((e[1] == '+' || e[1] == '-') && isdigit((unsigned char)e[2])))) {
                    is_float = true;
                    e += 2;
                    while (isdigit((unsigned char)*e)) e++;
                }
                if (is_float) t.fval = strtod(s, NULL);
                else t.ival = (int64_t)strtoull(s, NULL, 10);
            }
            t.k = is_float ? TK_FLOAT : TK_INT;
            /* a unit, or C's f/u/l suffixes */
            const char *u = e;
            while (ident_char((unsigned char)*u)) u++;
            int ulen = (int)(u - e);
            if (ulen) {
                bool found = false;
                for (size_t k = 0; k < sizeof units / sizeof units[0]; k++)
                    if ((int)strlen(units[k].s) == ulen && !strncmp(units[k].s, e, (size_t)ulen)) {
                        t.unit = units[k].k;
                        found = true;
                        break;
                    }
                if (!found) {
                    bool suffix = true;
                    for (const char *q = e; q < u; q++)
                        if (!strchr("fFuUlL", *q)) suffix = false;
                    if (!suffix) diag(d, POS(e), "unknown unit '%.*s' (units: b, bars, ms, s, bpm, hz)", ulen, e);
                    if (strchr("fF", *e) && t.k == TK_INT && strchr(e, '.') == NULL) { /* 1f: still an int */ }
                }
                e = u;
            }
            if (t.unit == U_BEATS || t.unit == U_BARS || t.unit == U_MS || t.unit == U_SECONDS) {
                if (t.k == TK_INT) t.fval = (double)t.ival;
                t.k = TK_DURATION;
            }
            t.len = (int)(e - s);
            s = e;
            push(out, t);
            continue;
        }

        if (c == '"') {
            /* adjacent strings join: "a" "b" */
            char *buf = NULL;
            size_t n = 0, cap = 0;
            const char *p = s;
            for (;;) {
                p++;
                while (*p && *p != '"' && *p != '\n') {
                    int ch = *p == '\\' ? (p++, escape(&p)) : *p++;
                    if (n + 2 > cap) { cap = cap ? cap * 2 : 32; buf = realloc(buf, cap); if (!buf) abort(); }
                    buf[n++] = (char)ch;
                }
                if (*p != '"') { diag(d, t.pos, "this string is never closed (\" missing)"); break; }
                p++;
                const char *q = p;
                while (*q && isspace((unsigned char)*q)) {
                    if (*q == '\n') { line++; line_start = q + 1; }
                    q++;
                }
                if (*q == '"') { p = q; continue; }
                break;
            }
            if (!buf) { buf = malloc(1); if (!buf) abort(); }
            buf[n] = 0;
            t.k = TK_STRING;
            t.str = buf;
            t.ival = (int64_t)n;
            t.len = (int)(p - s);
            s = p;
            push(out, t);
            continue;
        }

        if (c == '\'') {
            const char *p = s + 1;
            int ch = *p == '\\' ? (p++, escape(&p)) : *p++;
            if (*p != '\'') diag(d, t.pos, "a character literal holds one character: 'a'");
            else p++;
            t.k = TK_CHAR;
            t.ival = ch;
            t.len = (int)(p - s);
            s = p;
            push(out, t);
            continue;
        }

        int len;
        int id = punct(s, &len);
        if (!id) {
            diag(d, t.pos, "'%c' isn't part of Cm7", c);
            s++;
            continue;
        }
        t.k = TK_PUNCT;
        t.id = id;
        t.len = len;
        s += len;
        push(out, t);
    }
    Token eof = { .k = TK_EOF, .s = s, .pos = POS(s), .bol = true };
    push(out, eof);
#undef POS
    return d->count == errors0;
}
