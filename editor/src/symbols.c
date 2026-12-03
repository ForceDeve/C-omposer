/*
 * symbols.c — see symbols.h.
 *
 * Two passes over the "significant" tokens (comments dropped):
 *   1. type definitions: typedef, struct/union, enum, #define
 *   2. declarations:     <type> [*...] name  ->  variable, or function if '(' follows
 */
#include "symbols.h"
#include "lexer.h"

#include "cm7lang.h"

#include <glib/gstdio.h>
#include <string.h>

typedef struct {
    const Language *lang;
    const char     *text;
    Token          *toks;
    guint          *sig;     /* indices of non-comment tokens */
    guint           nsig;
    SymbolTable    *table;
    gboolean       *in_body; /* per sig index: inside a struct/union body */
    int            *match;   /* per sig index: the matching bracket, or -1 */
    int            *brace;   /* per sig index: innermost enclosing '{', or -1 */
    int            *paren;   /* per sig index: innermost enclosing '(', or -1 */
    const char     *origin;  /* NULL: the document; else an included library / file */
} Scan;

#define TOK(sc, i) (&(sc)->toks[(sc)->sig[(i)]])

static void symbol_free(gpointer p)
{
    Symbol *s = p;
    if (!s)
        return;
    g_free(s->name);
    g_free(s->type_name);
    g_free(s->params);
    g_free(s->doc);
    g_free(s->origin);
    g_free(s->snippet);
    if (s->members)
        g_ptr_array_unref(s->members);
    g_free(s);
}

static Symbol *symbol_new(char *name, SymbolKind kind, char *type_name, GPtrArray *members)
{
    Symbol *s = g_new0(Symbol, 1);
    s->name = name;
    s->kind = kind;
    s->type_name = type_name;
    s->members = members;
    return s;
}

/* Takes ownership of name/type_name and one reference of members. */
static void add_symbol(Scan *sc, char *name, SymbolKind kind, char *type_name, GPtrArray *members)
{
    Symbol *old = g_hash_table_lookup(sc->table->by_name, name);
    if (old) {
        /* "struct foo;" forward declaration followed by the real definition */
        if (old->kind == SYM_TYPE && kind == SYM_TYPE && !old->members && members) {
            old->members = members;
            members = NULL;
        }
        g_free(name);
        g_free(type_name);
        if (members)
            g_ptr_array_unref(members);
        return;
    }
    Symbol *n = symbol_new(name, kind, type_name, members);
    n->origin = g_strdup(sc->origin);
    g_hash_table_insert(sc->table->by_name, name, n);
}

static gboolean is_text(Scan *sc, guint i, const char *s)
{
    return i < sc->nsig && token_text_is(sc->text, TOK(sc, i), s);
}

static gboolean is_in_list(Scan *sc, guint i, const char *const *list)
{
    for (; list && *list; list++)
        if (is_text(sc, i, *list))
            return TRUE;
    return FALSE;
}

static char *tok_dup(Scan *sc, guint i)
{
    Token *t = TOK(sc, i);
    return g_strndup(sc->text + t->start, t->length);
}

static gboolean has_cat(Scan *sc, guint i, TokenCategory c)
{
    return i < sc->nsig && TOK(sc, i)->category == c;
}

/* A plain name the user could be declaring. */
static gboolean is_name(Scan *sc, guint i)
{
    return has_cat(sc, i, TOK_IDENTIFIER) || has_cat(sc, i, TOK_FUNCTION);
}

/* A name that may follow `typedef ... ` / `struct` (users may (re)define music types). */
static gboolean is_type_name(Scan *sc, guint i)
{
    return is_name(sc, i) || has_cat(sc, i, TOK_USER_TYPE) || has_cat(sc, i, TOK_MUSIC_TYPE);
}

