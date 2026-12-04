/*
 * cm7i.h — inside the Cm7 compiler and interpreter.
 *
 *   lex.c      text -> tokens (note literals and units included)
 *   parse.c    tokens -> syntax tree (Ast)
 *   check.c    syntax tree -> typed, runnable code (Code): names, types,
 *              overloads, conversions, ownership
 *   run.c      running Code: values, memory, errors
 *   native.c   calling the C engine (libffi) and being called back by it
 *   prelude.cm7 the standard library, declared in Cm7
 *
 * Memory model (what makes Cm7 safe):
 *   - scalars and plain structs live in frames and globals, laid out like C
 *     (the engine's structs are byte-for-byte the engine's)
 *   - part, sound, string and "boxes" are reference-counted objects (Obj);
 *     a variable holds a reference. Changing a shared part or sound copies
 *     it first, so one variable never changes another's.
 *   - a pointer is { where, owner, how far it may index both ways }; the
 *     owner is kept alive by the pointer, and indexing is bounds-checked
 *   - a local whose address is taken lives in a box, so a pointer to it
 *     may outlive the function
 */
#pragma once

#include <setjmp.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct Type Type;
typedef struct Ast Ast;
typedef struct Code Code;
typedef struct Func Func;
typedef struct Ctx Ctx;
typedef struct Program Program;

/* ------------------------------------------------------------------ */
/*  Positions and errors                                               */
/* ------------------------------------------------------------------ */

typedef struct { const char *file; int line, col; } Pos;

typedef struct {
    char  *text;            /* "file:line:col: message\n" ... */
    size_t len, cap;
    int    count;
    jmp_buf *bail;          /* set while compiling: too many errors stops */
} Diags;

