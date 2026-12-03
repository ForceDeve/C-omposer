/*
 * parse.c — tokens to a syntax tree.
 *
 * C's grammar, less what Cm7 leaves out (goto, unions, function-like
 * macros, K&R), plus: `import "f.cm7";`, `repeat (n) stmt`, `keep` locals,
 * default arguments, `extern "c_name"` (the library's bindings), units and
 * note literals as primaries.
 *
 * Like C, it has to know which names are types (`a * b;` declares b when a
 * is a type), so it keeps the set of type names seen so far.
 */
#include "cm7i.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    Program *prog;
    Token   *t;
    int      i, n;
    Diags   *d;
    const char **types;      /* type names */
    int      ntypes, captypes;
    int     *show_lines;
    int      n_show;
} P;

static const char *const builtin_types[] = {
    "void", "bool", "_Bool", "int", "float", "double", "char", "short", "long",
    "int8_t", "uint8_t", "int16_t", "uint16_t", "int32_t", "uint32_t", "int64_t",
    "uint64_t", "size_t", "float32", "note", "duration", "string", "part", "sound",
    "voice", "ticks", "seconds", "handle",
};

/* the set of type names is shared by the prelude and the program */
static const char **g_types;
static int g_ntypes, g_captypes;

static bool is_type_name(P *p, const char *s, int len)
{
    for (size_t i = 0; i < sizeof builtin_types / sizeof builtin_types[0]; i++)
        if ((int)strlen(builtin_types[i]) == len && !strncmp(builtin_types[i], s, (size_t)len)) return true;
    for (int i = 0; i < g_ntypes; i++)
        if ((int)strlen(g_types[i]) == len && !strncmp(g_types[i], s, (size_t)len)) return true;
    (void)p;
    return false;
}

static void add_type_name(P *p, const char *s)
{
    if (is_type_name(p, s, (int)strlen(s))) return;
    if (g_ntypes == g_captypes) {
        g_captypes = g_captypes ? g_captypes * 2 : 64;
        g_types = realloc(g_types, (size_t)g_captypes * sizeof *g_types);
        if (!g_types) abort();
    }
    g_types[g_ntypes++] = strdup(s);
}

void parse_reset_types(void)
{
    for (int i = 0; i < g_ntypes; i++) free((void *)g_types[i]);
    free(g_types);
    g_types = NULL;
    g_ntypes = g_captypes = 0;
}

int parse_mark_types(void) { return g_ntypes; }
void parse_restore_types(int mark)
{
    while (g_ntypes > mark) free((void *)g_types[--g_ntypes]);
}

/* ------------------------------------------------------------------ */

static Token *peek(P *p) { return &p->t[p->i]; }
static Token *peekn(P *p, int k) { return &p->t[p->i + k < p->n ? p->i + k : p->n - 1]; }
static Token *next(P *p) { Token *t = &p->t[p->i]; if (p->i < p->n - 1) p->i++; return t; }
static bool is_p(Token *t, int id) { return t->k == TK_PUNCT && t->id == id; }
static bool is_kw(Token *t, int id) { return t->k == TK_KEYWORD && t->id == id; }
static bool accept(P *p, int id) { if (is_p(peek(p), id)) { next(p); return true; } return false; }
static bool accept_kw(P *p, int id) { if (is_kw(peek(p), id)) { next(p); return true; } return false; }

static const char *tok_text(Token *t, char *buf, size_t size)
{
    if (t->k == TK_EOF) return "the end of the file";
    snprintf(buf, size, "'%.*s'", t->len > 40 ? 40 : t->len, t->s);
    return buf;
}

static void expect(P *p, int id, const char *what)
{
    if (accept(p, id)) return;
    char b[64];
    diag(p->d, peek(p)->pos, "expected %s, found %s", what, tok_text(peek(p), b, sizeof b));
}

static char *dup_tok(P *p, Token *t) { return arena_strdup(p->prog, t->s, t->len); }

static Ast *node(P *p, AstKind k, Pos pos)
{
    Ast *a = arena_alloc(p->prog, sizeof *a);
    a->k = k;
    a->pos = pos;
    return a;
}

typedef struct { void **v; int n, cap; } Vec;
static void vpush(Vec *v, void *x)
{
    if (v->n == v->cap) { v->cap = v->cap ? v->cap * 2 : 8; v->v = realloc(v->v, (size_t)v->cap * sizeof *v->v); if (!v->v) abort(); }
    v->v[v->n++] = x;
}
static void **vfreeze(P *p, Vec *v)
{
    void **out = arena_alloc(p->prog, (size_t)(v->n ? v->n : 1) * sizeof *out);
    if (v->n) memcpy(out, v->v, (size_t)v->n * sizeof *out);
    free(v->v);
    return out;
}

static Ast *expr(P *p);
static Ast *assign_expr(P *p);
static Ast *initializer(P *p);
static Ast *statement(P *p);
static Ast *cond_expr(P *p);