static gboolean is_opener(Scan *sc, guint i) { return is_text(sc, i, "(") || is_text(sc, i, "[") || is_text(sc, i, "{"); }
static gboolean is_closer(Scan *sc, guint i) { return is_text(sc, i, ")") || is_text(sc, i, "]") || is_text(sc, i, "}"); }

static char *with_stars(const char *base, int stars)
{
    GString *s = g_string_new(base);
    while (stars-- > 0)
        g_string_append_c(s, '*');
    return g_string_free(s, FALSE);
}

/* ------------------------------------------------------------------ */
/*  Pass 1: type definitions                                            */
/* ------------------------------------------------------------------ */

/* Fields of `{ ... }` starting at `open`.  *close receives the index of '}'. */
static GPtrArray *parse_struct_body(Scan *sc, guint open, guint *close)
{
    GPtrArray *members = g_ptr_array_new_with_free_func(symbol_free);
    GString *type = g_string_new(NULL);
    int depth = 0, stars = 0;
    guint j;

    for (j = open + 1; j < sc->nsig; j++) {
        if (is_opener(sc, j)) { depth++; continue; }
        if (is_closer(sc, j)) {
            if (depth == 0)
                break;
            depth--;
            continue;
        }
        if (depth > 0)
            continue;
        if (is_text(sc, j, ";")) { g_string_truncate(type, 0); stars = 0; continue; }
        if (is_text(sc, j, ",")) { stars = 0; continue; }
        if (is_text(sc, j, "*")) { stars++; continue; }

        Token *t = TOK(sc, j);
        gboolean typeish = t->category == TOK_TYPE || t->category == TOK_MUSIC_TYPE ||
                           t->category == TOK_USER_TYPE || t->category == TOK_IDENTIFIER;
        if (type->len == 0 && typeish) {
            g_string_append_len(type, sc->text + t->start, t->length);
        } else if (type->len > 0 && t->category == TOK_TYPE) {
            g_string_append_c(type, ' ');               /* unsigned int, long long */
            g_string_append_len(type, sc->text + t->start, t->length);
        } else if (type->len > 0 && is_name(sc, j) &&
                   (is_text(sc, j + 1, ";") || is_text(sc, j + 1, ",") || is_text(sc, j + 1, "[") ||
                    is_text(sc, j + 1, ":") || is_text(sc, j + 1, "="))) {
            g_ptr_array_add(members, symbol_new(tok_dup(sc, j), SYM_VARIABLE,
                                                with_stars(type->str, stars), NULL));
        }
    }
    g_string_free(type, TRUE);
    for (guint k = open; k <= j && k < sc->nsig; k++)
        sc->in_body[k] = TRUE;   /* fields are not global variables */
    *close = j;
    return members;
}

/* struct/union [tag] [{ fields }] — returns the last index consumed. */
static guint parse_aggregate(Scan *sc, guint i, GPtrArray **out_members)
{
    guint j = i + 1;
    char *tag = NULL;
    GPtrArray *members = NULL;

    if (is_type_name(sc, j))
        tag = tok_dup(sc, j++);
    if (is_text(sc, j, "{"))
        members = parse_struct_body(sc, j, &j);
    else
        j--;

    if (out_members)
        *out_members = members ? g_ptr_array_ref(members) : NULL;
    if (tag)
        add_symbol(sc, tag, SYM_TYPE, NULL, members);
    else if (members)
        g_ptr_array_unref(members);
    return j;
}

/* enum [tag] [{ A, B = 2, ... }] — returns the last index consumed. */
static guint parse_enum(Scan *sc, guint i)
{
    guint j = i + 1;
    char *tag = NULL;

    if (is_type_name(sc, j))
        tag = tok_dup(sc, j++);

    if (is_text(sc, j, "{")) {
        gboolean expect_item = TRUE;
        int depth = 0;
        for (j++; j < sc->nsig; j++) {
            if (is_opener(sc, j)) { depth++; continue; }
            if (is_closer(sc, j)) {
                if (depth == 0)
                    break;
                depth--;
                continue;
            }
            if (depth > 0)
                continue;
            if (is_text(sc, j, ",")) { expect_item = TRUE; continue; }
            if (expect_item && is_name(sc, j))
                add_symbol(sc, tok_dup(sc, j), SYM_CONSTANT, g_strdup(tag ? tag : "enum"), NULL);
            expect_item = FALSE;
        }
    } else {
        j--;
    }
    if (tag)
        add_symbol(sc, tag, SYM_TYPE, NULL, NULL);
    return j;
}

