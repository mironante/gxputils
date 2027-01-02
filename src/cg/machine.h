#ifndef GXPUTILS_CG_MACHINE_H
#define GXPUTILS_CG_MACHINE_H

#include "cg.h"

/* Machine instructions with physical registers. Unified registers are counted
 * in 32-bit words, where a half vector puts two lanes into each word. The
 * internal registers i0..i2 hold four lanes. */

typedef enum {
    BANK_NONE, BANK_PA, BANK_SA, BANK_OUTPUT, BANK_TEMP, BANK_INTERNAL, BANK_PREDICATE, BANK_INDEX,
    BANK_CONSTANT,  /* value holds the bits wanted in every lane */
    BANK_IMMEDIATE, /* value[0] */
    BANK_SPECIAL    /* index is a register number of the special bank */
} Bank;

/* Lane selectors. Some operands can also select the constants. */
enum { LANE_X, LANE_Y, LANE_Z, LANE_W, LANE_0, LANE_1, LANE_2, LANE_HALF, LANE_NONE };

/* The first eight are the codes of VPCK. */
typedef enum {
    FORMAT_U8, FORMAT_S8, FORMAT_O8, FORMAT_U16, FORMAT_S16, FORMAT_F16, FORMAT_F32, FORMAT_FX10,
    FORMAT_U32, FORMAT_S32
} Format;

typedef enum {
    MOP_NOP, MOP_BRANCH, MOP_KILL, MOP_DEPTH,
    MOP_MOVE, MOP_PACK, MOP_CHOOSE, /* CHOOSE compares source 0 with zero */
    MOP_MUL, MOP_ADD, MOP_FRACTION, MOP_DDX, MOP_DDY, MOP_MIN, MOP_MAX, MOP_DOT, /* in the order of VMUL */
    MOP_MAD, MOP_RCP, MOP_RSQ, MOP_LOG, MOP_EXP,
    MOP_TEST,       /* relation of source 0 to source 1, detail is a TestKind */
    MOP_AND, MOP_OR, MOP_XOR, MOP_SHL, MOP_ROL, MOP_SHR, MOP_ASR,
    MOP_SAMPLE,     /* coordinate, sampler words, level or gradients */
    MOP_LOAD, MOP_STORE,
    MOP_LABEL,      /* where a branch goes to, no instruction */
    MOP_EITHER,     /* an OR of two registers. MOP_OR is a copy until it is formed */
    MOP_ADDRESS     /* a short integer times a small number of bytes and an address */
} MachineOp;

typedef enum { TEST_COMPARE, TEST_ADD, TEST_MUL, TEST_AND, TEST_MIN, TEST_MAX } TestKind;

/* Predicates in the order of the wide field. */
enum { WHEN_ALWAYS, WHEN_P0, WHEN_P1, WHEN_P2, WHEN_P3, WHEN_NOT_P0, WHEN_NOT_P1 };

typedef struct {
    uint8_t bank, negative, absolute;
    uint8_t indexed;    /* 1 or 2 adds the register index1 or index2 */
    uint8_t inverted;   /* of a bit operation */
    uint8_t lane[4];    /* LANE_NONE where the result does not care */
    uint16_t index;     /* of a constant: one more than the slot that has to be taken, or 0 */
    uint32_t value[4];
} Source;

typedef struct {
    uint8_t bank, mask, indexed;
    uint16_t index;
} Destination;

typedef struct {
    uint8_t op;
    uint8_t to, from;   /* formats of the result and of the sources */
    uint8_t relation;   /* Relation of a test, or of source 0 to zero in MOP_CHOOSE */
    uint8_t detail;     /* lanes of a DOT, TestKind, Lookup, 1 for bytewise CHOOSE, address mode of a LOAD */
    uint8_t when;
    uint8_t dual;       /* issued together with the instruction behind it */
    uint8_t scaled;     /* PACK maps integers to 0..1 */
    uint8_t matrix;     /* DOT with a row of a uniform or attribute matrix */
    uint8_t edge;       /* plain copy of an input or uniform to an output */
    uint8_t sync;       /* pixels of a quad meet here: of a branch, or of a derivative behind one, where the word before it says so */
    uint8_t row;        /* place in the vector */
    uint16_t vector;    /* not zero for parts of a vector, which keep their order */
    uint8_t trails;     /* the second half of a uniform color, which does not move in front of a matrix product to join the first one */
    uint8_t dimension;  /* of a SAMPLE: 0 for 1D, 1 for 2D, 2 for cubes */
    uint8_t halved;     /* SAMPLE with a half coordinate */
    uint8_t shadow;     /* SAMPLE of the four texels around a place and their weights */
    uint8_t width;      /* lanes that a SAMPLE has to deliver */
    uint8_t count;      /* words of a LOAD */
    uint32_t target;    /* of a branch, index of an instruction */
    Destination dst;
    Source src[3];
} Instruction;

typedef LIST(Instruction) Instructions;
typedef LIST(uint64_t) Words;

/* Whether the instruction, or the pair that begins with it, has an encoding. */
int cg_encodes(Cg *cg, const Instruction *in, int secondary);
/* Encodes one stream with its repeats, waits, phases and scheduling bits. */
void cg_encode(Cg *cg, const Instructions *stream, int secondary, Words *out);

/* A float as the bits of a half, rounded like the SDK does. */
uint32_t cg_half(uint32_t bits);

#endif