/* ------------------------------------------------------------------ */
/*  Types                                                              */
/* ------------------------------------------------------------------ */

static bool starts_type(P *p, Token *t)
{
    if (t->k == TK_KEYWORD)
        return t->id == KW_STRUCT || t->id == KW_ENUM || t->id == KW_CONST || t->id == KW_UNSIGNED
            || t->id == KW_SIGNED || t->id == KW_STATIC || t->id == KW_KEEP || t->id == KW_EXTERN
            || t->id == KW_INLINE;
    return t->k == TK_IDENT && is_type_name(p, t->s, t->len);
}

static AstStruct *struct_body(P *p, const char *name, Pos pos);
static AstEnum *enum_body(P *p, const char *name, Pos pos);

typedef struct { bool is_static, is_keep, is_extern, is_const; const char *cname; } Specs;

/* specifiers and the base type: "const unsigned int", "struct x { ... }", "guitar" */
static TypeSyn *base_type(P *p, Specs *sp)
{
    TypeSyn *ts = arena_alloc(p->prog, sizeof *ts);
    ts->pos = peek(p)->pos;
    char name[64] = "";
    int unsign = 0, sign = 0, longs = 0, shorts = 0;
    bool have = false;
    for (;;) {
        Token *t = peek(p);
        if (is_kw(t, KW_CONST)) { next(p); ts->is_const = true; if (sp) sp->is_const = true; continue; }
        if (is_kw(t, KW_STATIC)) { next(p); if (sp) sp->is_static = true; continue; }
        if (is_kw(t, KW_KEEP)) { next(p); if (sp) sp->is_keep = true; continue; }
        if (is_kw(t, KW_INLINE)) { next(p); continue; }
        if (is_kw(t, KW_EXTERN)) {
            next(p);
            if (sp) {
                sp->is_extern = true;
                if (peek(p)->k == TK_STRING) sp->cname = arena_strdup(p->prog, next(p)->str, -1);
            }
            continue;
        }
        if (is_kw(t, KW_UNSIGNED)) { next(p); unsign = 1; have = true; continue; }
        if (is_kw(t, KW_SIGNED)) { next(p); sign = 1; have = true; continue; }
        if (have && name[0] == 0 && t->k == TK_IDENT) {
            /* unsigned char / long long int ... */
            if (t->len == 4 && !strncmp(t->s, "long", 4)) { next(p); longs++; continue; }
            if (t->len == 5 && !strncmp(t->s, "short", 5)) { next(p); shorts++; continue; }
            if ((t->len == 3 && !strncmp(t->s, "int", 3)) || (t->len == 4 && !strncmp(t->s, "char", 4))) {
                snprintf(name, sizeof name, "%.*s", t->len, t->s);
                next(p);
                continue;
            }
        }
        if (have || name[0]) break;
        if (is_kw(t, KW_STRUCT)) {
            next(p);
            const char *sname = NULL;
            if (peek(p)->k == TK_IDENT) sname = dup_tok(p, next(p));
            if (sname) add_type_name(p, sname);
            if (is_p(peek(p), '{')) ts->sdef = struct_body(p, sname, ts->pos);
            else if (!sname) diag(p->d, peek(p)->pos, "expected a struct name or '{'");
            ts->name = sname;
            have = true;
            break;
        }
        if (is_kw(t, KW_ENUM)) {
            next(p);
            const char *ename = NULL;
            if (peek(p)->k == TK_IDENT) ename = dup_tok(p, next(p));
            if (ename) add_type_name(p, ename);
            if (is_p(peek(p), '{')) ts->edef = enum_body(p, ename, ts->pos);
            ts->name = ename ? ename : "int";
            have = true;
            break;
        }
        if (t->k == TK_IDENT && is_type_name(p, t->s, t->len)) {
            if (t->len == 4 && !strncmp(t->s, "long", 4)) { next(p); longs++; have = true; continue; }
            if (t->len == 5 && !strncmp(t->s, "short", 5)) { next(p); shorts++; have = true; continue; }
            snprintf(name, sizeof name, "%.*s", t->len, t->s);
            next(p);
            have = true;
            continue;
        }
        break;
    }
    if (!ts->name) {
        if (unsign || sign || longs || shorts) {
            bool is_char = !strcmp(name, "char");
            const char *n = shorts ? (unsign ? "uint16_t" : "int16_t")
                          : is_char ? (unsign ? "uint8_t" : "int8_t")
                          : longs ? (unsign ? "uint64_t" : "int")
                          : (unsign ? "uint32_t" : "int");
            ts->name = n;
        } else if (name[0]) {
            ts->name = arena_strdup(p->prog, name, -1);
        } else if (!ts->sdef && !ts->edef) {
            char b[64];
            diag(p->d, peek(p)->pos, "expected a type, found %s", tok_text(peek(p), b, sizeof b));
            ts->name = "int";
        }
    }
    if (accept_kw(p, KW_CONST)) ts->is_const = true;
    return ts;
}

