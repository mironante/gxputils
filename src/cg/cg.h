#ifndef GXPUTILS_CG_CG_H
#define GXPUTILS_CG_CG_H

/* The Cg compiler behind gxp_compile. A source passes through tokens, a syntax
 * tree, a graph of vector values and machine instructions into a GXP file.
 * Every stage takes its storage from one arena supplied by the caller, and
 * nothing is freed. Errors leave through cg_fail. */

#include "../../include/gxp.h"
#include <setjmp.h>

#if defined(__GNUC__)
#define CG_NORETURN __attribute__((noreturn))
#elif defined(_MSC_VER)
#define CG_NORETURN __declspec(noreturn)
#else
#define CG_NORETURN
#endif

typedef struct Cg Cg;
typedef struct Name Name;
typedef struct Token Token;
typedef struct Macro Macro;
typedef struct Type Type;
typedef struct Struct Struct;
typedef struct Variable Variable;
typedef struct Function Function;
typedef struct Expr Expr;
typedef struct Stmt Stmt;

/* A growing array. PUSH returns the new zeroed item. */
#define LIST(type) struct { type *items; uint32_t count; }
#define PUSH(cg,list) ((list).items = cg_grow(cg,(list).items,(list).count,sizeof *(list).items), \
                       (list).items + (list).count++)
#define NEW(cg,type) ((type *)cg_alloc(cg,sizeof(type)))
#define COUNT(array) (sizeof (array)/sizeof *(array))

/* Punctuators are their characters packed into one word. */
#define P1(a) ((uint32_t)(a))
#define P2(a,b) ((uint32_t)(a) | (uint32_t)(b)<<8)
#define P3(a,b,c) (P2(a,b) | (uint32_t)(c)<<16)

typedef enum { TOKEN_END, TOKEN_NAME, TOKEN_NUMBER, TOKEN_PUNCTUATOR, TOKEN_STRING, TOKEN_OTHER } TokenKind;

struct Token {
    uint8_t kind, first, spaced; /* first on its line, preceded by white space */
    uint32_t punctuator;
    uint32_t offset, length;     /* offset into the source, that of the use for macro text */
    const char *text;
    Name *name;
};

typedef LIST(Token) Tokens;

/* Equal identifiers share one Name. */
struct Name {
    const char *text;
    uint32_t length;
    Name *next;
    Macro *macro;
    const Type *type;    /* a type visible under this name */
    Variable *variable;  /* the innermost visible variable */
    Function *functions; /* overloads in declaration order */
};

typedef enum {
    BASE_VOID, BASE_BOOL, BASE_CHAR, BASE_UCHAR, BASE_SHORT, BASE_USHORT, BASE_INT, BASE_UINT,
    BASE_FIXED, BASE_HALF, BASE_FLOAT,
    BASE_SAMPLER1D, BASE_SAMPLER2D, BASE_SAMPLERCUBE,    /* the same shapes with int and uint texels follow */
    BASE_ISAMPLER1D, BASE_ISAMPLER2D, BASE_ISAMPLERCUBE, BASE_USAMPLER1D, BASE_USAMPLER2D, BASE_USAMPLERCUBE,
    BASE_STRUCT, BASE_ARRAY
} Base;

struct Type {
    uint8_t base;
    uint8_t rows, columns; /* 0,0 for a scalar, 0,n for a vector of two or more */
    uint32_t lanes;        /* scalar components in the whole value */
    uint32_t count;        /* array elements, 0 while unsized */
    const Type *element;
    Struct *record;
};

struct Struct {
    Name *name;
    LIST(Variable) fields;
    Function *methods;   /* linked by next, the object is their first parameter */
};

enum {
    IS_UNIFORM = 1, IS_CONST = 2, IS_STATIC = 4, IS_IN = 8, IS_OUT = 16, IS_ROW_MAJOR = 32,
    IS_COLUMN_MAJOR = 64, IS_GLOBAL = 128, IS_PACKED = 256,
    IS_FIELD = 512,      /* a member seen from inside a method */
    IS_NATIVE = 1024,    /* a function that writes the form of its target itself */
    IS_RAW = 2048,       /* a parameter that keeps the form it has in its registers */
    IS_SCALED = 4096     /* one of integers that is read as a part of the largest one */
};

struct Variable {
    Name *name;
    const Type *type;
    const Token *at;
    uint32_t flags;
    Name *semantic;                /* without its trailing number for register names */
    int32_t slot, element;         /* BUFFER[slot][element], -1 when absent */
    Expr *init;
    Variable *next;                /* in its declaration or parameter list */
    Variable *hidden, *scope;      /* the variable this one shadows, the previous one of the scope */
    uint32_t offset;               /* of a struct field, in lanes */
    void *state;                   /* current lanes, owned by the lowering pass */
    uint32_t assigned;             /* number of its last assignment */
};

typedef enum {
    EXPR_NUMBER, EXPR_BOOL, EXPR_NAME, EXPR_MEMBER, EXPR_INDEX, EXPR_CALL, EXPR_CONSTRUCT, EXPR_CAST,
    EXPR_UNARY, EXPR_POSTFIX, EXPR_BINARY, EXPR_ASSIGN, EXPR_SELECT, EXPR_COMMA, EXPR_LIST
} ExprKind;