/* typedef <anything> name;   typedef struct {...} name;   typedef void (*name)(...); */
static guint parse_typedef(Scan *sc, guint i)
{
    /* find the terminating ';' */
    guint end = i + 1;
    int depth = 0;
    for (; end < sc->nsig; end++) {
        if (is_opener(sc, end)) depth++;
        else if (is_closer(sc, end)) depth--;
        else if (depth <= 0 && is_text(sc, end, ";")) break;
    }
    if (end >= sc->nsig)
        end = sc->nsig;   /* still being typed */

    GPtrArray *members = NULL;
    guint k = i + 1;
    while (k < end && has_cat(sc, k, TOK_KEYWORD) && is_text(sc, k, "const"))
        k++;
    if (is_in_list(sc, k, sc->lang->aggregate_keywords))
        k = parse_aggregate(sc, k, &members) + 1;
    else if (is_text(sc, k, sc->lang->enum_keyword))
        k = parse_enum(sc, k) + 1;

    /* function pointer: ( * name ) */
    char *name = NULL;
    for (guint j = k; j + 3 < end; j++) {
        if (is_text(sc, j, "(") && is_text(sc, j + 1, "*") && is_type_name(sc, j + 2) && is_text(sc, j + 3, ")")) {
            name = tok_dup(sc, j + 2);
            break;
        }
    }
    /* otherwise: last name at depth 0 */
    if (!name) {
        guint last = G_MAXUINT;
        depth = 0;
        for (guint j = k; j < end; j++) {
            if (is_opener(sc, j)) depth++;
            else if (is_closer(sc, j)) depth--;
            else if (depth == 0 && is_type_name(sc, j)) last = j;
        }
        if (last != G_MAXUINT)
            name = tok_dup(sc, last);
    }

    if (name)
        add_symbol(sc, name, SYM_TYPE, NULL, members);
    else if (members)
        g_ptr_array_unref(members);
    return end;
}

/* #define NAME value   /   #define NAME(args) body */
static void parse_define(Scan *sc, const Token *t)
{
    const char *p = sc->text + t->start, *e = p + t->length;
    const char *directive = sc->lang->define_directive;
    if (!directive)
        return;
    p++;                                           /* the '#' */
    while (p < e && (*p == ' ' || *p == '\t')) p++;
    size_t dl = strlen(directive);
    if ((size_t)(e - p) <= dl || strncmp(p, directive, dl) != 0 || !g_ascii_isspace(p[dl]))
        return;
    p += dl;
    while (p < e && (*p == ' ' || *p == '\t')) p++;
    const char *ns = p;
    while (p < e && (g_ascii_isalnum(*p) || *p == '_')) p++;
    if (p == ns)
        return;
    char *name = g_strndup(ns, p - ns);
    gboolean fn_like = p < e && *p == '(';
    while (p < e && (*p == ' ' || *p == '\t')) p++;
    char *value = g_strstrip(g_strndup(p, MIN(e - p, 40)));
    if (fn_like) {
        g_free(value);
        value = g_strdup("macro()");
    }
    add_symbol(sc, name, SYM_MACRO, value, NULL);
}

/* ------------------------------------------------------------------ */
/*  Pass 2: declarations                                                */
/* ------------------------------------------------------------------ */

/* Where a variable declared at sig index k stops being visible: the end of
 * its block, or for a parameter / for-loop variable the end of the block
 * after its parentheses. G_MAXINT when unbalanced (still being typed). */
