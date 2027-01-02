#ifndef GXPUTILS_CG_LOWER_H
#define GXPUTILS_CG_LOWER_H

#include "graph.h"

/* A typed value: one Lane for each scalar component of its type. A literal
 * without a suffix takes the base type of the value it is combined with. */
typedef struct {
    const Type *type;
    Lane *lanes;
    int literal;
} Value;

/* The value of one vector variable at the end of a block. */
typedef struct Definition {
    uint16_t block;
    Operand value;
    struct Definition *next;
} Definition;

typedef struct {
    uint8_t base, width;
    Definition *definitions;
} Cell;

typedef struct { uint16_t block, cell, node; } Pending;

/* Where break, continue and return go while a construct is being lowered. */
typedef struct Target {
    uint16_t leave, repeat;
    struct Target *outer;
} Target;

typedef struct {
    Cg *cg;
    Graph *graph;
    uint16_t block;          /* current block, NO_BLOCK behind a jump */
    const Token *at;         /* for messages */
    LIST(uint16_t) constants;
    LIST(Cell) cells;
    LIST(Pending) pending;   /* phi nodes of blocks with unknown predecessors */
    Target *target;
    uint16_t finish;         /* where return goes */
    Variable *result;
    unsigned depth;
    int late;                /* as in Node */
    uint32_t begun;          /* as in Node */
    uint32_t statement, statements; /* the current one, and how many there were */
    LIST(uint16_t) arms;     /* the part around each value of a selection or body of a statement, one more than its number */
    uint16_t arm;            /* the current one, 0 outside */
    uint32_t stores;         /* assignments so far */
    const Variable *output;  /* whose parts become outputs */
    uint32_t flags;          /* of the parameter that is taken apart */
    uint8_t chosen;          /* as in Node */
} Lower;

typedef struct {
    Op op;
    Base base;
    unsigned width, count;
    uint8_t detail;
    uint32_t value, stride;
    Operand in[4];
    const Token *at;
} Request;

Operand lower_emit(Lower *l, const Request *request);
/* Component-wise operation on values that already have one type, row by row for matrices. */
Value lower_each(Lower *l, Op op, const Type *type, const Value *args, unsigned count, uint8_t detail, const Token *at);
Value lower_convert(Lower *l, Value v, const Type *type, const Token *at);
/* The type both operands of an operator are converted to. */
const Type *lower_common(Lower *l, const Value *a, const Value *b, const Token *at);
Value lower_binary(Lower *l, uint32_t op, Value a, Value b, const Token *at);
Value lower_number(Lower *l, Base base, uint32_t bits, int literal);
Value lower_new(Lower *l, const Type *type);
/* Rows of a matrix and elements of an array, or one component of a vector. */
Value lower_element(Lower *l, Value v, uint32_t index);
int lower_is_constant(const Lower *l, Lane lane, uint32_t *bits);

/* Choice between overloads. Arguments are compared from left to right, and the
 * first one that fits one candidate better than another decides. */
enum { MAX_ARGUMENTS = 64 };
typedef struct {
    const Value *args;
    unsigned count;
    uint8_t cost[MAX_ARGUMENTS];
    unsigned ties, exact;    /* candidates as good as the best one, candidates that fit an untyped first argument */
    int adapted;             /* base type an untyped first argument may take, or -1 */
    uint32_t best, exact_id;
} Overload;
void overload_start(Overload *o, const Value *args, unsigned count);
void overload_offer(Lower *l, Overload *o, const Type *const *parameters, uint32_t id);
/* The id of the only best candidate. Fails without one. */
uint32_t overload_finish(Lower *l, const Overload *o, const Token *at);

/* Looks a call up in the standard library. Returns 0 when the name is unknown,
 * 1 with the value of the call, or 2 with a function to expand. */
int lower_intrinsic(Lower *l, const Expr *call, Value *args, unsigned count, Value *result, Function **function);

#endif