static TypeSyn *copy_ts(P *p, TypeSyn *b)
{
    TypeSyn *t = arena_alloc(p->prog, sizeof *t);
    *t = *b;
    t->ptr = 0; t->dims = NULL; t->ndims = 0; t->is_fn = false;
    return t;
}

static void params(P *p, AstParam **out, int *n, bool *variadic);

/* A declarator on top of a base type: "*p", "a[8][3]", "(*fn)(voice v)". */
static TypeSyn *declarator(P *p, TypeSyn *base, const char **name, Pos *npos, bool name_optional)
{
    TypeSyn *t = copy_ts(p, base);
    while (accept(p, '*')) { t->ptr++; accept_kw(p, KW_CONST); }
    *name = NULL;
    if (is_p(peek(p), '(') && is_p(peekn(p, 1), '*')) {
        /* function pointer: ret (*name)(params) */
        next(p); next(p);
        if (peek(p)->k == TK_IDENT) { *npos = peek(p)->pos; *name = dup_tok(p, next(p)); }
        expect(p, ')', "')'");
        TypeSyn *f = arena_alloc(p->prog, sizeof *f);
        f->pos = t->pos;
        f->is_fn = true;
        f->fret = t;
        bool va = false;
        expect(p, '(', "'('");
        params(p, &f->fparams, &f->nfparams, &va);
        return f;
    }
    if (peek(p)->k == TK_IDENT && peek(p)->len == 8 && !strncmp(peek(p)->s, "operator", 8)
        && peekn(p, 1)->k == TK_PUNCT) {
        /* operator+ ...: overloading an operator for a type */
        *npos = peek(p)->pos;
        next(p);
        Token *op = next(p);
        char buf[16];
        snprintf(buf, sizeof buf, "operator%.*s", op->len, op->s);
        *name = arena_strdup(p->prog, buf, -1);
    } else if (peek(p)->k == TK_IDENT || is_kw(peek(p), KW_REPEAT)) { *npos = peek(p)->pos; *name = dup_tok(p, next(p)); }
    else if (!name_optional) {
        char b[64];
        diag(p->d, peek(p)->pos, "expected a name, found %s", tok_text(peek(p), b, sizeof b));
    }
    Vec dims = { 0 };
    while (is_p(peek(p), '[')) {
        next(p);
        Ast *d = is_p(peek(p), ']') ? NULL : cond_expr(p);
        expect(p, ']', "']'");
        vpush(&dims, d);
    }
    t->ndims = dims.n;
    t->dims = (Ast **)vfreeze(p, &dims);
    return t;
}

static void params(P *p, AstParam **out, int *n, bool *variadic)
{
    Vec v = { 0 };
    *variadic = false;
    if (is_kw(peek(p), KW_SIGNED) || !(is_p(peek(p), ')'))) {
        if (peek(p)->k == TK_IDENT && peek(p)->len == 4 && !strncmp(peek(p)->s, "void", 4) && is_p(peekn(p, 1), ')')) {
            next(p);
        } else {
            do {
                if (accept(p, P_ELLIPSIS)) { *variadic = true; break; }
                AstParam *pa = arena_alloc(p->prog, sizeof *pa);
                pa->pos = peek(p)->pos;
                TypeSyn *b = base_type(p, NULL);
                Pos np = pa->pos;
                pa->ts = declarator(p, b, &pa->name, &np, true);
                if (pa->name) pa->pos = np;
                if (accept(p, '=')) pa->def = assign_expr(p);
                vpush(&v, pa);
            } while (accept(p, ','));
        }
    }
    expect(p, ')', "')'");
    *n = v.n;
    AstParam *arr = arena_alloc(p->prog, (size_t)(v.n ? v.n : 1) * sizeof *arr);
    for (int i = 0; i < v.n; i++) arr[i] = *(AstParam *)v.v[i];
    free(v.v);
    *out = arr;
}

static AstStruct *struct_body(P *p, const char *name, Pos pos)
{
    AstStruct *s = arena_alloc(p->prog, sizeof *s);
    s->name = name;
    s->pos = pos;
    expect(p, '{', "'{'");
    Vec f = { 0 };
    while (!is_p(peek(p), '}') && peek(p)->k != TK_EOF) {
        TypeSyn *b = base_type(p, NULL);
        do {
            AstField *fd = arena_alloc(p->prog, sizeof *fd);
            fd->pos = peek(p)->pos;
            fd->ts = declarator(p, b, &fd->name, &fd->pos, false);
            vpush(&f, fd);
        } while (accept(p, ','));
        expect(p, ';', "';' after a field");
    }
    expect(p, '}', "'}'");
    s->n = f.n;
    s->f = arena_alloc(p->prog, (size_t)(f.n ? f.n : 1) * sizeof *s->f);
    for (int i = 0; i < f.n; i++) s->f[i] = *(AstField *)f.v[i];
    free(f.v);
    return s;
}

