/* Translator internals: arena, tokenizer, AST, parser, schema model, emitter.
 * SPDX-License-Identifier: LGPL-3.0-only */
#ifndef PGPLEX_TR_H
#define PGPLEX_TR_H
#include <setjmp.h>
#include <stddef.h>
#include "common/jbuf.h"
#include "translate/translate.h"

/* ---- arena: everything of one translation (or one schema) is freed at once ---- */
/* recursion over the AST is bounded: the worst case (nested parentheses) then needs about 90 KB of
 * stack, below musl's 128 KB default thread stack */
#define TR_MAX_DEPTH 400
typedef struct ablock ablock;
typedef struct { ablock *head; } arena;
void *ar_alloc(arena *a, size_t n);              /* zeroed */
char *ar_strndup(arena *a, const char *s, size_t n);
char *ar_strdup(arena *a, const char *s);
void ar_free(arena *a);
/* growable pointer array in the arena */
typedef struct { void **v; int n, cap; } vec;
void vec_push(arena *a, vec *v, void *p);

/* ---- tokens (SQLite tokenizer rules) ---- */
enum {
    TK_EOF = 0, TK_SEMI, TK_LP, TK_RP, TK_COMMA, TK_DOT,
    TK_ID,       /* bare word; kw != 0 when it is a keyword */
    TK_QID,      /* "x" `x` [x] */
    TK_STRING, TK_BLOB, TK_INTEGER, TK_FLOAT, TK_VARIABLE,
    TK_PLUS, TK_MINUS, TK_STAR, TK_SLASH, TK_REM, TK_CONCAT, TK_PTR, TK_PTR2,
    TK_BITAND, TK_BITOR, TK_BITNOT, TK_LSHIFT, TK_RSHIFT,
    TK_EQ, TK_NE, TK_LT, TK_LE, TK_GT, TK_GE,
    TK_ILLEGAL
};

#define KEYWORDS(X) \
    X(ABORT,1) X(ACTION,1) X(ADD,0) X(AFTER,1) X(ALL,0) X(ALTER,0) X(ALWAYS,1) X(ANALYZE,1) X(AND,0) X(AS,0) \
    X(ASC,1) X(ATTACH,1) X(AUTOINCREMENT,0) X(BEFORE,1) X(BEGIN,1) X(BETWEEN,0) X(BY,1) X(CASCADE,1) X(CASE,0) \
    X(CAST,1) X(CHECK,0) X(COLLATE,0) X(COLUMN,1) X(COMMIT,0) X(CONFLICT,1) X(CONSTRAINT,0) X(CREATE,0) \
    X(CROSS,2) X(CURRENT,1) X(CURRENT_DATE,1) X(CURRENT_TIME,1) X(CURRENT_TIMESTAMP,1) X(DATABASE,1) \
    X(DEFAULT,0) X(DEFERRABLE,0) X(DEFERRED,1) X(DELETE,0) X(DESC,1) X(DETACH,1) X(DISTINCT,0) X(DO,1) X(DROP,0) \
    X(EACH,1) X(ELSE,0) X(END,1) X(ESCAPE,0) X(EXCEPT,0) X(EXCLUDE,1) X(EXCLUSIVE,1) X(EXISTS,0) X(EXPLAIN,1) \
    X(FAIL,1) X(FILTER,1) X(FIRST,1) X(FOLLOWING,1) X(FOR,1) X(FOREIGN,0) X(FROM,0) X(FULL,2) X(GENERATED,1) \
    X(GLOB,1) X(GROUP,0) X(GROUPS,1) X(HAVING,0) X(IF,1) X(IGNORE,1) X(IMMEDIATE,1) X(IN,0) X(INDEX,0) \
    X(INDEXED,0) X(INITIALLY,1) X(INNER,2) X(INSERT,0) X(INSTEAD,1) X(INTERSECT,0) X(INTO,0) X(IS,0) X(ISNULL,0) \
    X(JOIN,0) X(KEY,1) X(LAST,1) X(LEFT,2) X(LIKE,1) X(LIMIT,0) X(MATCH,1) X(MATERIALIZED,1) X(NATURAL,2) X(NO,1) \
    X(NOT,0) X(NOTHING,0) X(NOTNULL,0) X(NULL,0) X(NULLS,1) X(OF,1) X(OFFSET,1) X(ON,0) X(OR,0) X(ORDER,0) \
    X(OTHERS,1) X(OUTER,2) X(OVER,1) X(PARTITION,1) X(PLAN,1) X(PRAGMA,1) X(PRECEDING,1) X(PRIMARY,0) X(QUERY,1) \
    X(RAISE,1) X(RANGE,1) X(RECURSIVE,1) X(REFERENCES,0) X(REGEXP,1) X(REINDEX,1) X(RELEASE,1) X(RENAME,1) \
    X(REPLACE,1) X(RESTRICT,1) X(RETURNING,0) X(RIGHT,2) X(ROLLBACK,1) X(ROW,1) X(ROWS,1) X(SAVEPOINT,1) \
    X(SELECT,0) X(SET,0) X(TABLE,0) X(TEMP,1) X(TEMPORARY,1) X(THEN,0) X(TIES,1) X(TO,0) X(TRANSACTION,0) \
    X(TRIGGER,1) X(UNBOUNDED,1) X(UNION,0) X(UNIQUE,0) X(UPDATE,0) X(USING,0) X(VACUUM,1) X(VALUES,0) X(VIEW,1) \
    X(VIRTUAL,1) X(WHEN,0) X(WHERE,0) X(WINDOW,1) X(WITH,1) X(WITHOUT,1)