static int scope_end(Scan *sc, guint k)
{
    int b = sc->brace[k], p = sc->paren[k];
    if (p > b) {                                         /* inside ( ): f(chord c) / for (int i...) */
        int close = sc->match[p];
        if (close < 0) return G_MAXINT;
        if (is_text(sc, close + 1, "{"))
            return sc->match[close + 1] >= 0 ? TOK(sc, sc->match[close + 1])->char_start : G_MAXINT;
    }
    if (b < 0) return G_MAXINT;                          /* global */
    return sc->match[b] >= 0 ? TOK(sc, sc->match[b])->char_start : G_MAXINT;
}

static void add_var(Scan *sc, guint k, const char *type)
{
    VarScope v = { symbol_new(tok_dup(sc, k), SYM_VARIABLE, g_strdup(type), NULL),
                   TOK(sc, k)->char_start, scope_end(sc, k) };
    g_array_append_val(sc->table->vars, v);
}

/* "(guitar *g, int s)" from the '(' at sig index open, on one line */
static char *params_text(Scan *sc, guint open)
{
    int close = sc->match[open];
    if (close < 0)
        return NULL;
    const char *p = sc->text + TOK(sc, open)->start, *e = sc->text + TOK(sc, close)->start + 1;
    GString *g = g_string_new(NULL);
    for (; p < e; p++) {
        if (g_ascii_isspace(*p)) {
            if (g->len && g->str[g->len - 1] != ' ' && g->str[g->len - 1] != '(') g_string_append_c(g, ' ');
        } else g_string_append_c(g, *p);
    }
    return g_string_free(g, FALSE);
}

/* The comment just above the declaration starting at sig index i, without its markers */
static char *doc_above(Scan *sc, guint i)
{
    int r = (int)sc->sig[i] - 1;
    if (r < 0 || sc->toks[r].category != TOK_COMMENT)
        return NULL;
    /* only if it ends on the line before (or the same line) */
    const char *between = sc->text + sc->toks[r].start + sc->toks[r].length, *decl = sc->text + sc->toks[r + 1].start;
    int nl = 0;
    for (const char *q = between; q < decl; q++) nl += *q == '\n';
    if (nl > 1)
        return NULL;
    int first = r;
    while (first > 0 && sc->toks[first - 1].category == TOK_COMMENT && r - first < 6) first--;
    GString *g = g_string_new(NULL);
    for (int k = first; k <= r; k++) {
        char *c = g_strndup(sc->text + sc->toks[k].start, sc->toks[k].length);
        char **lines = g_strsplit(c, "\n", -1);
        for (char **l = lines; *l; l++) {
            char *t = g_strstrip(*l);
            if (g_str_has_prefix(t, "/*")) t += 2;
            else if (g_str_has_prefix(t, "//")) t += 2;
            else if (*t == '*' && t[1] != '/') t += 1;
            if (g_str_has_suffix(t, "*/")) t[strlen(t) - 2] = 0;
            t = g_strstrip(t);
            if (!*t || !strncmp(t, "----", 4)) continue;
            if (g->len) g_string_append_c(g, '\n');
            g_string_append(g, t);
        }
        g_strfreev(lines);
        g_free(c);
    }
    if (g->len > 700) { g_string_truncate(g, 700); g_string_append(g, "…"); }
    return g_string_free(g, g->len == 0);
}

static gboolean is_decl_type(Scan *sc, guint i)
{
    return has_cat(sc, i, TOK_TYPE) || has_cat(sc, i, TOK_MUSIC_TYPE) || has_cat(sc, i, TOK_USER_TYPE);
}