static AstEnum *enum_body(P *p, const char *name, Pos pos)
{
    AstEnum *e = arena_alloc(p->prog, sizeof *e);
    e->name = name;
    e->pos = pos;
    expect(p, '{', "'{'");
    Vec items = { 0 };
    while (!is_p(peek(p), '}') && peek(p)->k != TK_EOF) {
        AstEnumItem *it = arena_alloc(p->prog, sizeof *it);
        it->pos = peek(p)->pos;
        if (peek(p)->k != TK_IDENT) { diag(p->d, it->pos, "expected a name in the enum"); next(p); continue; }
        it->name = dup_tok(p, next(p));
        if (accept(p, '=')) it->value = cond_expr(p);
        vpush(&items, it);
        if (!accept(p, ',')) break;
    }
    expect(p, '}', "'}'");
    e->n = items.n;
    e->items = arena_alloc(p->prog, (size_t)(items.n ? items.n : 1) * sizeof *e->items);
    for (int i = 0; i < items.n; i++) e->items[i] = *(AstEnumItem *)items.v[i];
    free(items.v);
    return e;
}

/* a type name alone: for casts, sizeof, compound literals */
static TypeSyn *type_name(P *p)
{
    TypeSyn *b = base_type(p, NULL);
    const char *nm;
    Pos np;
    return declarator(p, b, &nm, &np, true);
}

/* ------------------------------------------------------------------ */
/*  Expressions                                                        */
/* ------------------------------------------------------------------ */

static Ast *init_list(P *p)
{
    Ast *a = node(p, A_INIT, peek(p)->pos);
    expect(p, '{', "'{'");
    Vec items = { 0 }, des = { 0 };
    Vec counts = { 0 };
    while (!is_p(peek(p), '}') && peek(p)->k != TK_EOF) {
        Vec chain = { 0 };
        for (;;) {
            if (is_p(peek(p), '.') && peekn(p, 1)->k == TK_IDENT) {
                next(p);
                Desig *d = arena_alloc(p->prog, sizeof *d);
                d->field = dup_tok(p, next(p));
                vpush(&chain, d);
            } else if (is_p(peek(p), '[')) {
                next(p);
                Desig *d = arena_alloc(p->prog, sizeof *d);
                d->index = cond_expr(p);
                expect(p, ']', "']'");
                vpush(&chain, d);
            } else break;
        }
        if (chain.n) expect(p, '=', "'=' after the designator");
        int nchain = chain.n;
        vpush(&des, chain.n ? (void *)vfreeze(p, &chain) : (free(chain.v), NULL));
        vpush(&counts, (void *)(intptr_t)nchain);
        vpush(&items, initializer(p));
        if (!accept(p, ',')) break;
    }
    expect(p, '}', "'}'");
    a->n = items.n;
    a->list = (Ast **)vfreeze(p, &items);
    a->desig = (Desig **)vfreeze(p, &des);
    a->ndesig = arena_alloc(p->prog, (size_t)(counts.n ? counts.n : 1) * sizeof(int));
    for (int i = 0; i < counts.n; i++) a->ndesig[i] = (int)(intptr_t)counts.v[i];
    free(counts.v);
    return a;
}

static Ast *initializer(P *p)
{
    if (is_p(peek(p), '{')) return init_list(p);
    return assign_expr(p);
}

static Ast *primary(P *p)
{
    Token *t = peek(p);
    Ast *a;
    switch (t->k) {
    case TK_INT:
        next(p);
        a = node(p, A_INT, t->pos);
        a->ival = t->ival;
        a->unit = t->unit;
        return a;
    case TK_FLOAT:
        next(p);
        a = node(p, A_FLOAT, t->pos);
        a->fval = t->fval;
        a->unit = t->unit;
        return a;
    case TK_DURATION:
        next(p);
        a = node(p, A_DUR, t->pos);
        a->fval = t->fval;
        a->unit = t->unit;
        return a;
    case TK_NOTE:
        next(p);
        a = node(p, A_NOTE, t->pos);
        a->ival = t->ival;
        return a;
    case TK_CHAR:
        next(p);
        a = node(p, A_CHAR, t->pos);
        a->ival = t->ival;
        return a;
    case TK_STRING:
        next(p);
        a = node(p, A_STRING, t->pos);
        a->name = arena_strdup(p->prog, t->str, (int)t->ival);
        a->ival = t->ival;
        return a;
    case TK_IDENT:
        next(p);
        a = node(p, A_IDENT, t->pos);
        a->name = dup_tok(p, t);
        return a;
    case TK_KEYWORD:
        if (t->id == KW_TRUE || t->id == KW_FALSE) {
            next(p);
            a = node(p, A_BOOL, t->pos);
            a->ival = t->id == KW_TRUE;
            return a;
        }
        if (t->id == KW_NULL_) { next(p); return node(p, A_NULL, t->pos); }
        if (t->id == KW_REPEAT) {            /* repeat(s, 3): the library function */
            next(p);
            a = node(p, A_IDENT, t->pos);
            a->name = dup_tok(p, t);
            return a;
        }
        break;
    case TK_PUNCT:
        if (t->id == '(') {
            next(p);
            a = expr(p);
            expect(p, ')', "')'");
            return a;
        }
        break;
    default:
        break;
    }
    char b[64];
    diag(p->d, t->pos, "expected a value, found %s", tok_text(t, b, sizeof b));
    if (t->k != TK_EOF) next(p);
    a = node(p, A_INT, t->pos);
    return a;
}