enum {
    K_NONE = 0,
#define X(k, f) K_##k,
    KEYWORDS(X)
#undef X
    K__COUNT
};
int kw_lookup(const char *z, int n);      /* K_* or 0 */
int kw_fallback(int kw);                  /* 1: usable as identifier, 2: join keyword (usable as nm) */

typedef struct {
    int type;
    int kw;
    const char *z;
    int n;
} token;

/* One token starting at z (no NUL needed: end bound). Returns its length (>0 unless at end);
 * *type is TK_* or -1 for whitespace/comment. */
int sql_token(const char *z, const char *end, int *type);

/* ---- types used by the emitter ---- */
enum {
    T_ANY = 0,    /* unknown (column of an unknown table): no coercion */
    T_UNK,        /* untyped parameter */
    T_NULL,
    T_INT, T_REAL, T_TEXT, T_BLOB,
    T_BOOL,       /* predicate */
    T_STRLIT,     /* string literal: PostgreSQL "unknown" */
    T_STRLIT_INT, T_STRLIT_REAL, T_BOOLLIT   /* only inside unify_types() */
};

/* ---- AST ---- */
typedef struct expr expr;
typedef struct select select;
typedef struct srcitem srcitem;
typedef struct tbl tbl;
typedef struct window window;
typedef struct core core;
typedef struct scope scope;

enum {
    E_INT, E_FLOAT, E_STR, E_BLOB, E_NULL, E_BOOLLIT, E_CTIME, E_PARAM, E_COL, E_FUNC, E_UNOP, E_BINOP,
    E_AND, E_OR, E_NOT, E_LIKE, E_BETWEEN, E_IN, E_IS, E_ISNULL, E_CASE, E_CAST, E_COLLATE, E_EXISTS,
    E_SUBQ, E_VECTOR, E_RAISE, E_ALIAS
};

struct expr {
    int kind;
    int op;              /* TK_* for operators, K_* for LIKE/GLOB/REGEXP/MATCH, RAISE kind, CTIME kw */
    int not_;
    int distinct;        /* function DISTINCT */
    int star;            /* f(*) */
    int quoted;          /* E_COL: last name part was "double quoted" */
    const char *z;       /* literal token / function name / type name / collation / column name */
    int n;
    const char *tbl, *db; /* E_COL qualifiers (unquoted, may be NULL) */
    expr *a, *b, *c;     /* operands; LIKE: c = escape; BETWEEN: a,b,c; CASE: a = base, c = else */
    expr **list;         /* function args, IN list, CASE when/then pairs, vector */
    int nlist;
    select *sel;
    srcitem *intab;      /* x IN table / table-function */
    expr *filter;
    window *over;
    struct ordterm *aorder; int naorder;   /* aggregate ORDER BY */
    const char *pos;     /* source position (error messages) */

    /* resolution */
    int ty;
    int coll;            /* 0 none, 1 nocase, 2 explicit other */
    int numlit;          /* E_STR: 1 integer-looking, 2 real-looking */
    srcitem *src;        /* E_COL: bound source (NULL: unbound) */
    int colidx;          /* >= 0 column, -1 rowid, -2 whole fts row */
    const char *colname; /* emitted column name */
    core *owner;         /* E_COL: SELECT core whose FROM holds src */
    int ungrouped;       /* bare column of an aggregate query */
    int param;           /* E_PARAM: SQLite index */
    int resolved;
    int is_agg;          /* E_FUNC aggregate (not window) */
    int fn;              /* E_FUNC: index into the function table, -1 unknown */
};

typedef struct ordterm { expr *e; int desc; int nulls; /* 0 default, 1 first, 2 last */ int matched; } ordterm;