static void parse_declarations(Scan *sc)
{
    for (guint i = 0; i < sc->nsig; i++) {
        if (!is_decl_type(sc, i) || sc->in_body[i])
            continue;

        guint k = i + 1;
        int stars = 0;
        while (is_text(sc, k, "*")) { stars++; k++; }
        if (!is_name(sc, k))
            continue;

        gboolean global = sc->brace[k] < 0 && sc->paren[k] < 0;
        if (sc->origin && !global)
            continue;                                   /* an included file's insides aren't ours */
        char *base = tok_dup(sc, i);
        if (is_text(sc, k + 1, "(")) {
            char *name = tok_dup(sc, k);
            char *params = global ? params_text(sc, k + 1) : NULL;
            Symbol *old = g_hash_table_lookup(sc->table->by_name, name);
            if (old && old->kind == SYM_FUNCTION && params && old->params && strcmp(old->params, params)
                && !g_strcmp0(old->origin, sc->origin)) {
                /* an overload: listed under the first */
                char *d = g_strdup_printf("%s%sor %s%s", old->doc ? old->doc : "", old->doc ? "\n" : "", name, params);
                g_free(old->doc);
                old->doc = d;
            }
            if (!old) {
                add_symbol(sc, g_strdup(name), SYM_FUNCTION, with_stars(base, stars), NULL);
                Symbol *n = g_hash_table_lookup(sc->table->by_name, name);
                n->params = params;
                n->doc = global ? doc_above(sc, i) : NULL;
                params = NULL;
            }
            g_free(params);
            g_free(name);
            g_free(base);
            continue;   /* parameters are found by later iterations */
        }
        char *type = with_stars(base, stars);
        if (!sc->origin)
            add_var(sc, k, type);
        add_symbol(sc, tok_dup(sc, k), SYM_VARIABLE, type, NULL);

        /* more declarators: note a, *b, c = x; */
        int depth = 0;
        for (guint m = k + 1; m < sc->nsig; m++) {
            if (is_opener(sc, m)) { depth++; continue; }
            if (is_closer(sc, m)) {
                if (depth == 0)
                    break;
                depth--;
                continue;
            }
            if (depth > 0)
                continue;
            if (is_text(sc, m, ";"))
                break;
            if (is_text(sc, m, ",")) {
                guint n = m + 1;
                int s2 = 0;
                while (is_text(sc, n, "*")) { s2++; n++; }
                if (!is_name(sc, n) || is_text(sc, n + 1, "("))
                    break;
                char *t2 = with_stars(base, s2);
                if (!sc->origin)
                    add_var(sc, n, t2);
                add_symbol(sc, tok_dup(sc, n), SYM_VARIABLE, t2, NULL);
                m = n;
            }
        }
        g_free(base);
    }
}

/* ------------------------------------------------------------------ */

static const Symbol *lookup_n(const SymbolTable *table, const char *s, int len)
{
    char buf[128];
    if (len <= 0 || len >= (int)sizeof buf)
        return NULL;
    memcpy(buf, s, len);
    buf[len] = '\0';
    return g_hash_table_lookup(table->by_name, buf);
}

static SymbolTable *table_new(void)
{
    SymbolTable *table = g_new0(SymbolTable, 1);
    table->by_name = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, symbol_free);
    table->vars = g_array_new(FALSE, FALSE, sizeof(VarScope));
    return table;
}

static void scan_text(SymbolTable *table, const Language *lang, const char *text, GArray *tokens,
                      const char *origin, const char *dir, int depth, GPtrArray *private);

/* ---- includes: scanned once, kept while the file doesn't change ---- */

typedef struct {
    SymbolTable *table;
    GPtrArray   *private;    /* name prefixes the library keeps to itself */
    gint64       mtime;      /* local files: when it was scanned (-1: built in) */
} Included;

static GHashTable *included_cache;   /* "<guitar>" / absolute path -> Included */

static void included_free(gpointer p)
{
    Included *in = p;
    symbols_free(in->table);
    g_ptr_array_unref(in->private);
    g_free(in);
}