static Ast *postfix(P *p, Ast *a)
{
    for (;;) {
        Token *t = peek(p);
        if (is_p(t, '(')) {
            next(p);
            Ast *c = node(p, A_CALL, a->pos);
            c->a = a;
            Vec args = { 0 };
            if (!is_p(peek(p), ')')) {
                do vpush(&args, assign_expr(p)); while (accept(p, ','));
            }
            expect(p, ')', "')' to close the call");
            c->n = args.n;
            c->list = (Ast **)vfreeze(p, &args);
            a = c;
        } else if (is_p(t, '[')) {
            next(p);
            Ast *c = node(p, A_INDEX, t->pos);
            c->a = a;
            c->b = expr(p);
            expect(p, ']', "']'");
            a = c;
        } else if (is_p(t, '.') || is_p(t, P_ARROW)) {
            next(p);
            Ast *c = node(p, is_p(t, '.') ? A_MEMBER : A_ARROW, t->pos);
            c->a = a;
            Token *m = peek(p);
            if (m->k == TK_IDENT || m->k == TK_KEYWORD || m->k == TK_NOTE) { next(p); c->name = dup_tok(p, m); }
            else diag(p->d, m->pos, "expected a field name after '%s'", is_p(t, '.') ? "." : "->");
            a = c;
        } else if (is_p(t, P_INC) || is_p(t, P_DEC)) {
            next(p);
            Ast *c = node(p, A_POSTINC, t->pos);
            c->op = t->id;
            c->a = a;
            a = c;
        } else {
            return a;
        }
    }
}

static Ast *unary(P *p)
{
    Token *t = peek(p);
    if (t->k == TK_PUNCT) {
        switch (t->id) {
        case '-': case '+': case '!': case '~': {
            next(p);
            Ast *a = node(p, A_UNARY, t->pos);
            a->op = t->id;
            a->a = unary(p);
            return a;
        }
        case '*': {
            next(p);
            Ast *a = node(p, A_DEREF, t->pos);
            a->a = unary(p);
            return a;
        }
        case '&': {
            next(p);
            Ast *a = node(p, A_ADDR, t->pos);
            a->a = unary(p);
            return a;
        }
        case P_INC: case P_DEC: {
            next(p);
            Ast *a = node(p, A_PREINC, t->pos);
            a->op = t->id;
            a->a = unary(p);
            return a;
        }
        case '(':
            if (starts_type(p, peekn(p, 1))) {
                next(p);
                TypeSyn *ts = type_name(p);
                expect(p, ')', "')'");
                if (is_p(peek(p), '{')) {
                    Ast *a = node(p, A_COMPOUND, t->pos);
                    a->ts = ts;
                    a->a = init_list(p);
                    return postfix(p, a);
                }
                Ast *a = node(p, A_CAST, t->pos);
                a->ts = ts;
                a->a = unary(p);
                return a;
            }
            break;
        }
    }
    if (is_kw(t, KW_SIZEOF)) {
        next(p);
        if (is_p(peek(p), '(') && starts_type(p, peekn(p, 1))) {
            next(p);
            Ast *a = node(p, A_SIZEOF_T, t->pos);
            a->ts = type_name(p);
            expect(p, ')', "')'");
            return a;
        }
        Ast *a = node(p, A_SIZEOF_E, t->pos);
        a->a = unary(p);
        return a;
    }
    return postfix(p, primary(p));
}

static int prec(Token *t)
{
    if (t->k != TK_PUNCT) return -1;
    switch (t->id) {
    case '*': case '/': case '%': return 10;
    case '+': case '-': return 9;
    case P_SHL: case P_SHR: return 8;
    case '<': case '>': case P_LE: case P_GE: return 7;
    case P_EQ: case P_NE: return 6;
    case '&': return 5;
    case '^': return 4;
    case '|': return 3;
    case P_AND: return 2;
    case P_OR: return 1;
    default: return -1;
    }
}

static Ast *binary(P *p, int min)
{
    Ast *a = unary(p);
    for (;;) {
        Token *t = peek(p);
        int pr = prec(t);
        if (pr < min) return a;
        next(p);
        Ast *b = binary(p, pr + 1);
        Ast *c = node(p, (t->id == P_AND || t->id == P_OR) ? A_LOGIC : A_BINARY, t->pos);
        c->op = t->id;
        c->a = a;
        c->b = b;
        a = c;
    }
}