struct window {
    const char *defname; /* WINDOW <defname> AS (...) */
    const char *name;    /* OVER name, or the base window of a spec */
    expr **part; int npart;
    ordterm *order; int norder;
    /* frame: f_type K_ROWS/K_RANGE/K_GROUPS; bound kinds 1 UNBOUNDED PRECEDING, 2 x PRECEDING,
     * 3 CURRENT ROW, 4 x FOLLOWING, 5 UNBOUNDED FOLLOWING; exclude 1 NO OTHERS, 2 CURRENT ROW, 3 GROUP, 4 TIES */
    expr *f_start, *f_end; int f_type, f_start_kind, f_end_kind, f_exclude;
    int has_frame;
};

typedef struct rescol {
    expr *e;
    const char *alias;
    int star;            /* 1: *, 2: tbl.* */
    const char *star_tbl;
    int origin;          /* xcols: index of the written result column it comes from */
} rescol;

enum { JT_FIRST, JT_COMMA, JT_INNER, JT_LEFT, JT_RIGHT, JT_FULL, JT_CROSS };
enum { SRC_TABLE, SRC_SUB, SRC_CTE, SRC_FUNC, SRC_PSEUDO };

struct srcitem {
    int jointype, natural;
    const char *db, *name, *alias;
    const char *namepos;
    select *sub;
    expr **fargs; int nfargs; int isfunc;
    expr *on;
    const char **usingc; int nusing;

    /* resolution */
    int kind;
    const tbl *t;
    struct cte *cte;
    int ncols;
    const char **cols;
    int *ctypes;
    char *ccoll;
    int known;           /* column list is known */
    const char *qname;   /* name used to qualify columns */
    int pos;
    int on_later;        /* ON clause refers to a later FROM item: emitted in WHERE */
    int local;           /* stays in SQLite */
    int fts_content;     /* fts4 view over a content table */
};

struct core {
    int distinct;
    rescol *cols; int ncols;
    srcitem **from; int nfrom;
    expr *where;
    expr **group; int ngroup;
    expr *having;
    window **windows; int nwindows;
    expr ***values; int nrows, nvcols;   /* VALUES core when values != NULL */
    /* resolution */
    int agg;             /* aggregate query */
    int distinct_rewrite; /* DISTINCT + ORDER BY not in select list: GROUP BY all columns */
    int drop_distinct;
    int emit_aggclause;
    rescol *xcols; int nx;   /* result columns with '*' expanded (e NULL: unknown table's '*') */
    int star_unknown, star_expand;
    expr **gexpr;            /* GROUP BY terms, ordinals replaced by the result expression */
    int ncolsout;            /* -1: unknown */
    const char **outnames;
    int *outtypes;
    char *outcoll;
    scope *sc;
};

typedef struct cte {
    const char *name;
    const char **cols; int ncols;
    select *sel;
    int mat;             /* 0 none, 1 MATERIALIZED, 2 NOT MATERIALIZED */
    int resolving, done, recursive;
    scope *scope;
    int ncolsout, ncolsout_set;
    const char **outnames; int *outtypes; char *outcoll;
} cte;

typedef struct with { int recursive; cte *ctes; int n; } with;

enum { CO_UNION = 1, CO_UNION_ALL, CO_INTERSECT, CO_EXCEPT };

struct select {
    with *with;
    core **cores; int ncores;
    int *ops;            /* ops[i] joins cores[i] and cores[i+1] */
    ordterm *order; int norder;
    expr *limit, *offset;
    int is_recursive_cte_body;
    /* resolution */
    int ncols; const char **colnames; int *coltypes; char *colcoll;
};

/* ---- statements ---- */
typedef struct fkey {
    const char *table;
    const char **cols; int ncols;
    const char *actions;   /* rendered PG text: " ON DELETE CASCADE ..." */
} fkey;

typedef struct idxcol { expr *e; const char *name; const char *coll; int desc; } idxcol;

typedef struct coldef {
    const char *name;
    const char *type;      /* declared type text, "" if none */
    int pk, pk_desc, autoinc, notnull, unique;
    expr **checks; int nchecks;
    expr *dflt;
    const char *coll;
    fkey *fk;
    expr *gen; int gen_stored;
    const char *start, *end;   /* source span of the definition */
} coldef;

enum { TC_PK = 1, TC_UNIQUE, TC_CHECK, TC_FK };
typedef struct tcons { int kind; idxcol *cols; int ncols; expr *check; fkey *fk; } tcons;

typedef struct upsert {
    idxcol *target; int ntarget;
    expr *target_where;
    int donothing;
    const char **setcols; int *setmulti; expr **setvals; int nset;
    expr *where;
} upsert;