static gint64 mtime_of(const char *path)
{
    GStatBuf st;
    return g_stat(path, &st) == 0 ? (gint64)st.st_mtime : -2;
}

static const Included *include_get(const Language *lang, const char *name, gboolean std, const char *dir, int depth)
{
    if (depth > 8)
        return NULL;
    if (!included_cache)
        included_cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, included_free);
    char *key = std ? g_strdup_printf("<%s>", name)
              : g_path_is_absolute(name) || !dir ? g_strdup(name) : g_build_filename(dir, name, NULL);
    gint64 mt = std ? -1 : mtime_of(key);
    Included *in = g_hash_table_lookup(included_cache, key);
    if (in && in->mtime == mt) { g_free(key); return in; }
    char *text = NULL;
    if (std) {
        const char *t = cm7_std_library(name);
        text = t ? g_strdup(t) : NULL;
    } else if (mt != -2 && !g_file_get_contents(key, &text, NULL, NULL)) text = NULL;
    if (!text) { g_free(key); return NULL; }
    /* a placeholder first: an include loop finds it and stops */
    in = g_new0(Included, 1);
    in->table = table_new();
    in->private = g_ptr_array_new_with_free_func(g_free);
    in->mtime = mt;
    g_hash_table_replace(included_cache, g_strdup(key), in);
    GArray *toks = lexer_tokenize(lang, text, -1);
    char *origin = std ? g_strdup(key) : g_path_get_basename(key);
    char *idir = std ? NULL : g_path_get_dirname(key);
    scan_text(in->table, lang, text, toks, origin, idir, depth, in->private);
    g_array_unref(toks);
    g_free(origin);
    g_free(idir);
    g_free(text);
    g_free(key);
    return in;
}

static gboolean is_private(const Included *in, const char *name)
{
    for (guint i = 0; i < in->private->len; i++)
        if (g_str_has_prefix(name, in->private->pdata[i])) return TRUE;
    return FALSE;
}

/* what an include declares, into `table` (names already there win) */
static void include_into(SymbolTable *table, const Included *in, gboolean hide_private)
{
    GHashTableIter it;
    gpointer k, v;
    g_hash_table_iter_init(&it, in->table->by_name);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        const Symbol *s = v;
        if (g_hash_table_contains(table->by_name, s->name) || (hide_private && is_private(in, s->name)))
            continue;
        Symbol *c = symbol_new(g_strdup(s->name), s->kind, g_strdup(s->type_name),
                               s->members ? g_ptr_array_ref(s->members) : NULL);
        c->params = g_strdup(s->params);
        c->doc = g_strdup(s->doc);
        c->origin = g_strdup(s->origin);
        c->snippet = g_strdup(s->snippet);
        g_hash_table_insert(table->by_name, c->name, c);
    }
}

/* #include <name> / #include "file" (a preprocessor token), or NULL */
static char *include_name(const char *text, const Token *t, gboolean *std)
{
    const char *p = text + t->start, *e = p + t->length;
    p++;
    while (p < e && (*p == ' ' || *p == '\t')) p++;
    if ((size_t)(e - p) < 8 || strncmp(p, "include", 7)) return NULL;
    p += 7;
    while (p < e && (*p == ' ' || *p == '\t')) p++;
    if (p >= e || (*p != '<' && *p != '"')) return NULL;
    char close = *p == '<' ? '>' : '"';
    *std = *p == '<';
    const char *s = ++p;
    while (p < e && *p != close) p++;
    if (p >= e || p == s) return NULL;
    char *name = g_strndup(s, p - s);
    if (*std && g_str_has_suffix(name, ".cm7")) name[strlen(name) - 4] = 0;
    if (*std && (!strcmp(name, "cm7.h") || !strcmp(name, "cm7"))) { g_free(name); return NULL; }   /* the prelude */
    return name;
}