static Ast *cond_expr(P *p)
{
    Ast *a = binary(p, 1);
    if (is_p(peek(p), '?')) {
        Token *t = next(p);
        Ast *c = node(p, A_COND, t->pos);
        c->a = a;
        c->b = expr(p);
        expect(p, ':', "':' in ?:");
        c->c = cond_expr(p);
        return c;
    }
    return a;
}

static bool is_assign_op(int id)
{
    return id == '=' || id == P_ADD_EQ || id == P_SUB_EQ || id == P_MUL_EQ || id == P_DIV_EQ
        || id == P_MOD_EQ || id == P_AND_EQ || id == P_OR_EQ || id == P_XOR_EQ
        || id == P_SHL_EQ || id == P_SHR_EQ;
}

static Ast *assign_expr(P *p)
{
    Ast *a = cond_expr(p);
    Token *t = peek(p);
    if (t->k == TK_PUNCT && is_assign_op(t->id)) {
        next(p);
        Ast *c = node(p, A_ASSIGN, t->pos);
        c->op = t->id;
        c->a = a;
        c->b = assign_expr(p);
        return c;
    }
    return a;
}

static Ast *expr(P *p)
{
    Ast *a = assign_expr(p);
    while (is_p(peek(p), ',')) {
        Token *t = next(p);
        Ast *c = node(p, A_COMMA, t->pos);
        c->a = a;
        c->b = assign_expr(p);
        a = c;
    }
    return a;
}

/* ------------------------------------------------------------------ */
/*  Statements                                                         */
/* ------------------------------------------------------------------ */

static bool has_show(P *p, int line)
{
    for (int i = 0; i < p->n_show; i++) if (p->show_lines[i] == line) return true;
    return false;
}

/* int a = 1, *b, c[3] = { ... };  -> one S_DECL per name, in a block if several */
static Ast *declaration(P *p, bool top)
{
    Pos pos = peek(p)->pos;
    Specs sp = { 0 };
    TypeSyn *b = base_type(p, &sp);
    if (accept(p, ';')) {                    /* struct x { ... }; or enum { ... }; */
        Ast *a = node(p, b->sdef ? D_STRUCT : b->edef ? D_ENUM : S_EMPTY, pos);
        a->sdef = b->sdef;
        a->edef = b->edef;
        return a;
    }
    Vec decls = { 0 };
    do {
        const char *name;
        Pos np = peek(p)->pos;
        TypeSyn *ts = declarator(p, b, &name, &np, false);
        if (top && is_p(peek(p), '(') && !ts->is_fn) {
            /* a function */
            next(p);
            Ast *f = node(p, D_FUNC, np);
            f->name = name;
            f->ts = ts;
            f->is_static = sp.is_static;
            f->is_extern = sp.is_extern;
            f->cname = sp.cname;
            params(p, &f->params, &f->nparams, &f->variadic);
            if (is_p(peek(p), '{')) {
                f->body = statement(p);
                if (b->sdef || b->edef) {
                    /* struct defined in the return type: declare it too */
                }
                free(decls.v);
                return f;
            }
            expect(p, ';', "';' after the declaration");
            free(decls.v);
            return f;
        }
        Ast *d = node(p, top ? D_VAR : S_DECL, np);
        d->name = name;
        d->ts = ts;
        d->is_static = sp.is_static;
        d->is_keep = sp.is_keep;
        d->is_extern = sp.is_extern;
        d->is_const = sp.is_const;
        d->cname = sp.cname;
        d->sdef = b->sdef;
        d->edef = b->edef;
        if (accept(p, '=')) d->a = initializer(p);
        d->show_line = has_show(p, np.line) ? np.line : 0;
        vpush(&decls, d);
        b->sdef = NULL; b->edef = NULL;      /* defined once, by the first */
    } while (accept(p, ','));
    expect(p, ';', "';' after the declaration");
    if (decls.n == 1) { Ast *d = decls.v[0]; free(decls.v); return d; }
    Ast *blk = node(p, S_BLOCK, pos);
    blk->op = 1;                              /* not a scope: same block as around it */
    blk->n = decls.n;
    blk->list = (Ast **)vfreeze(p, &decls);
    return blk;
}