typedef struct stmt stmt;

enum {
    S_SELECT = 1, S_INSERT, S_UPDATE, S_DELETE,
    S_CREATE_TABLE, S_CREATE_INDEX, S_CREATE_VIEW, S_CREATE_TRIGGER, S_CREATE_VTAB,
    S_ALTER, S_DROP, S_BEGIN, S_COMMIT, S_ROLLBACK, S_SAVEPOINT, S_RELEASE,
    S_PRAGMA, S_VACUUM, S_ANALYZE, S_REINDEX, S_ATTACH, S_DETACH, S_EXPLAIN, S_EMPTY
};
enum { AL_RENAME = 1, AL_RENAME_COL, AL_ADD, AL_DROP_COL };
enum { OR_NONE = 0, OR_ROLLBACK, OR_ABORT, OR_FAIL, OR_IGNORE, OR_REPLACE };

struct stmt {
    int type;
    const char *start, *end;   /* span of the statement text (without trailing ';') */
    with *with;
    select *sel;               /* SELECT; INSERT source; CREATE VIEW/TABLE AS */
    /* INSERT/UPDATE/DELETE target */
    srcitem *target;
    int orconf;
    int is_replace;
    const char **icols; int nicols;
    expr ***values; int nrows, nvcols;
    int default_values;
    upsert **upserts; int nupserts;
    const char **setcols; int *setmulti; expr **setvals; int nset;   /* setmulti: (a,b) = ... group size at first col */
    srcitem **from; int nfrom;
    expr *where;
    rescol *ret; int nret;
    ordterm *order; int norder; expr *limit, *offset;
    /* DDL */
    int temp, ifne, ifexists, unique, without_rowid;
    const char *db, *name, *namepos;   /* object name (unquoted) */
    const char *tblname;               /* index/trigger table; ALTER target */
    coldef **coldefs; int ncoldefs;
    tcons **tcons; int ntcons;
    idxcol *icols2; int nicols2;      /* index columns */
    expr *iwhere;
    const char **vcols; int nvcols2;  /* view column names */
    const char *module;
    const char **margs; int nmargs;   /* raw module args */
    int drop_kind;                     /* S_CREATE_TABLE / INDEX / VIEW / TRIGGER */
    int alter_kind;
    const char *newname, *colname;
    coldef *addcol;
    /* trigger */
    int trig_time;       /* 0 before (default), 1 after, 2 instead of */
    int trig_event;      /* K_DELETE / K_INSERT / K_UPDATE */
    const char **trig_cols; int ntrig_cols;
    expr *trig_when;
    stmt **body; int nbody;
    /* transactions / misc */
    int begin_mode;
    const char *savepoint;
    const char *pragma, *pragma_arg;
    int explain;
    stmt *inner;
    int nparams_max;
    /* resolution */
    const tbl *ttbl;                  /* DML target */
    scope *wscope, *sc_target, *sc_full;
};

typedef struct parser {
    arena *a;
    const char *sql, *end;
    token *toks; int ntok, captok, pos;
    const char *tokend;  /* scan position for lazy tokenization */
    jmp_buf jb;
    char err[256];
    int nvar;            /* highest SQLite parameter index */
    int depth;           /* expression nesting, bounded so deep input cannot overflow the stack */
    const char **vnames; int nvnames, capvnames;   /* named parameters, index = position + 1 */
    int *vidx;
} parser;

void parser_init(parser *p, arena *a, const char *sql, const char *end);
/* Parses one statement; *tailp: first byte after it (and its ';'). Errors longjmp to p->jb. */
stmt *parse_stmt(parser *p, const char **tailp);
void perr(parser *p, const char *fmt, ...) __attribute__((format(printf, 2, 3), noreturn));
char *unquote(arena *a, const char *z, int n);   /* identifier/string token text without quotes */

/* ---- schema model ---- */
typedef struct uniqset { const char **cols; int ncols; } uniqset;
struct tbl {
    pgx_table pub;       /* first member: the public view */
    pgx_column *cols;
    int *ty;             /* T_* per column */
    char *coll;          /* 0 binary, 1 nocase */
    int ipk;             /* column index of INTEGER PRIMARY KEY, -1 none */
    int without_rowid;
    int is_view;
    const char *content; /* fts4 content= table */
    const char *module;  /* virtual table module (lower case) */
    const char *sql;     /* CREATE statement as stored in sqlite_master */
    uniqset *uniq; int nuniq;
    int temp;
};
typedef struct sobj {   /* index or trigger */
    int type;              /* S_CREATE_INDEX / S_CREATE_TRIGGER */
    const char *name, *tbl_name, *sql;
    const char **ucols; int nucols, attached;   /* columns of a unique index */
} sobj;

