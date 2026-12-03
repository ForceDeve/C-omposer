/*
 * symbols.h — finds what the user declared in the document:
 *   typedef'd / struct / union / enum types (with their fields),
 *   functions, variables, enum constants and #defines.
 *
 * This is a forgiving, best-effort scan (no real parser): it only needs to be
 * good enough to colour user types and feed the autocompletion.
 */
#pragma once

#include <glib.h>
#include "language.h"
#include "tokens.h"

typedef enum {
    SYM_TYPE,
    SYM_FUNCTION,
    SYM_VARIABLE,
    SYM_CONSTANT,
    SYM_MACRO,
} SymbolKind;

typedef struct Symbol Symbol;
struct Symbol {
    char       *name;
    SymbolKind  kind;
    char       *type_name;  /* variables/fields: their type, functions: return type,
                               macros: their value, constants: their enum         */
    GPtrArray  *members;    /* SYM_TYPE: fields (Symbol*), may be NULL           */
    char       *params;     /* functions: "(guitar *g, int s, ...)", may be NULL  */
    char       *doc;        /* the comment above the declaration (and overloads)  */
    char       *origin;     /* NULL: this document; else "<guitar>", "drums.cm7"   */
    char       *snippet;    /* functions: what completion inserts (a `//@snippet name text` comment) */
};

typedef struct {
    GHashTable *by_name;    /* char* -> Symbol* (owned): the first declaration of each name */
    GArray     *vars;       /* every variable declaration with where it's visible (VarScope) */
} SymbolTable;

typedef struct {
    Symbol *sym;            /* owned */
    int     start, end;     /* visible from its declaration to the end of its block (chars) */
} VarScope;

/* Scans the tokens and re-categorises identifiers that turn out to be user
 * types (TOK_USER_TYPE) or user constants (TOK_CONSTANT). */
SymbolTable  *symbols_scan(const Language *lang, const char *text, GArray *tokens);
/* ... and what its #include <lib> / #include "file.cm7" / import "file.cm7"
 * declare too (files next to `path`; the document's own names win). A
 * library hides its helpers with `#pragma private gt_ GT_` (name prefixes). */
SymbolTable  *symbols_scan_file(const Language *lang, const char *text, GArray *tokens, const char *path);
void          symbols_free(SymbolTable *table);
const Symbol *symbols_lookup(const SymbolTable *table, const char *name);
/* The declaration of `name` visible at character `offset`: the nearest one in
 * scope (so `c` in one function isn't the `c` of another), else the global one. */
const Symbol *symbols_lookup_at(const SymbolTable *table, const char *name, int offset);