struct Expr {
    uint8_t kind;
    uint8_t base;       /* of a number */
    uint32_t op;        /* packed punctuator */
    const Token *at;
    const Type *type;   /* of a cast or constructor */
    Name *name;         /* of a call or member */
    Variable *variable;
    Expr *a, *b, *c;    /* operands, a call has its first argument in a and the object of a method in b */
    Expr *next;         /* the next argument */
    uint32_t bits;      /* value of a number: binary32 or integer */
    uint8_t library;    /* a call inside the standard library, which user functions do not replace */
};

typedef enum {
    STMT_EMPTY, STMT_EXPRESSION, STMT_DECLARE, STMT_BLOCK, STMT_IF, STMT_FOR, STMT_DO, STMT_RETURN,
    STMT_BREAK, STMT_CONTINUE, STMT_DISCARD
} StmtKind;

struct Stmt {
    uint8_t kind;
    const Token *at;
    Expr *condition, *step;
    Variable *variables; /* declared here, linked by next */
    Stmt *init, *body, *otherwise, *next;
};

struct Function {
    Name *name;
    const Type *result;
    const Token *at;
    Name *semantic;
    Variable *parameters;
    const Token *text;    /* of the body of a method, until it is read */
    Stmt *body;           /* NULL for a prototype */
    Function *next;
    uint8_t busy;         /* being expanded, to report recursion */
};

typedef struct {
    Tokens tokens;
    Variable *globals;
    Name *names[256];
} Syntax;

/* What one attempt learns about the registers that the next one takes into account. */
typedef struct {
    uint8_t changed; /* there is something new */
    uint8_t learned; /* the number of changes */
    uint8_t settled; /* nothing more is learned */
    uint8_t pooled;  /* constants that are loaded from the literal pool, where two operations become one */
    uint8_t joined;  /* operations that take their constant from there for the same reason */
    uint32_t joins[8];
    uint32_t pool[8];
    uint32_t apart;         /* pairs of lanes that are copied into registers of their own, by their number */
    uint32_t behind;        /* tests that come behind the value which their statement replaces, by their number */
    uint8_t unguarded;      /* two conditions would need the same predicate */
    uint8_t outside;        /* vectors that lie in unified registers, because the internal ones are not enough */
    uint32_t outs[8];
    uint32_t until[8];      /* and the values for which they have left the internal register in front */
    uint8_t from[8];        /* one more than that register */
    uint8_t numbers;        /* those of them that are numbers which make room for a color, by their bit */
    uint8_t loose;          /* a color is a vector like others and no register is kept for those that have left, because there was no way to do so */
    uint8_t turned;         /* lookups that are evaluated before the one that they follow in the order of the texels */
    struct { uint16_t first, second; } turns[8];
    uint8_t floated;        /* operations on halves that are computed as floats, because they are issued together with another one then */
    uint8_t refused;        /* those that were not, by their bit */
    uint8_t sure;           /* those that need no other one */
    uint32_t floats[8];
    uint8_t plain;          /* halves stay halves, because the internal registers were not enough for floats */
    uint8_t hosted;  /* the color is put together in the internal copy of a varying, 2 if there is no room for that */
    uint8_t unsplit; /* a color that a discard has read is loaded as a whole */
    uint8_t single;  /* clamps are computed one by one and the last lanes of outputs on their own, because nothing else has led to a program. 2 if outputs do not stay in internal registers for dot products either */
    uint8_t steered; /* vectors that an instruction pair needs in a certain internal register */
    struct { uint32_t key; uint8_t at; } steers[8];
    uint8_t direct;  /* a color leaves its internal register at once, because numbers that make room for it do not help in the end */
    uint8_t ordered; /* the outputs of a vertex program in the order of their evaluation, in which the secondary program computes what they read */
    uint8_t order[16];
    uint8_t clamped; /* the operations of a vertex program in the order of their evaluation, when it has clamps that could be computed together */
    uint8_t clamps[200];
} Hints;

struct Cg {
    Hints hints;
    uint8_t *memory;
    size_t used, capacity;
    jmp_buf *stop; /* where cg_fail returns to */
    GxpResult result;
    const char *message;
    size_t error_offset;

    const char *source;
    size_t length;
    int fragment;
    int native;          /* the color goes to the output register in the form of the target */
    Syntax syntax;
    const Type *types[BASE_ARRAY+1][5][5];
};

/* Storage is zeroed and aligned for any object. */
void *cg_alloc(Cg *cg, size_t bytes);
void *cg_grow(Cg *cg, void *items, uint32_t count, size_t size);
CG_NORETURN void cg_fail(Cg *cg, const Token *at, const char *message);
/* Starts again with the changed hints. */
CG_NORETURN void cg_retry(Cg *cg);

Name *cg_name(Cg *cg, const char *text, size_t length);
int cg_is(const Name *name, const char *text);

/* Splits the source into tokens and runs the preprocessor. The list ends with TOKEN_END. */
void cg_tokenize(Cg *cg);
/* Tokens of a text without macros. Messages about them point at the token at. */
void cg_scan_text(Cg *cg, const char *text, size_t length, const Token *at, Tokens *out);
/* Scalars and vectors have no rows. A vector of one component is a scalar. */
const Type *cg_type(Cg *cg, Base base, unsigned rows, unsigned columns);
const Type *cg_array(Cg *cg, const Type *element, uint32_t count);
void cg_parse(Cg *cg);
/* One function of the standard library. */
Function *cg_parse_library(Cg *cg, const Tokens *tokens);
/* The value of a constant integer expression such as an array size. */
int64_t cg_constant(Cg *cg, const Expr *e);

#endif