static Ast *statement(P *p)
{
    Token *t = peek(p);
    Ast *a;
    if (is_p(t, '{')) {
        next(p);
        a = node(p, S_BLOCK, t->pos);
        Vec items = { 0 };
        while (!is_p(peek(p), '}') && peek(p)->k != TK_EOF) {
            int before = p->i;
            vpush(&items, statement(p));
            if (p->i == before) next(p);       /* no progress: skip a token */
        }
        expect(p, '}', "'}'");
        a->n = items.n;
        a->list = (Ast **)vfreeze(p, &items);
        return a;
    }
    if (accept(p, ';')) return node(p, S_EMPTY, t->pos);
    if (t->k == TK_KEYWORD) {
        switch (t->id) {
        case KW_IF:
            next(p);
            a = node(p, S_IF, t->pos);
            expect(p, '(', "'(' after if");
            a->a = expr(p);
            expect(p, ')', "')'");
            a->b = statement(p);
            if (accept_kw(p, KW_ELSE)) a->c = statement(p);
            return a;
        case KW_WHILE:
            next(p);
            a = node(p, S_WHILE, t->pos);
            expect(p, '(', "'(' after while");
            a->a = expr(p);
            expect(p, ')', "')'");
            a->b = statement(p);
            return a;
        case KW_DO:
            next(p);
            a = node(p, S_DO, t->pos);
            a->b = statement(p);
            if (!accept_kw(p, KW_WHILE)) diag(p->d, peek(p)->pos, "expected 'while' after the do block");
            expect(p, '(', "'('");
            a->a = expr(p);
            expect(p, ')', "')'");
            expect(p, ';', "';'");
            return a;
        case KW_FOR:
            next(p);
            a = node(p, S_FOR, t->pos);
            expect(p, '(', "'(' after for");
            if (!accept(p, ';')) {
                if (starts_type(p, peek(p))) a->a = declaration(p, false);
                else { Ast *e = node(p, S_EXPR, peek(p)->pos); e->a = expr(p); a->a = e; expect(p, ';', "';'"); }
            }
            if (!is_p(peek(p), ';')) a->b = expr(p);
            expect(p, ';', "';'");
            if (!is_p(peek(p), ')')) a->c = expr(p);
            expect(p, ')', "')'");
            a->d = statement(p);
            return a;
        case KW_REPEAT: {
            /* repeat (n) stmt, or a call repeat(x, n); */
            int j = p->i + 1, depth = 0;
            if (is_p(&p->t[j], '(')) {
                for (; j < p->n - 1; j++) {
                    if (is_p(&p->t[j], '(')) depth++;
                    else if (is_p(&p->t[j], ')') && --depth == 0) break;
                }
                Token *after = &p->t[j + 1 < p->n ? j + 1 : j];
                if (after->k == TK_PUNCT && after->id != '{' && after->id != '(' && after->id != '+'
                    && after->id != '-' && after->id != '*' && after->id != '&') break;   /* a call */
            }
            next(p);
            a = node(p, S_REPEAT, t->pos);
            expect(p, '(', "'(' after repeat");
            a->a = expr(p);
            expect(p, ')', "')'");
            a->b = statement(p);
            return a;
        }
        case KW_SWITCH:
            next(p);
            a = node(p, S_SWITCH, t->pos);
            expect(p, '(', "'(' after switch");
            a->a = expr(p);
            expect(p, ')', "')'");
            a->b = statement(p);
            return a;
        case KW_CASE:
            next(p);
            a = node(p, S_CASE, t->pos);
            a->a = cond_expr(p);
            expect(p, ':', "':' after case");
            return a;
        case KW_DEFAULT:
            next(p);
            a = node(p, S_DEFAULT, t->pos);
            expect(p, ':', "':' after default");
            return a;
        case KW_BREAK:
            next(p);
            expect(p, ';', "';'");
            return node(p, S_BREAK, t->pos);
        case KW_CONTINUE:
            next(p);
            expect(p, ';', "';'");
            return node(p, S_CONTINUE, t->pos);
        case KW_RETURN:
            next(p);
            a = node(p, S_RETURN, t->pos);
            a->show_line = has_show(p, t->pos.line) ? t->pos.line : 0;
            if (!is_p(peek(p), ';')) a->a = expr(p);
            expect(p, ';', "';' after return");
            return a;
        default:
            break;
        }
    }
    if (starts_type(p, t) && !(t->k == TK_IDENT && is_p(peekn(p, 1), '('))) return declaration(p, false);
    a = node(p, S_EXPR, t->pos);
    a->a = expr(p);
    a->show_line = has_show(p, t->pos.line) ? t->pos.line : 0;
    expect(p, ';', "';' at the end of the statement");
    return a;
}

/* ------------------------------------------------------------------ */
/*  Top level                                                          */
/* ------------------------------------------------------------------ */

static void skip_line(P *p, int line)
{
    while (peek(p)->k != TK_EOF && peek(p)->pos.line == line) next(p);
}