struct pgx_schema {
    arena a;
    tbl **tabs; int ntabs, captabs;
    sobj **objs; int nobjs, capobjs;
    int finished;
};
const tbl *schema_tbl(const pgx_schema *s, const char *name);
tbl *tbl_from_stmt(arena *a, const stmt *st);
const sobj *schema_obj(const pgx_schema *s, const char *name);
int col_index(const tbl *t, const char *name);
/* PostgreSQL type for a declared column type; T_* in *ty. */
const char *pg_type_for(const char *decltype, int *ty);
const char *pg_type_col(const char *decltype, const char *table, const char *col, int *ty);
const char *master_sql(arena *a, const stmt *st);   /* sqlite_master.sql form of a CREATE */
int is_rowid_name(const char *n);
int ci_eq(const char *a, const char *b);
int ci_eqn(const char *a, const char *b, int n);

/* ---- emitter ---- */
typedef struct tctx {
    arena *a;
    const pgx_schema *s;
    const pgx_translate_opts *opts;
    parser *p;
    jbuf out;
    int *pmap; int npmap, cappmap;   /* PG param k+1 -> SQLite index */
    vec pgtabs;          /* PG tables touched */
    int touches_local, touches_pg;
    int in_trigger;      /* emitting a trigger body */
    const tbl *trig_tbl;
    int agg_depth;
    int no_anyvalue;     /* emitting WHERE/GROUP BY/ON: bare columns are not wrapped */
    int noqual;          /* DDL expressions: columns unqualified */
    int nsub;            /* generated alias counter */
    int depth;           /* res_expr() nesting: bounds every later walk of the same tree */
    int sets_rowid;      /* INSERT/UPDATE writes the rowid column explicitly */
    char err[256];
    jmp_buf *jb;
} tctx;

void terr(tctx *c, const char *fmt, ...) __attribute__((format(printf, 2, 3), noreturn));
void emit_ident(jbuf *b, const char *name);
void emit_strlit(jbuf *b, const char *s);
/* SELECT/INSERT/UPDATE/DELETE: resolve (records touched tables), then emit into c->out.
 * tr_emit returns the result column carrying the inserted rowid, or -1. */
void tr_resolve(tctx *c, stmt *st, scope *outer);
int tr_emit(tctx *c, stmt *st);
void tr_emit_select(tctx *c, select *s);
void tr_expr(tctx *c, expr *e, int want);          /* want: T_ANY value, T_BOOL condition, T_INT/... assignment */
int tr_is_nonzero_lit(expr *e);
void tr_collation(tctx *c, const char *coll);      /* " COLLATE x" */
void tr_table_name(tctx *c, const char *db, const char *name);
void tr_ddl(tctx *c, stmt *st);
void tr_touch_table(tctx *c, const char *name, int local);

/* ---- resolution (resolve.c) ---- */
struct scope {
    scope *up;
    srcitem **items; int n;
    core *co;            /* SELECT core of this FROM scope */
    int alias_ok;        /* result-column aliases are visible (WHERE/GROUP BY/HAVING) */
    struct with *w;
};
enum { FA_RAW = 0, FA_NUM, FA_REAL, FA_INT, FA_TEXT, FA_VAL, FA_DATE, FA_ANYFN, FA_GCONCAT, FA_LAG, FA_SPECIAL };
enum { R_ARG1 = 100, R_UNIFY };
#define FN_JSON (-2)
typedef struct fdef {
    const char *name;    /* SQLite name, lower case, table sorted by it */
    const char *pg;      /* PostgreSQL function, NULL: handled specially or not available */
    int args;            /* FA_*: how arguments are coerced */
    int rty;             /* T_* or R_* */
    int flags;           /* 1 aggregate, 2 window-only, 4 not available in PostgreSQL */
} fdef;
extern const fdef fdefs[];
extern const int nfdefs;
int unify_types(const int *t, int n);
int utype(const expr *e);
int exprs_equal(expr *a, expr *b);
void res_expr(tctx *c, expr *e, scope *sc);
void res_select(tctx *c, select *s, scope *up, cte *self);
void res_src(tctx *c, srcitem *it, scope *up, scope *ws);
scope *res_with(tctx *c, struct with *w, scope *up);
scope *single_scope(tctx *c, srcitem *it);
scope *scope_with(tctx *c, scope *up, srcitem **items, int n, core *co);
srcitem *table_item_for(tctx *c, const tbl *t, const char *alias);
srcitem *pseudo_item(tctx *c, const tbl *t, const char *name);

#endif