/* #pragma private gt_ GT_: the prefixes of a library's own helpers */
static void pragma_private(const char *text, const Token *t, GPtrArray *private)
{
    char *line = g_strndup(text + t->start + 1, t->length - 1);
    char **w = g_strsplit_set(line, " \t", -1);
    int n = 0;
    for (char **q = w; *q; q++) {
        if (!**q) continue;
        if (n == 0 && strcmp(*q, "pragma")) break;
        if (n == 1 && strcmp(*q, "private")) break;
        if (n >= 2) g_ptr_array_add(private, g_strdup(*q));
        n++;
    }
    g_strfreev(w);
    g_free(line);
}

SymbolTable *symbols_scan(const Language *lang, const char *text, GArray *tokens)
{
    return symbols_scan_file(lang, text, tokens, NULL);
}

SymbolTable *symbols_scan_file(const Language *lang, const char *text, GArray *tokens, const char *path)
{
    SymbolTable *table = table_new();
    char *dir = path ? g_path_get_dirname(path) : NULL;
    scan_text(table, lang, text, tokens, NULL, dir, 0, NULL);
    g_free(dir);
    return table;
}

static void scan_text(SymbolTable *table, const Language *lang, const char *text, GArray *tokens,
                      const char *origin, const char *dir, int depth, GPtrArray *private)
{
    Token *toks = (Token *)tokens->data;
    guint *sig = g_new(guint, tokens->len + 1);
    guint nsig = 0;
    for (guint i = 0; i < tokens->len; i++)
        if (toks[i].category != TOK_COMMENT)
            sig[nsig++] = i;

    Scan sc = { lang, text, toks, sig, nsig, table, g_new0(gboolean, nsig + 1),
                g_new(int, nsig + 1), g_new(int, nsig + 1), g_new(int, nsig + 1), origin };

    /* brackets: which ones match, and what encloses each token */
    {
        GArray *braces = g_array_new(FALSE, FALSE, sizeof(int)), *parens = g_array_new(FALSE, FALSE, sizeof(int));
        for (guint i = 0; i < nsig; i++) {
            sc.match[i] = -1;
            sc.brace[i] = braces->len ? g_array_index(braces, int, braces->len - 1) : -1;
            sc.paren[i] = parens->len ? g_array_index(parens, int, parens->len - 1) : -1;
            int ii = (int)i;
            if (is_text(&sc, i, "{")) g_array_append_val(braces, ii);
            else if (is_text(&sc, i, "(")) g_array_append_val(parens, ii);
            else if (is_text(&sc, i, "}") && braces->len) {
                int o = g_array_index(braces, int, braces->len - 1);
                g_array_set_size(braces, braces->len - 1);
                sc.match[o] = ii; sc.match[i] = o;
                g_array_set_size(parens, 0);               /* a stray '(' doesn't outlive its block */
            } else if (is_text(&sc, i, ")") && parens->len) {
                int o = g_array_index(parens, int, parens->len - 1);
                g_array_set_size(parens, parens->len - 1);
                sc.match[o] = ii; sc.match[i] = o;
            }
        }
        g_array_unref(braces);
        g_array_unref(parens);
    }

    /* pass 1 */
    for (guint i = 0; i < nsig; i++) {
        Token *t = TOK(&sc, i);
        if (t->category == TOK_PREPROCESSOR) {
            parse_define(&sc, t);
        } else if (t->category == TOK_KEYWORD) {
            if (lang->typedef_keyword && is_text(&sc, i, lang->typedef_keyword))
                i = MAX(i, parse_typedef(&sc, i));
            else if (is_in_list(&sc, i, lang->aggregate_keywords))
                i = MAX(i, parse_aggregate(&sc, i, NULL));
            else if (lang->enum_keyword && is_text(&sc, i, lang->enum_keyword))
                i = MAX(i, parse_enum(&sc, i));
        }
    }

    /* includes: after this file's own types (they win), before its identifiers are coloured */
    for (guint i = 0; i < nsig; i++) {
        Token *t = TOK(&sc, i);
        gboolean std = FALSE;
        char *name = NULL;
        if (t->category == TOK_PREPROCESSOR) {
            if (private) pragma_private(text, t, private);
            name = include_name(text, t, &std);
        } else if (is_text(&sc, i, "import") && i + 1 < nsig && TOK(&sc, i + 1)->category == TOK_STRING
                   && TOK(&sc, i + 1)->length > 2) {
            name = g_strndup(text + TOK(&sc, i + 1)->start + 1, TOK(&sc, i + 1)->length - 2);
        }
        if (!name) continue;
        const Included *in = include_get(lang, name, std, dir, depth + 1);
        if (in) include_into(table, in, !origin);
        g_free(name);
    }

    /* re-categorise identifiers that name user types / constants */
    for (guint i = 0; i < tokens->len; i++) {
        Token *t = &toks[i];
        if (t->category != TOK_IDENTIFIER && t->category != TOK_FUNCTION)
            continue;
        const Symbol *s = lookup_n(table, text + t->start, t->length);
        if (!s)
            continue;
        if (s->kind == SYM_TYPE)
            t->category = TOK_USER_TYPE;
        else if (s->kind == SYM_CONSTANT || (s->kind == SYM_MACRO && t->category == TOK_IDENTIFIER))
            t->category = TOK_CONSTANT;
    }

    /* pass 2 */
    parse_declarations(&sc);

    /* //@snippet name text: what completing `name` inserts. In the text, \n is a
     * new line (indented like the first), \t one indent, \\ \" as in C, $0 the cursor */
    for (guint i = 0; i < tokens->len; i++) {
        const Token *t = &toks[i];
        if (t->category != TOK_COMMENT || t->length < 12 || strncmp(text + t->start, "//@snippet ", 11)) continue;
        const char *p = text + t->start + 11, *e = text + t->start + t->length;
        const char *ns = p;
        while (p < e && (g_ascii_isalnum(*p) || *p == '_')) p++;
        char *name = g_strndup(ns, p - ns);
        while (p < e && *p == ' ') p++;
        GString *g = g_string_new(NULL);
        for (; p < e; p++) {
            if (*p == '\\' && p + 1 < e) {
                p++;
                g_string_append_c(g, *p == 'n' ? '\n' : *p == 't' ? '\t' : *p);
            } else g_string_append_c(g, *p);
        }
        Symbol *sym = g_hash_table_lookup(table->by_name, name);
        if (sym && sym->kind == SYM_FUNCTION && g->len) { g_free(sym->snippet); sym->snippet = g_string_free(g, FALSE); }
        else g_string_free(g, TRUE);
        g_free(name);
    }

    g_free(sc.in_body);
    g_free(sc.match); g_free(sc.brace); g_free(sc.paren);
    g_free(sig);
}

void symbols_free(SymbolTable *table)
{
    if (!table)
        return;
    g_hash_table_destroy(table->by_name);
    for (guint i = 0; i < table->vars->len; i++)
        symbol_free(g_array_index(table->vars, VarScope, i).sym);
    g_array_unref(table->vars);
    g_free(table);
}

const Symbol *symbols_lookup_at(const SymbolTable *table, const char *name, int offset)
{
    if (!table) return NULL;
    const VarScope *best = NULL;
    for (guint i = 0; i < table->vars->len; i++) {
        const VarScope *v = &g_array_index(table->vars, VarScope, i);
        if (v->start <= offset && offset <= v->end && !strcmp(v->sym->name, name)
            && (!best || v->start > best->start))
            best = v;
    }
    if (best) return best->sym;
    const Symbol *s = symbols_lookup(table, name);
    /* a variable that exists, but not here, is no help */
    return s && s->kind == SYM_VARIABLE ? NULL : s;
}

const Symbol *symbols_lookup(const SymbolTable *table, const char *name)
{
    return table ? g_hash_table_lookup(table->by_name, name) : NULL;
}