static Ast *directive(P *p)
{
    Token *hash = next(p);
    int line = hash->pos.line;
    Token *t = peek(p);
    if (t->k == TK_IDENT && t->len == 6 && !strncmp(t->s, "define", 6)) {
        next(p);
        Token *nm = peek(p);
        if (nm->k != TK_IDENT && nm->k != TK_NOTE) { diag(p->d, nm->pos, "expected a name after #define"); skip_line(p, line); return NULL; }
        next(p);
        if (is_p(peek(p), '(') && peek(p)->s == nm->s + nm->len) {
            diag(p->d, nm->pos, "#define with parameters isn't part of Cm7: write a function");
            skip_line(p, line);
            return NULL;
        }
        Ast *d = node(p, D_DEFINE, nm->pos);
        d->name = dup_tok(p, nm);
        /* the value: the rest of the line */
        int end = p->i;
        while (p->t[end].k != TK_EOF && p->t[end].pos.line == line) end++;
        if (end == p->i) { diag(p->d, nm->pos, "#define %s needs a value", d->name); return NULL; }
        Token saved = p->t[end];
        Token eof = saved;
        eof.k = TK_EOF;
        p->t[end] = eof;
        int n_saved = p->n;
        p->n = end + 1;
        d->a = expr(p);
        if (peek(p)->k != TK_EOF) diag(p->d, peek(p)->pos, "unexpected text after the #define value");
        p->t[end] = saved;
        p->n = n_saved;
        p->i = end;
        return d;
    }
    if (t->k == TK_IDENT && t->len == 7 && !strncmp(t->s, "include", 7)) {
        next(p);
        Token *w = peek(p);
        /* #include "drums.cm7": a file next to this one */
        if (w->k == TK_STRING && w->pos.line == line) {
            next(p);
            Ast *a = node(p, D_IMPORT, w->pos);
            a->name = arena_strdup(p->prog, w->str, -1);
            skip_line(p, line);
            return a;
        }
        /* #include <guitar>: a standard library (built into the compiler) */
        if (is_p(w, '<') && w->pos.line == line) {
            next(p);
            char name[128];
            int n = 0;
            while (peek(p)->k != TK_EOF && peek(p)->pos.line == line && !is_p(peek(p), '>')) {
                Token *k = next(p);
                if (n + k->len < (int)sizeof name - 1) { memcpy(name + n, k->s, (size_t)k->len); n += k->len; }
            }
            name[n] = 0;
            if (!is_p(peek(p), '>')) diag(p->d, w->pos, "#include <name> needs a closing >");
            skip_line(p, line);
            if (n > 4 && !strcmp(name + n - 4, ".cm7")) name[n -= 4] = 0;
            if (!strcmp(name, "cm7.h") || !strcmp(name, "cm7")) return NULL;   /* the prelude: always there */
            Ast *a = node(p, D_IMPORT, w->pos);
            a->name = arena_strdup(p->prog, name, -1);
            a->ival = 1;                      /* standard library */
            return a;
        }
        skip_line(p, line);
        return NULL;
    }
    if (t->k == TK_IDENT && t->len == 6 && !strncmp(t->s, "pragma", 6)) {
        skip_line(p, line);
        return NULL;
    }
    diag(p->d, t->pos, "unknown directive (Cm7 knows #include and #define)");
    skip_line(p, line);
    return NULL;
}

bool parse(Program *prog, Tokens *toks, AstList *out, Diags *d)
{
    P p = { .prog = prog, .t = toks->v, .n = toks->n, .d = d,
            .show_lines = toks->show_lines, .n_show = toks->n_show };
    int errors0 = d->count;
    while (peek(&p)->k != TK_EOF) {
        Token *t = peek(&p);
        int before = p.i;
        Ast *a = NULL;
        if (is_p(t, '#')) {
            a = directive(&p);
        } else if (is_kw(t, KW_IMPORT)) {
            next(&p);
            a = node(&p, D_IMPORT, t->pos);
            if (peek(&p)->k == TK_STRING) a->name = arena_strdup(prog, next(&p)->str, -1);
            else diag(d, peek(&p)->pos, "import wants a file name in quotes: import \"drums.cm7\";");
            expect(&p, ';', "';'");
        } else if (is_kw(t, KW_TYPEDEF)) {
            next(&p);
            TypeSyn *b = base_type(&p, NULL);
            const char *name;
            Pos np = peek(&p)->pos;
            TypeSyn *ts = declarator(&p, b, &name, &np, false);
            if (name) add_type_name(&p, name);
            a = node(&p, D_TYPEDEF, np);
            a->name = name;
            a->ts = ts;
            a->sdef = b->sdef;
            a->edef = b->edef;
            expect(&p, ';', "';' after the typedef");
        } else if (starts_type(&p, t)) {
            a = declaration(&p, true);
        } else if (is_p(t, ';')) {
            next(&p);
        } else {
            char b[64];
            diag(d, t->pos, "expected a declaration or a function, found %s", tok_text(t, b, sizeof b));
            next(&p);
        }
        if (a) {
            /* a declaration block of several names: flatten */
            if (a->k == S_BLOCK && a->op == 1) {
                for (int i = 0; i < a->n; i++) {
                    if (out->n == out->cap) { out->cap = out->cap ? out->cap * 2 : 64; out->v = realloc(out->v, (size_t)out->cap * sizeof *out->v); }
                    out->v[out->n++] = a->list[i];
                }
            } else {
                if (out->n == out->cap) { out->cap = out->cap ? out->cap * 2 : 64; out->v = realloc(out->v, (size_t)out->cap * sizeof *out->v); }
                out->v[out->n++] = a;
            }
        }
        if (p.i == before && peek(&p)->k != TK_EOF) next(&p);
    }
    return d->count == errors0;
}
