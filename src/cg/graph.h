#ifndef GXPUTILS_CG_GRAPH_H
#define GXPUTILS_CG_GRAPH_H

#include "cg.h"

/* Values in SSA form. A node computes a vector of up to four lanes. Operands
 * name every lane separately, so swizzles, constructors and partial writes
 * need no nodes of their own. */

typedef enum {
    OP_NONE,
    OP_CONSTANT,  /* one lane, value holds binary32 bits or an integer */
    OP_INPUT,     /* value is the index of the input */
    OP_UNIFORM,   /* value is the index of the uniform, lanes count through the whole variable */
    OP_INDEXED,   /* as OP_UNIFORM, operand 0 is an integer index scaled by stride */
    OP_TEXTURE,   /* value is the index of the sampler, operands coordinate and level or bias */
    OP_PHI,       /* one operand per predecessor of the block */
    OP_CONVERT,   /* from the base of the operand */
    OP_ADD, OP_MULTIPLY, OP_MAD, OP_MIN, OP_MAX,
    OP_DOT,       /* one lane, value is the number of lanes multiplied */
    OP_FRACTION, OP_FLOOR, OP_SINE, OP_COSINE, OP_RECIPROCAL, OP_INVERSE_ROOT, OP_ROOT, OP_LOG2, OP_EXP2, OP_DDX, OP_DDY,
    OP_COMPARE,   /* booleans, relation of operand 0 to operand 1 */
    OP_SELECT,    /* operand 0 is a boolean, 1 the value when true, 2 when false */
    OP_AND, OP_OR, OP_XOR, OP_SHIFT_LEFT, OP_SHIFT_RIGHT, OP_DIVIDE, OP_REMAINDER,
    OP_KILL       /* discards the fragment when operand 0 is true, no lanes */
} Op;

typedef enum { REL_EQ, REL_NE, REL_LT, REL_LE, REL_GT, REL_GE } Relation;
typedef enum { TEXTURE_PLAIN, TEXTURE_BIAS, TEXTURE_LEVEL, TEXTURE_GRADIENT, TEXTURE_PROJECTED, TEXTURE_SHADOW } Lookup;

/* A repeated lane is marked when the source selects it from a vector, which the SDK keeps apart from a widened scalar.
 * So is a lane that it selects from anything but the whole value of one node: from a changed variable or a constructor. */
typedef struct { uint32_t node : 16, lane : 12, negative : 1, absolute : 1, selected : 1, torn : 1; } Lane;
enum { LANE_LIMIT = 1<<12 };
typedef struct { Lane lane[4]; } Operand;

typedef struct {
    uint8_t op, base, width, count; /* count operands */
    uint8_t detail;                 /* Relation or Lookup, 1 for a constant that stands for a variable without a value and for the
                                     * conversion of a vector that a constructor has put together */
    uint8_t late;                   /* 1 belongs to the body of a library function, 2 is the factor of a normalized vector */
    uint16_t block;
    uint16_t begun;                 /* the nodes that existed when the first operand had been read, 0 if nobody asks */
    uint32_t statement;             /* the number of the statement that computes it */
    uint16_t arm;                   /* the part of the program that computes it, see Lower */
    uint8_t chosen;                 /* computed for one value of a selection only: 1 when uniforms decide, 2 for other conditions */
    uint32_t value;
    uint32_t offset, stride;        /* of OP_INDEXED, in lanes of the uniform */
    Operand *in;
    const Token *at;
} Node;

enum { NO_BLOCK = 0xffff };

typedef struct {
    LIST(uint16_t) from;
    uint16_t to[2];     /* NO_BLOCK when absent. Two exits need a condition. */
    Lane condition;     /* true takes to[0] */
    uint8_t sealed;     /* all predecessors are known */
} Block;

typedef struct {
    Name *name;         /* full name in the parameter table */
    Name *semantic;     /* NULL without one */
    const Type *type;   /* scalar or vector */
    const Token *at;
    uint32_t flags;     /* of its parameter */
} Interface;

typedef struct {
    Interface io;
    Operand value;
    uint8_t written;    /* lanes the program assigned */
    uint32_t assigned;  /* number of the last assignment to its variable */
} Output;

typedef struct {
    Variable *variable;
    Name *name;
    const Type *type;
    LIST(uint16_t) loads;   /* parts of the program that load it, where a part inside another one has its loads */
} Uniform;

typedef struct { uint32_t node; uint8_t count; Lane lane[4]; } Joined; /* a converted vector, and its lanes when they were converted before */
typedef struct { uint32_t at, width; Lane lane[4]; } Copy;           /* an input or uniform becomes the value of a variable when there are that many nodes */
typedef struct { uint32_t at; uint16_t block; Lane lane; } Look; /* components of a variable are selected when there are that many nodes */

typedef struct {
    LIST(Node) nodes;
    LIST(Look) looks;
    LIST(Lane) picks;   /* single components of variables that hold a texel */
    LIST(Lane) singles; /* single components of lookups themselves */
    LIST(Joined) rows;     /* vectors of halves from several values that are converted together */
    LIST(Copy) copies;
    LIST(Block) blocks;
    LIST(Interface) inputs;
    LIST(Output) outputs;
    LIST(Uniform) uniforms;
    LIST(uint16_t) arms;    /* the part around each value of a selection or body of a statement, one more than its number */
    uint16_t finish;    /* where several return statements of a color meet, otherwise NO_BLOCK */
} Graph;

/* Lowers the entry function. All calls are expanded. */
void cg_lower(Cg *cg, Graph *graph, const char *entry);
/* Whether only uniforms and constants decide about a value. */
int cg_is_steady(const Graph *g, Lane l, unsigned depth);
/* Whether part a of the program is b or lies around it. */
int cg_surrounds(const Graph *g, unsigned a, unsigned b);
/* The definition of a lane. */
static inline const Node *cg_node(const Graph *g, Lane l) { return g->nodes.items+l.node; }
static inline int cg_same(Lane a, Lane b) {
    return a.node == b.node && a.lane == b.lane && a.negative == b.negative && a.absolute == b.absolute;
}

#endif