void diag(Diags *d, Pos p, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

/* ------------------------------------------------------------------ */
/*  Tokens                                                             */
/* ------------------------------------------------------------------ */

typedef enum {
    TK_EOF, TK_IDENT, TK_KEYWORD, TK_INT, TK_FLOAT, TK_STRING, TK_CHAR,
    TK_NOTE, TK_DURATION, TK_PUNCT
} TokKind;

enum {
#define KW(id, s) KW_##id,
#include "syntax.def"
#undef KW
    KW_COUNT
};

typedef enum { U_NONE, U_BEATS, U_BARS, U_MS, U_SECONDS, U_BPM, U_HZ } UnitKind;

/* punctuators: multi-char first */
enum {
    P_ELLIPSIS = 256, P_SHL_EQ, P_SHR_EQ, P_ARROW, P_INC, P_DEC, P_SHL, P_SHR,
    P_LE, P_GE, P_EQ, P_NE, P_AND, P_OR, P_ADD_EQ, P_SUB_EQ, P_MUL_EQ,
    P_DIV_EQ, P_MOD_EQ, P_AND_EQ, P_OR_EQ, P_XOR_EQ
};

typedef struct {
    TokKind  k;
    int      id;            /* keyword id, punctuator (char or P_*) */
    const char *s;          /* source text */
    int      len;
    Pos      pos;
    bool     bol;           /* first on its line */
    int64_t  ival;
    double   fval;
    UnitKind unit;          /* TK_DURATION, or a TK_INT/TK_FLOAT with bpm/hz */
    char    *str;           /* TK_STRING: decoded (owned by the token list) */
} Token;

typedef struct {
    Token *v;
    int    n, cap;
    /* "//show", "//viz", "//midi" markers, by line (1-based) */
    int   *show_lines, n_show;
} Tokens;

/* Returns false (and fills d) on a lexical error. */
bool lex(const char *text, const char *file, Tokens *out, Diags *d);
void tokens_free(Tokens *t);

/* ------------------------------------------------------------------ */
/*  Syntax tree                                                        */
/* ------------------------------------------------------------------ */

typedef struct TypeSyn TypeSyn;
typedef struct AstField { TypeSyn *ts; const char *name; Pos pos; } AstField;
typedef struct AstStruct { const char *name; AstField *f; int n; Pos pos; } AstStruct;
typedef struct AstEnumItem { const char *name; Ast *value; Pos pos; } AstEnumItem;
typedef struct AstEnum { const char *name; AstEnumItem *items; int n; Pos pos; } AstEnum;

typedef struct AstParam { TypeSyn *ts; const char *name; Ast *def; Pos pos; } AstParam;

/* A written type: base name or struct/enum definition, then `*`s and
 * `[n]`s (outermost dimension first) or a function-pointer shape. */
struct TypeSyn {
    const char *name;        /* "int", "chord", "guitar", "unsigned int" ... */
    AstStruct  *sdef;        /* struct { ... } written in place */
    AstEnum    *edef;
    bool        is_const;
    int         ptr;         /* number of '*' */
    Ast       **dims;        /* array dimensions; NULL entry = [] */
    int         ndims;
    /* function pointer: ret (*name)(params) */
    TypeSyn    *fret;
    AstParam   *fparams;
    int         nfparams;
    bool        is_fn;
    Pos         pos;
};

typedef enum {
    /* expressions */
    A_INT, A_FLOAT, A_STRING, A_CHAR, A_NOTE, A_DUR, A_BOOL, A_NULL, A_IDENT,
    A_UNARY, A_BINARY, A_LOGIC, A_ASSIGN, A_COND, A_CALL, A_INDEX, A_MEMBER,
    A_ARROW, A_CAST, A_SIZEOF_E, A_SIZEOF_T, A_INIT, A_COMPOUND, A_PREINC,
    A_POSTINC, A_COMMA, A_ADDR, A_DEREF,
    /* statements */
    S_BLOCK, S_EXPR, S_DECL, S_IF, S_WHILE, S_DO, S_FOR, S_RETURN, S_BREAK,
    S_CONTINUE, S_SWITCH, S_CASE, S_DEFAULT, S_REPEAT, S_EMPTY,
    /* top level */
    D_FUNC, D_STRUCT, D_ENUM, D_TYPEDEF, D_VAR, D_IMPORT, D_DEFINE
} AstKind;

/* designated initialiser parts: .name or [index] */
typedef struct Desig { const char *field; Ast *index; } Desig;

struct Ast {
    AstKind  k;
    Pos      pos;
    int      op;             /* operator (punct id) */
    Ast     *a, *b, *c, *d;  /* children (meaning per kind) */
    Ast    **list;           /* block items, call args, init items */
    int      n;
    const char *name;        /* identifier, member, declared name */
    int64_t  ival;
    double   fval;
    UnitKind unit;
    TypeSyn *ts;             /* cast/sizeof/compound/declaration type */
    Desig  **desig;          /* A_INIT: per item, NULL or a chain */
    int     *ndesig;
    /* declarations */
    bool     is_static, is_keep, is_extern, is_const;
    const char *cname;       /* extern "c_name" */
    AstParam *params;        /* D_FUNC */
    int      nparams;
    bool     variadic;
    Ast     *body;
    AstStruct *sdef;         /* D_STRUCT */
    AstEnum   *edef;         /* D_ENUM */
    int      show_line;      /* //show on this statement's line */
};

typedef struct { Ast **v; int n, cap; } AstList;

/* Parse a whole file. Imports are returned as D_IMPORT items. */
bool parse(Program *prog, Tokens *t, AstList *out, Diags *d);

/* ------------------------------------------------------------------ */
/*  Types                                                              */
/* ------------------------------------------------------------------ */

typedef enum {
    T_VOID, T_BOOL,
    T_INT,                    /* int: 64-bit */
    T_FLOAT,                  /* float: 64-bit */
    T_I8, T_U8, T_I16, T_U16, T_I32, T_U32, T_U64,   /* sized: wrap */
    T_F32,                    /* storage only (engine structs) */
    T_NOTE,                   /* 1 byte */
    T_DURATION,               /* { beats, seconds } */
    T_ENUM,                   /* stored as int32 */
    T_STRING, T_PART, T_SOUND, /* references to Obj */
    T_PTR, T_ARRAY, T_STRUCT,
    T_FUNC,                   /* a function value: Func* */
    T_VOICE,                  /* borrowed engine pointer (voice_state *) */
    T_HANDLE,                 /* other borrowed engine pointer (delay_line ...) */
    T_NULLT,                  /* type of NULL */
} TypeKind;

typedef struct Field { const char *name; Type *t; int off; } Field;

typedef struct FuncSig {
    Type  *ret;
    Type **params;
    int    n;
    bool   variadic;
} FuncSig;

struct Type {
    TypeKind k;
    int      size, align;
    const char *name;        /* for messages */
    Type    *base;           /* PTR, ARRAY element */
    int      len;            /* ARRAY: elements (-1: not known yet) */
    Field   *fields;         /* STRUCT */
    int      nfields;
    bool     cstruct;        /* the engine's: passed to C as is */
    bool     opaque;         /* struct with no definition yet */
    FuncSig *sig;            /* FUNC */
    bool     has_refs;       /* contains Obj references (needs retain/release) */
    bool     has_fns;        /* contains function values (C needs closures) */
    bool     is_const;
    Type    *const_of;       /* cached const version */
    Type    *ptr_to;         /* cached pointer-to-this */
    void    *ffi;            /* cached ffi_type */
    Program *owner;          /* the program it belongs to (NULL: built in, forever) */
    bool     fields_shared;  /* a const copy: fields/sig are the plain type's */
    Type    *next_owned;     /* the owner's list */
};

extern Type ty_void, ty_bool, ty_int, ty_float, ty_i8, ty_u8, ty_i16, ty_u16,
            ty_i32, ty_u32, ty_u64, ty_f32, ty_note, ty_duration, ty_string,
            ty_part, ty_sound, ty_voice, ty_handle, ty_nullt;

Type *type_ptr(Type *base);
Type *type_array(Type *base, int len);
Type *type_const(Type *t);
Type *type_unconst(Type *t);
Type *type_func(Type *ret, Type **params, int n, bool variadic);
bool  type_same(const Type *a, const Type *b);
bool  type_is_int(const Type *t);      /* any integer incl. bool/note/enum */
bool  type_is_num(const Type *t);      /* int or float kinds */
bool  type_is_float(const Type *t);
bool  type_is_scalar(const Type *t);   /* fits in a Val */
bool  type_is_ref(const Type *t);      /* an Obj reference */
const char *type_str(const Type *t, char *buf, size_t size);
void  type_layout_struct(Type *t);     /* offsets, size, align, flags */

/* ------------------------------------------------------------------ */
/*  Runtime values                                                     */
/* ------------------------------------------------------------------ */

typedef enum { OBJ_BOX, OBJ_STRING, OBJ_PART, OBJ_SOUND } ObjKind;

typedef struct Obj {
    int32_t  rc;             /* < 0: static, never freed */
    uint8_t  kind;
    Type    *t;              /* OBJ_BOX: what's in it (for release) */
    size_t   size;
    /* payload follows: OBJ_BOX: bytes; OBJ_STRING: chars + NUL;
     * OBJ_PART: a `part`; OBJ_SOUND: a `sound` (engine structs) */
    _Alignas(16) unsigned char data[];
} Obj;

/* A pointer: where, who keeps it alive, how many elements it may move. */
typedef struct {
    unsigned char *p;
    Obj     *owner;          /* NULL: globals / static memory */
    int32_t  lo, hi;         /* p[i] allowed for -lo <= i <= hi */
} Ptr;

typedef union {
    int64_t  i;
    uint64_t u;
    double   f;
    void    *p;              /* Obj* for refs; address for aggregates; Func* */
} Val;

Obj  *obj_new(ObjKind k, size_t payload, Type *t);
void  obj_retain(Obj *o);
void  obj_release(Obj *o);
Obj  *obj_string(const char *s, size_t len);
Obj  *obj_part_new(void);
Obj  *obj_sound_new(void);
struct part;  struct sound;
#define OBJ_PART_OF(o)  ((part_t *)(void *)(o)->data)
#define OBJ_SOUND_OF(o) ((sound_t *)(void *)(o)->data)

/* retain/release everything referenced inside a value of type t at mem */
void val_retain(Type *t, void *mem);
void val_release(Type *t, void *mem);

/* ------------------------------------------------------------------ */
/*  Runnable code                                                      */
/* ------------------------------------------------------------------ */

typedef Val  (*EvalFn)(Code *c, Ctx *x);          /* scalar / ref / aggregate address */
typedef void *(*AddrFn)(Code *c, Ctx *x, Ptr *out); /* lvalue: address (+ pointer info) */
typedef Ptr  (*PtrFn)(Code *c, Ctx *x);           /* pointer-typed rvalue */
typedef int  (*ExecFn)(Code *c, Ctx *x);          /* statements */

enum { EX_NEXT, EX_BREAK, EX_CONTINUE, EX_RETURN };

struct Code {
    EvalFn  ev;
    AddrFn  ad;              /* lvalues */
    PtrFn   pv;              /* pointer-typed expressions */
    ExecFn  ex;              /* statements */
    Type   *t;
    Pos     pos;
    bool    owned;           /* a ref/aggregate result the consumer must release */
    bool    lvalue;
    bool    is_const;        /* compile-time constant (k holds it) */
    Code   *a, *b, *c, *d;
    Code  **list;
    int     n;
    Val     k;               /* constants, increments ... */
    int64_t off;             /* frame/global offset, field offset, element size */
    int64_t off2;
    void   *p;               /* global address, Func*, native fn, ffi cif ... */
    void   *p2;
    int     op;
    int     line;
};

/* ------------------------------------------------------------------ */
/*  Functions and programs                                             */
/* ------------------------------------------------------------------ */

typedef struct Native Native;

struct Func {
    const char *name;
    Pos      pos;
    FuncSig *sig;
    const char **pnames;
    Ast    **pdefaults;     /* default argument expressions (or NULL) */
    int     *poff;          /* frame offsets of parameters */
    int      frame;         /* frame size */
    Code    *body;          /* interpreted */
    Native  *native;        /* or a C function */
    Ast     *ast;
    bool     compiling, compiled;
    Type   **ref_locals;    /* types/offsets of locals to release on exit */
    int     *ref_offs;
    int      n_ref, cap_ref;
    int      ret_off;       /* aggregate return: temp slot in caller (unused) */
    void    *closure;       /* C-callable address (libffi closure), lazily */
    void    *closure_code;
    Func    *next_overload;
    bool     is_voice;      /* float/stereo f(voice) */
    bool     simple;        /* numbers in and out, no references: fast calls */
    bool     agg_simple;    /* like simple, but gives back a plain struct (via x->retp) */
    bool     simple_refs, agg_simple_refs;   /* the same but for locals holding references
                                              * (boxes ...): the JIT calls them through jit_enter_refs */
    Program *prog;          /* the program it belongs to */
    uint8_t *pkind;         /* per parameter: 0 int64, 1 double, 2 other */
    void    *jit_code;      /* machine code for the body (jit.c), or NULL */
    size_t   jit_size;
    ExecFn   body_interp;   /* the body's interpreter runner, kept */
    /* as a voice (voices.c): the mutable globals it may touch, worked out once */
    int      vg_state;      /* 0: not yet, 2: done */
    int      vg_n;
    int     *vg_idx;        /* indexes into the program's gaddr / gtype */
    bool     vg_rand;       /* calls rand() / srand() */
    bool     vg_ro;         /* reads its globals, never writes them: its notes can share them */
};

/* Run-time state of one thread running a program. */
struct Ctx {
    Program *prog;
    unsigned char *stack;   /* frames */
    size_t   sp, size;
    unsigned char *fp;      /* current frame */
    Val      ret;           /* scalar return value */
    unsigned char *retp;    /* aggregate return destination */
    int      line;          /* for errors */
    jmp_buf *trap;          /* runtime error -> here */
    char     err[512];
    bool     failed;
    void    *voice;         /* inside a voice callback: the voice_state */
    int      depth;         /* calls inside each other */
    uint64_t *memo;         /* the JIT's per-call-site memo of pure maths, 4 words a site */
    int      nmemo;         /* sites it has room for */
    uint64_t serial;        /* the program it was made for */
};

typedef struct Global { const char *name; Type *t; int off; Pos pos; bool is_const; } Global;

struct Program {
    Diags    diags;
    unsigned char *globals;  /* static memory */
    size_t   gsize, gcap;
    Code   **ginit;          /* global initialisers, in order */
    int      nginit, capginit;
    Func   **funcs;          /* all functions (user + library) */
    int      nfuncs, capfuncs;
    int      nmemo;         /* JIT memo sites (see Ctx.memo) */
    uint64_t serial;        /* unique per build: a Ctx can tell a new program at an old address */
    void    *scope;          /* top-level names (check.c) */
    void    *arena;          /* compile-time allocations */
    Tokens  *toks;           /* kept for show/viz markers */
    int      ntoks;
    char    *file;
    bool     ok;
    Obj    **statics;        /* string literals etc. */
    int      nstatics, capstatics;
    /* show: written by the interpreter for the editor */
    Type    *types;          /* types made for this program, freed with it */
    void   **gaddr;          /* every global (and static local), for resets */
    Type   **gtype;
    int      nglob, capglob;
    bool     globals_done;   /* initialisers have run */
    char     run_err[600];   /* the last run's error */
    void   (*print_hook)(void *ctx, const char *text);
    void    *print_ctx;
    void   (*show_hook)(void *ctx, int line, const char *name, const char *text);
    void    *show_ctx;
};

/* check.c */
Program *program_build(const char *text, const char *file);  /* never NULL */
void     program_free(Program *p);
Func    *program_find(Program *p, const char *name);
Type    *program_type(Program *p, const char *name);

/* run.c */
void  ctx_init(Ctx *x, Program *p);
void  ctx_free(Ctx *x);
Ctx  *ctx_current(Program *p);                    /* this thread's */
void  rt_error(Ctx *x, const char *fmt, ...) __attribute__((format(printf, 2, 3), noreturn));
Val   call_func(Ctx *x, Func *f, Val *args, unsigned char *ret_mem);
/* Call with no args / one arg and get a Val (refs owned). */
bool  run_globals(Program *p, Ctx *x);

/* native.c: how a fast native's arguments and result travel (registers) */
enum { FA_INT, FA_F64, FA_F32, FA_PAIR, FA_STR, FA_FUNC, FA_PTR };
enum { SH_NONE, SH_F0, SH_F1, SH_F2, SH_F3, SH_F4, SH_FFFI, SH_D1, SH_D2, SH_F_PF, SH_V_PF, SH_P_F };
enum { FR_VOID, FR_INT, FR_U8, FR_I32, FR_U32, FR_F64, FR_F32, FR_PAIR, FR_PTR };

/* native.c */
struct Native {
    void  *fn;               /* C address */
    void  *cif;              /* ffi_cif* */
    void **atypes;
    bool   intrinsic;        /* handled by the interpreter itself */
    int    which;
    /* fast path (no libffi): every argument goes in a register */
    bool   fast;
    uint8_t aclass[16];      /* per parameter: FA_* */
    uint8_t aslot[16];       /* which int / float register */
    uint8_t rclass;          /* FR_* */
    uint8_t shape;           /* an exact common signature (SH_*), 0 = none */
    bool   may_callback;     /* takes functions: Cm7 may run inside it */
    bool   pure;             /* libm maths: same bits in, same bits out (the JIT memoises it) */
};
bool  native_bind(Program *p, Func *f, const char *cname, Diags *d);
void  native_call(Ctx *x, Func *f, Code **args, int n, Val *out, unsigned char *ret_mem);
void *func_c_pointer(Ctx *x, Func *f);           /* a C-callable address for f */
void  native_free_closures(Program *p);

/* arena */
void *arena_alloc(Program *p, size_t n);
char *arena_strdup(Program *p, const char *s, int len);
