#ifndef GXPUTILS_CG_TERMS_H
#define GXPUTILS_CG_TERMS_H

#include "graph.h"
#include "machine.h"

/* Vector operations, the form between the graph of lanes and the machine
 * instructions. An operand names one term, selects its lanes and may take
 * constants for some of them. */

/* A block with derivatives has a second branch in front of it. When both values have such a block, the first one leaves with a
 * false predicate, and the way around it with a true one. */
typedef enum { RELAY_JUMP, RELAY_LABEL, RELAY_LAST, RELAY_FALSE, RELAY_TRUE, RELAY_LEAVE, RELAY_MIDDLE, RELAYS } Relay;

typedef enum {
    TERM_INPUT, TERM_UNIFORM, TERM_LITERAL, TERM_QUERY, /* leaves: a varying, a row of a uniform, constants, a texel of an iterator */
    TERM_SAMPLE,    /* a texel that the program reads: the coordinate and the level or bias */
    TERM_JOIN,      /* one lane from every operand */
    TERM_COPY,      /* the operand as it is */
    TERM_ONE,       /* the operand with modifiers or constant lanes */
    TERM_MUL, TERM_ADD, TERM_MIN, TERM_MAX, TERM_MAD, TERM_DOT,
    TERM_IF_EQ, TERM_IF_NE, TERM_IF_LT, TERM_IF_LE, /* the second operand when the first one has this relation to zero, else the third */
    TERM_FRACTION,  /* the first operand without the floor of the second */
    TERM_FLOOR, TERM_SIN, TERM_COS, /* before the rewriting only, as TERM_SQRT */
    TERM_DDX, TERM_DDY,
    TERM_SHADOW,    /* what the weights of four texels give when these are larger than a number: the texels, the weights and the number */
    TERM_SQRT, TERM_RCP, TERM_RSQ, TERM_LOG, TERM_EXP,             /* one lane, behind the rewriting */
    TERM_PACK,      /* the parts of one output, which are evaluated together */
    TERM_KEEP,      /* the place in the order where an output gets a value that was computed before */
    TERM_TEST,      /* sets the predicate of a discard from two single lanes */
    TERM_GUARD,     /* the second operand, over which the third one is computed when the test in the first one says so */
    TERM_MASK_EQ, TERM_MASK_NE, TERM_MASK_LT, TERM_MASK_LE, TERM_MASK_GT, TERM_MASK_GE, /* not zero when the first operand has this relation to the second.
                     * A third one is the mask of the part of the condition that is tested before it, and `when` tells what that has to be */
    TERM_JUMP, TERM_LABEL, /* leaves the program for a label under the condition `when`, and that place */
    TERM_SLOPES,    /* the derivatives of a coordinate along both axes, two lanes each */
    TERM_SET,       /* gives the predicate a constant value, true when the relation is REL_EQ */
    TERM_KINDS
} TermKind;

typedef struct Term Term;
enum { GATHER_TEXELS = 3, GATHER_VECTOR };
typedef struct Web Web;
struct Item;

/* The bank of a single lane that may lie in an internal or in a unified register. */
enum { BANK_ANY = BANK_SPECIAL+1 };

/* The last search that has come to a term, so that it goes through shared operands only once. */
typedef struct {
    const Term *of, *found;
    uint32_t walk;
    unsigned depth;
} Visit;
typedef struct { const Term *of; uint32_t walk; } Search;

typedef struct {
    Term *of;
    uint8_t lane[4];    /* LANE_X to LANE_W, or a constant from LANE_0 on */
    uint8_t negative, absolute;
    uint8_t unified;    /* read from the unified registers and not from an internal one */
    uint8_t cut;        /* a new copy of the leaf is loaded for this use and those behind it */
    uint8_t moved;      /* a permutation that came from an operand */
    uint8_t arranged;   /* the copy already has the lanes in the order of the operand */
    Web *copy;          /* internal copy of a leaf */
    uint8_t selected;   /* the source selects these lanes from a vector */
    uint8_t torn;       /* and that is not the whole value of a variable or an operation, 2 when a constructor has put it together, 3 when it is converted as a whole */
} Use;

/* How the comparisons of a condition are joined when a predicate alone cannot do it. Each of them gives a flag, a word with 1 or 0.
 * An operand of a join is the number of a comparison, FLAG_JOIN and that of a join, or FLAG_UNIFORM and that of a uniform. */
enum { FLAG_PARTS = 8, FLAG_JOIN = 16, FLAG_UNIFORM = 32 };
typedef struct {
    uint8_t either;     /* or, else and */
    uint8_t after;      /* the comparison behind which it is computed */
    uint8_t in[2];
    uint32_t age;
} FlagJoin;
typedef struct {
    unsigned parts, count, uniforms;
    int turned;         /* the condition holds when the result is zero */
    FlagJoin joins[2*FLAG_PARTS];
    Use uniform[FLAG_PARTS], ones, zero;
    uint8_t order[2*FLAG_PARTS]; /* in which the joins are computed */
    Web *part[FLAG_PARTS], *join[2*FLAG_PARTS];
} Flags;
/* What a comparison is in a condition of several ones. */
typedef struct {
    uint8_t when;       /* the predicate has to be so in front of it */
    uint8_t flag;       /* its number in `flags` */
    Flags *flags;
} Part;
struct Term {
    uint8_t kind, base, width, count;
    uint8_t flag;       /* see Part */
    Flags *flags;
    uint8_t lanes;      /* multiplied by a dot product, or of the coordinate of a texel */
    uint8_t falling;   /* 1 for lanes that are written beside those of a texel, 2 if the last ones come first */
    uint32_t part;     /* of a lookup in a value of a selection or behind a branch: where it stands, 0 for others */
    uint8_t lookup;     /* of a texel, whose leaf is the uniform with the sampler */
    uint8_t relation, compared, when, kills; /* of a test, see Test. compared is a TestKind */
    uint8_t tested;     /* a test needs it, so it is there before the discard */
    uint8_t retyped;    /* a texel of halves that becomes a float where an operation reads it */
    uint8_t branch;     /* computed for one value of a selection */
    uint8_t alone_at;   /* one more than the lane of a color that this selection provides on its own */
    uint8_t guards;     /* of a test: for operations and not for a discard */
    uint32_t body;      /* of a selection by an if statement: the place of the first value that the statement computes */
    uint8_t both;       /* the statement has an else */
    uint8_t returned;   /* the statement returns the values as colors */
    uint8_t owned;      /* of a guarded value: nothing else reads the varying that it replaces */
    struct Term *nest;  /* of a statement inside of a block: the statement around it */
    uint8_t arranged;   /* the statements in its blocks have their registers */
    uint8_t carries;    /* of a guard: it copies lanes of a computed value over a variable */
    struct Term *fills; /* of a selection: the guard that puts one of its values together for it, see swap_lanes */
    struct Term *guard; /* of a mask: the test that does the same comparison */
    struct Term *repeated; /* the copy of a mask in all lanes, which selections share */
    uint8_t bytes;      /* a mask of one byte that a selection of one lane reads */
    uint8_t masked;     /* of a selection: one lane decides for all */
    uint8_t judged;     /* the condition of such a selection */
    uint32_t product;   /* where the product of a sum stood */
    uint8_t ahead;      /* one lane that is computed in front of a selection for what stands behind it */
    uint8_t yields;     /* a number that leaves its internal register to a vector */
    uint8_t spilled;       /* a factor of a color that waits in unified registers until the other one is there */
    Term *lends;           /* the other factor of a color: a variable is loaded into its register for both */
    uint8_t lent;          /* its register has held the whole variable, of which it keeps the last lane */
    Term *leads;        /* the color whose first lanes are written in front of this value */
    uint8_t led;        /* which lanes of it, all that are copied when that is 0 */
    uint8_t holds;      /* of such a color: operations below it read the copies of its variables */
    uint8_t opened;     /* it has lanes before its operations write theirs */
    uint8_t minus;      /* a product with the negative term of a distributed difference, which is its first factor */
    uint8_t gathers;    /* put together from operations of the source that read the same texels */
    const struct Term *like, *before; /* the operand that this product shares with another one, and that product */
    const struct Term *reader; /* the operation of the main program that reads this value of the secondary program first */
    uint8_t taken;      /* an operation with constants of the vector in its last lanes, or the copy of its uniform. They read the first lane where they give nothing */
    uint8_t raised;     /* a product of uniforms that was made for the operation that reads it */
    uint8_t added;      /* the lane of a vector, counted from one, that this operation on uniforms gives, or a sum that takes this product of uniforms. It lies in the same lane of a register pair */
    uint8_t aside;      /* a copy that gives an operand of a multiply-add its constants, which is made right before it or behind the secondary program */
    uint8_t loose;      /* of a converted lane: the one beside it is written as well when nothing lies there */
    Term *under;        /* the value whose register this copy completes, which is computed before it */
    Term *mate;         /* the other operand, whose register has the only copy of a variable that both read */
    uint8_t upper;      /* a copy to the second word of a register pair, which a uniform may lie in already */
    uint8_t parted;     /* the first value of a guard, of which each half is copied in front of the operation that replaces it */
    uint8_t reread;     /* operands that are read for it behind the last of these selections */
    uint8_t mask_lane;  /* one more than the lane in which a mask is computed */
    uint8_t moves;      /* of a copy into the first lane: by a move (1) or for the word (2), of a value of a selection to the lanes that it reads (3),
                         * or of a half that becomes a float (4) */
    uint8_t spread;     /* a copy of one uniform lane to all lanes that may stay in the register of that lane */
    uint8_t folded;     /* the test includes a sum or product, whose literals come from the pool */
    uint32_t turn;      /* one more than the number of the first test that needs this value */
    uint8_t doubles;    /* a product that a sum computes again while others still read it */
    Term *jump, *exit;  /* of a guarded value: what leaps over its operations, and where. The latter also of the jump itself */
    Term *leave, *other;    /* when both values have a block: the jump behind the first one and the place of the second one */
    uint8_t shadowed;   /* a lookup of the four texels around a place and their weights */
    Term *around;       /* the lookup whose weights this is */
    Term **relays;      /* what stands around blocks with derivatives, see Relay */
    uint8_t sync;       /* of a jump, as in Instruction */
    uint8_t picked;     /* lanes of a lookup that the source selects from a variable */
    uint8_t steep;      /* a lookup that needs derivatives, because more than uniforms decide about it */
    uint8_t settled;    /* a texel whose coordinate only became a plain varying when its sum was folded */
    uint8_t rewrites;   /* a copy of lanes to their own places that is kept */
    uint8_t flips;      /* lanes of a row of ones that are negated behind the copy */
    uint8_t replicated; /* a lane that a color repeats and its constant, whose operands repeat their lanes unless they are xyz1 */
    uint8_t weighs;     /* registers of a uniform value when the main program is ordered, see note_weights */
    uint8_t changes_position; /* a uniform value that is added to an attribute for the position */
    uint32_t readers;   /* operations of both programs that read this value, see note_weights */
    Term *old_product;  /* the product of others that this sum computes again */
    uint8_t numbered;   /* the operations below it have their numbers, see note_needs. The searches there leave no other mark in place */
    uint8_t bound_up;   /* it needs the first one of two operations, see note_bound */
    uint8_t begun;      /* lanes of an operation on two numbers whose operands have been evaluated */
    uint8_t held;      /* it comes behind such an operation that is not complete yet */
    uint8_t put_out;    /* an output has a lane of it */
    uint8_t needed;     /* the second one of two operations needs it, see are_near */
    uint8_t set_aside;  /* a copy that frees an internal register, see put_aside */
    uint8_t floated;    /* one more than the hint that made a float of it */
    uint32_t station;   /* its place in the list of operations while pairs are formed */
    uint32_t sequence;  /* its number in this list, by which the next attempt finds it */
    struct Term *partner; /* the clamp that follows this one, which goes to an output */
    uint32_t need;      /* the operation that reads it first when the program is evaluated, counted from one */
    uint32_t rank;      /* one more than the place among the values that the main program reads from the secondary one */
    uint8_t stored;     /* computed into unified registers and then read like a variable */
    uint8_t summed;     /* a dot product that was a sum of products */
    uint8_t widens;     /* a texel of halves that an operation on floats reads */
    uint8_t common;     /* a varying that several operations read as halves, which is loaded once */
    uint8_t merged; /* a copy that has the constants of a vector between its lanes */
    uint8_t built;      /* a vector of variables that is put together there */
    Term *viewed;       /* the texel that this term is one lane of */
    uint8_t live;       /* mask of the lanes that are read */
    uint8_t secondary;  /* computed once per draw, a uniform for the main program */
    uint16_t leaf;      /* index of the input or uniform */
    uint32_t row;       /* of a uniform, counted through arrays */
    uint32_t place;     /* order of evaluation in the source */
    uint8_t late;       /* as in Node */
    uint8_t rehosted;   /* a join that would lie over a varying which is loaded */
    uint8_t kept;       /* the operands stay in this order */
    uint8_t within;     /* a float in place of a half, which only an internal register holds */
    uint8_t sides;      /* a color with one computed lane: 1 its register pairs are packed from where they lie, 2 it is put together as a whole,
                         * 3 its second pair, 4 a row of the secondary program for it, with constants of the hardware,
                         * 5 a single lane for it, 6 a row without such constants. The lanes of a row are copied one by one */
    uint8_t integers;   /* its lanes that are moved as integers */
    uint8_t like_at;    /* one more than the place that the operand like takes when the product before comes first */
    uint8_t unfused;    /* does not join a product */
    uint8_t firm;       /* a product that a discard has read as a whole: no sum takes it in */
    uint8_t nested;     /* one operation of two lanes inside a coordinate, which reads its literals from the pool */
    uint8_t triple;     /* one number for the first three lanes of a vector */
    uint8_t lifts;      /* one number that is computed in the third lane of an output and copied to the first two */
    uint8_t copied_last;     /* a row whose last lane is copied behind the operation that gives the others */
    uint8_t gathered;   /* literals that are put together in the secondary program, the second one from the hardware constants (2),
                         * or lanes of two texels that share a register (GATHER_TEXELS, of a vector of the source GATHER_VECTOR), and the copies for that */
    uint8_t lifted;     /* an operation on halves that is one on floats to share an instruction */
    uint8_t number;     /* of a pair of lanes that are copied for one operation, from one */
    uint8_t spot[2];    /* where the lanes of a pair lie that are not neighbours */
    uint8_t origin;     /* the lane of a texel, counted from one, that became the first operand of a pair in another place */
    uint8_t floats;     /* only operations on floats read a pair of halves */
    uint8_t adjoined;   /* a pair that was two neighbouring lanes of a vector */
    uint8_t torn;       /* the first three lanes of a vector whose last one is computed between them (1), and that lane (2), or such a lane without the vector (3),
                         * a vector whose last lane only passes through (4), and a pair of equal lanes at the end of the color (5), see split_color */
    uint8_t ready;      /* the operands of its joined clamps are there */
    uint8_t abreast;    /* two numbers that a vertex program clamps beside each other, and clamps that read them */
    uint8_t paired;     /* two operations on single lanes, 2 inside of another pair, 3 when the source has a vector whose lanes are read one by one */
    Term *beside;       /* the other lane of a coordinate, whose operands give those of this one their places */
    uint8_t whole;      /* computed by one instruction even if it is an output */
    uint8_t color;      /* writes lanes of the color */
    uint8_t half;       /* the operation works on halves */
    uint8_t formed;     /* half is known */
    uint8_t reversed;   /* the first operand is evaluated behind the second one, which was first in the source */
    uint8_t mirrored;   /* a difference whose operands are stored the other way round for its sign */
    uint8_t fused;      /* of a sum of floats with a product of halves, which was the first (1) or second (2) operand */
    uint8_t extended;   /* a dot product of halves with two lanes and a zero */
    uint8_t last;       /* other lanes of the color are computed behind it */
    struct Item *item;  /* see rewrite.c */
    uint32_t bits[4];   /* of a literal */
    Use in[4];

    /* selection */
    uint8_t direct;     /* computed by parts into output registers */
    uint8_t split;      /* computed by parts into unified registers */
    uint8_t halved;     /* an approved multiply-add of leaves, see select.c */
    uint8_t turned, shaped;
    uint8_t inside;     /* a join that stays in an internal register */
    uint8_t beside_last; /* of a join: the other factor of a number beside the last lane of a variable. Its halves have registers of their own */
    uint8_t shares_last; /* of a join of uniforms: others read its last lane, but nothing else the first ones, so that it needs no register of its own */
    uint8_t starts;     /* a test that is the first part of a condition */
    uint8_t branches;   /* a test in front of a branch */
    uint8_t loads;      /* of such a join: one more than the operand of its operation on three lanes that is loaded into it with the last lane */
    uint8_t outside;    /* a join that never is internal */
    uint8_t own;        /* not computed into the join that reads it */
    uint8_t through;
    uint8_t pooled;         /* a joined vector whose constants all come from the literal pool */
    uint8_t narrow;     /* one lane of vectors, which is not widened */
    uint8_t twin;       /* one of the two products that a distributed factor gave */
    uint8_t alike;      /* one lane of an operation of vectors whose lanes are equal */
    uint8_t doubled;    /* one lane that a dot product of two lanes reads twice */
    uint8_t shares;     /* the one that it adds is loaded for the product with one that reads it as well */
    uint8_t shadow;     /* one lane that takes an internal register from the vectors although it may lie in a unified one */
    Web *pair;          /* its copy in both lanes, and the step that writes it */
    Web *phantom;       /* a copy that takes part in the choice of internal registers only, and the last term that would read it */
    const Term *chosen;     /* the selection that reads this row, three or four lanes of a uniform */
    const Term *ghost;      /* the comparison that had a copy of it before another value needed the register */
    uint32_t phantom_ends;
    uint32_t gives_way;     /* one more than the place where another value takes the register that it would have had, see drop_attribute and hold_register */
    uint32_t returns;      /* until this operation a variable would have been loaded beside the vector */
    uint32_t pair_at;
    uint8_t exchanged;      /* its readers put the lanes in order */
    uint8_t behind;         /* how the last two lanes of a color, from two uniforms, are moved: by a pack of both (2 when the second one
                             * is its first source) or one after the other (3) */
    uint8_t wide;       /* equal lanes are computed in all places */
    uint8_t single;     /* also read as a single lane */
    uint8_t numeric;    /* adds the product of two numbers to a vector, see adds_number */
    uint8_t widened;    /* the number of lanes in which a single one is computed */
    uint8_t apart;      /* does not take the register of its operand */
    uint8_t beyond[2][2]; /* the lanes z and w of the row that the operands of its part would read */
    uint8_t aligned;    /* in the secondary program: 1 the part of a row that one register pair of the color reads, 3 a value of one lane there, 2 a row that the upper pair reads */
    uint8_t issued;
    uint32_t at;        /* position in the evaluation order */
    uint8_t tall;           /* its height is known */
    int height;             /* the longest way to the end of the program in operations, while terms are ordered */
    int32_t label;
    int32_t solo;           /* the same when each of two operations that are one by now is computed on its own */
    LIST(Term *) users;

    uint8_t rooted;     /* written to output registers from first on */
    uint8_t packed;     /* an operand of a TERM_PACK */
    uint8_t alone;      /* also the only part of another output */
    uint8_t position;   /* register in the output of the pack */
    uint8_t waits;      /* of a join: parts that are not computed yet, of a part: only its copy is read */
    Term *pack;
    uint8_t edge;       /* a half of a plain copy of an input or uniform */
    uint8_t constant;   /* where the literal of a copy comes from, see ConstantSource */
    uint8_t lone;       /* the only lane of an output */
    uint8_t sampled;    /* one lane of a coordinate */
    uint8_t placed;     /* one lane of a color or of a value that a statement changes */
    uint8_t difference;     /* of two values that are compared, which stay sums of their own */
    uint8_t resolved;       /* a selection whose operands are in their final form */
    uint8_t typed;          /* a copy of two halves that is not made as one word */
    uint8_t reversed_dot;   /* a dot product whose texel became the second operand */
    uint8_t sparse;         /* only the lanes in `live` are written. 1 for a color whose lanes do not lie between those of a variable, 4 for a scalar operation that gives a constant in lane w as well */
    uint8_t again;          /* lanes of a predicated operation that repeat others, and the lanes that they repeat */
    uint8_t repeats[4];
    struct Term *after;     /* what is computed before it although it does not read that */
    uint8_t capped;     /* a join that is an output together with the hardware constants behind it */
    uint8_t inner;      /* not the beginning of its output */
    uint8_t slot;       /* one more than the slot of the constant bank when only that will do */
    uint16_t first;
    Term *target;       /* the join this value is computed into, from lane shift on */
    uint8_t shift;
    Web *web, *rest;    /* rest holds the third lane when that one is internal */
    Web *uniform;       /* of an internal value of the secondary program: its copy for the main program */
    Term *texel;        /* the texel of which this term is several lanes */
    Term *view[16];      /* of a texel: its single lanes, which are loaded on their own */
    uint32_t walks;     /* searches that began with this term or looked for it */
    Visit visit, issue, plain; /* by the last search, by the last one that puts operations in order, and by one inside of another */
};

/* One lane of a term. */
typedef struct { Term *of; uint8_t lane, negative, absolute, selected, torn; } Ref;

typedef struct {
    Ref lane[4];
    uint8_t width;
    uint16_t output;    /* index into the outputs of the graph */
    uint8_t first;      /* its first lane there */
    uint8_t side;       /* operand of a test */
    uint16_t test;      /* one more than the test that reads it, 0 for outputs */
} Result;

/* A part of the condition of a discard. The fragment survives when the predicate is set behind the last part. */
typedef struct {
    uint8_t relation;   /* that the operands of a surviving fragment have */
    uint8_t when;       /* tested only if the parts before it have left the predicate like that */
    uint8_t last;       /* the fragment is discarded behind it */
    uint16_t statement; /* number of the discard in the source */
    uint32_t place;     /* node of the comparison */
} Test;

/* A term that is written to registers of the output bank, beginning with first. */
typedef struct {
    Term *term;
    uint16_t first, output;
} Root;

/* A virtual register: a leaf, the value of a term or a copy of a leaf. */
struct Web {
    uint8_t flag;       /* the word of a condition, in any register */
    uint8_t bank;           /* BANK_INTERNAL, BANK_NONE for unified registers that are not placed yet, BANK_ANY, or a fixed bank */
    uint8_t words;
    uint8_t coordinate;     /* of a texel */
    uint8_t copied;         /* the second operand of a test, which takes what all other values leave */
    uint8_t parted;         /* the lanes z and w lie apart, in the registers from upper on in upper_bank */
    uint8_t upper_bank;
    uint8_t literal;        /* in the literal pool */
    uint8_t parts;          /* a pair of lanes from a vector of constants that a selection reads by halves */
    uint8_t even;           /* there from an even register on */
    uint8_t half;           /* two lanes in every register */
    uint8_t held;           /* lanes of the texel that are lanes of the color */
    uint8_t loaded;         /* the secondary program reads it from a buffer */
    uint8_t result;         /* the color of a fragment */
    uint8_t moved, place[4];    /* of a copy: where the lanes lie */
    Web *over;              /* the varying whose register this value takes */
    uint8_t raw;            /* an attribute as it lies in memory: 1 two lanes in every register, 2 four of them */
    Web *tail;              /* the weights behind the texels of a shadow lookup */
    int8_t apart;           /* its first lane counted from that register */
    uint8_t covered;        /* lanes that are there already */
    Web *twin[2];           /* a row that the main program reads from two register pairs, which are lanes of these webs */
    uint8_t twin_at[2];     /* from these lanes on */
    uint8_t part;           /* the lower (1) or upper half (2) of a row */
    uint8_t last;           /* a row that is put together from such halves, which have their places before */
    uint8_t done;           /* lanes of a join that have been copied */
    uint8_t lanes;          /* that any step writes */
    uint8_t used, placed, listed;
    uint8_t under;          /* a varying whose place the color takes */
    uint8_t phantom;        /* only takes part in the choice of internal registers */
    const Web *host;        /* the copy of a varying whose register can take these lanes as well */
    const Web *whole;       /* the vector that this lane was split from */
    uint8_t chained;        /* results of a function that another function reads */
    uint8_t row;            /* four lanes that functions write one by one */
    uint8_t either;         /* a unified value that an internal register can hold as well when that makes a pair */
    uint8_t third;          /* the last lane of a value of three lanes, on its own */
    uint8_t room;           /* words that the iterator writes */
    uint8_t settled;        /* pairs of uniform lanes that the secondary program has arranged, 2 when these are in order, 3 a row for a selection */
    uint16_t sampler;       /* one more than the uniform whose sampler words it holds */
    uint16_t index, upper;
    uint16_t home;          /* one more than the output register of a BANK_ANY value that belongs there */
    uint32_t born, dies;    /* time of the first write and of the last read */
    uint32_t written;       /* one more than the step that writes it first before steps move to form pairs */
    const Term *term;
    const Term *choice;     /* the selection that the arranged pairs are for */
};

/* Hardware constants, an immediate zero, or the literal pool from an even register on. */
typedef enum { CONSTANT_ANY, CONSTANT_BANK, CONSTANT_ZERO, CONSTANT_POOL } ConstantSource;

typedef struct {
    Web *web;               /* NULL for hardware constants */
    uint8_t lane[4];        /* by lane of the destination, LANE_NONE where it is not read */
    uint8_t behind[3];      /* selectors behind the last written lane, which have no effect */
    uint8_t gap[4];         /* those of lanes in front of it that are not written, when these name another lane than the first one */
    uint8_t filled;         /* they also apply to a constant */
    uint8_t at;             /* the lane of the vector that a single operation gives, counted from one, or 0 */
    uint8_t natural;        /* these selectors are those of their own lanes, or the first one of the register (2), also in front (3) */
    uint8_t before;         /* the lane below the written one selects lane z of a variable, also of an internal copy (2), or the same lane (3) */
    uint8_t lowest;         /* or the first one of an output that begins with the second lane */
    uint8_t second;         /* the second operand of the operation, its swizzle is one of a table */
    uint8_t swapped;        /* it would go second beside a plain one */
    uint8_t negative, absolute, used;
    uint8_t uniform;
    uint8_t immediate;      /* value[0] is part of the instruction */
    uint8_t slot;           /* of the constant bank, one more than its number, or 0 */
    uint8_t scalar;         /* a literal beside one lane in all places */
    uint32_t value[4];
    Web *beside;        /* the last lane is lane beside_lane of this input, whose register follows */
    uint8_t beside_lane;
} Read;

/* An instruction with virtual registers. */
typedef struct {
    uint8_t op;             /* MachineOp */
    uint8_t to, from;       /* formats */
    uint8_t relation, detail, when, dual, matrix, dimension;
    uint8_t mask;           /* lanes of the web that are written */
    uint8_t broad;          /* the last one is computed as well, but nothing reads it */
    uint8_t predicate;      /* that a test sets */
    uint8_t edge;           /* a copy between inputs and outputs, which no other instruction joins */
    uint8_t alone;          /* never half of a pair */
    uint8_t scaled;         /* as in Instruction */
    uint8_t shadow;         /* as in Instruction */
    uint8_t silent;         /* stands for a row that the load in front of it gives as well */
    uint8_t sync;           /* as in Instruction */
    uint8_t kept;           /* copies a value to its output, nothing if it is there already */
    uint8_t row;            /* place in the vector */
    uint16_t vector;        /* one more than the output whose part it computes */
    uint8_t joined;     /* the lane of an output that is computed beside a copied one, 0 for others */
    uint8_t twin;           /* a copy of two lanes from two registers */
    uint8_t remains;        /* the last lane of a vector whose first two lanes go to a register of their own, see split_operation */
    uint8_t single;         /* a product with one that stands for its first operand */
    uint8_t turned;         /* a mad with exchanged factors */
    uint8_t arranged;       /* a mad with the factors in their final order */
    uint8_t padded;         /* a dot product with fewer lanes than the instruction, 2 when the last selector names a lane */
    uint8_t rest[4];        /* of halves: the written lanes that the four lanes of the readers name, see cg_form */
    uint16_t base;          /* one more than the register that names the destination, or 0 */
    Web *web;
    Web *ends[2];           /* copies that keep their registers until here */
    uint8_t apart;          /* its operands keep their registers a step longer */
    Read in[3];
    const Term *term;
    const Term *exit;       /* label of a branch */
    uint32_t time;
} Step;
typedef LIST(Step) Steps;
typedef LIST(Term *) TermList;

/* A texture that is read before the program starts, or by the program. */
typedef struct {
    uint16_t sampler, input;    /* the uniform with the sampler and the input with its coordinate */
    uint8_t lookup, width;
    Term *term;
    uint16_t number;
    uint16_t judged, uses;  /* turn among the texels that conditions read, and how often it is read */
    uint8_t chosen;         /* an arm of a selection as it is */
} Query;

typedef struct { uint32_t word[4]; } Descriptor;
typedef struct { uint32_t slot, bytes; } Buffer;
/* A row that the main program loads from an array in a buffer: its lane there, those of an element, and the lane of the attribute with the index. */
typedef struct { uint32_t uniform, offset, stride, input, lane, number; Term *term; } Indexed; /* number: the attribute has floats */
typedef struct { const Term *leaf; unsigned lane; } Early;
typedef struct { uint32_t place, opens; int wide; } Cut;    /* a selection, what decides it, and whether it is one of vectors */

typedef struct { Use value; uint32_t place; uint8_t width; } Converted;
enum { READ_PLAIN = 1, READ_FLOAT = 2, READ_HALF = 4, READ_HERE = 8, READ_BEFORE = 16, READ_LATER = 32 }; /* the last two: a texel becomes a float in the statement that reads it, or in an earlier one */

/* A row of the parameter table. */
typedef struct {
    const Name *name;
    uint32_t flags, count;
    int32_t resource;
} Record;

typedef struct {
    Cg *cg;
    Graph *graph;           /* the roundings of texels are settled in it */
    Ref *lanes;                 /* four of every graph node, once it is known */
    uint8_t *reads;             /* how the program reads every graph node */
    LIST(Converted) converted;  /* variables that a declaration makes halves */
    LIST(Term *) terms;
    LIST(Result) results;       /* those of the tests first */
    LIST(Test) tests;
    LIST(Query) queries;        /* in the order of evaluation */
    uint16_t *output_register;  /* of every output and uniform of the graph */
    uint16_t *uniform_register;
    LIST(Web *) webs;
    Steps main, early;          /* the primary and the secondary program */
    Instructions main_code, early_code;
    unsigned primary_words, secondary_words;    /* registers with inputs, uniforms and literals */
    uint16_t discards;       /* discard statements */
    LIST(uint32_t) compared; /* literals that selections subtract */
    LIST(Cut) cuts;          /* selections that are blocks of their own */
    LIST(Early) early_reads; /* variables that are read in front of a selection for an operation behind it */
    LIST(Indexed) indexed;
    Web **index_web;            /* of every input */
    uint32_t indexed_words; /* temporaries in which these rows lie */
    LIST(Buffer) buffers;       /* uniform buffers that the program reads, in the order of their declaration */
    unsigned fixed_words;       /* the word of a discard and the addresses of the buffers, which stand first among the literals */
    unsigned uniform_words, sampler_words, reserved_words, secondary_used, temporaries;
    LIST(uint16_t) samplers;    /* texture units of the lookups in the program, four words each behind the uniforms */
    LIST(uint32_t) pool;        /* literals behind them */
    LIST(Record) records;
    uint32_t interface_words[8];
    LIST(Descriptor) descriptors;   /* of the varyings and queries of a fragment program */
    uint16_t query_table[16];       /* by texture unit */
    uint32_t texture_flags[2];
    unsigned query_count;
    Web *color;                     /* the register with the result, NULL for the first ones */
    uint32_t flags;             /* of the file header */
    uint32_t walks;             /* searches of the program that belong to no term */
} Program;

/* Whether a value only depends on uniforms and literals. */
int term_is_uniform(const Term *t);
/* Whether operand k is an operation on uniforms with one lane that is computed in all lanes of t. */
int term_is_spread(const Term *t, unsigned k);
/* The register that lane x would have if the value were in one piece with the given lane. */
static inline int web_origin(const Web *w, unsigned lane) { return w->parted && lane >= 2 ? (int)w->upper-2 : (int)w->index; }

static inline unsigned web_bank(const Web *w, unsigned lane) { return w->parted && lane >= 2 ? w->upper_bank : w->bank; }

static inline int term_is_leaf(const Term *t) { return t->kind <= TERM_QUERY; }
static inline int term_is_scalar(const Term *t) { return t->kind >= TERM_SQRT && t->kind <= TERM_EXP; }
static inline int term_is_choice(const Term *t) { return t->kind >= TERM_IF_EQ && t->kind <= TERM_IF_LE; }
static inline int term_is_mask(const Term *t) { return t->kind >= TERM_MASK_EQ && t->kind <= TERM_MASK_GE; }
/* Whether a comparison or test is the last one of several that decide together. */
static inline int term_is_chain(const Term *t) { return (term_is_mask(t) || t->kind == TERM_TEST) && (t->count == 3 || t->flags); }
static inline uint32_t term_key(const Term *t) { return t->place<<6 | t->kind; }
static inline int term_is_pair(const Term *t) { return t->kind >= TERM_MUL && t->kind <= TERM_MAX; }
/* The lanes operand k has. */
static inline unsigned term_reads(const Term *t) { return t->kind == TERM_DOT || t->kind == TERM_SAMPLE ? t->lanes : t->kind == TERM_SHADOW ? 4 : t->kind == TERM_JOIN ? 1 : t->width; }

/* A constant for operations on halves that is also read as a float. */
static inline int term_is_widening(const Term *t) { return t->kind == TERM_COPY && (t->secondary || t->moves == 4) && t->base == BASE_FLOAT && t->in[0].of->base == BASE_HALF; }
static inline int term_is_lanewise(const Term *t) { return t->kind >= TERM_ONE && t->kind <= TERM_DDY && t->kind != TERM_DOT; }

/* The texel of another lookup of the same kind as like. */
/* The texel that the iterator reads when in is a plain input behind no discard, or NULL. */
Term *term_iterated(Program *p, const Term *like, const Use *in);
Term *term_sample(Program *p, const Term *like, const Use *in, unsigned count);
/* A term equal to an earlier one is that term. */
/* Whether two values are computed in the same part of the program. Products only join the sums there. */
int term_same_block(const Program *p, uint32_t a, uint32_t b);
/* Whether a selection that is a block of its own lies between two places of the source. */
int term_is_cut(const Program *p, uint32_t a, uint32_t b);
uint32_t term_opens(const Program *p, uint32_t place);
/* Whether a value of one lane at place stays in front of a selection of vectors. */
int term_stays(const Program *p, uint32_t place);
int term_is_early(const Program *p, const Term *leaf, unsigned lane);
static inline int term_is_block(const Program *p, uint32_t place) { return place && term_is_cut(p,place-1,place+1); }
/* Whether the computation of a lane reads the value x, or a lane behind it when `below` is set. */
int term_knows(const Term *t, unsigned lane, const Ref *x, int below);
Term *term_make(Program *p, TermKind kind, unsigned base, unsigned width, const Use *in, unsigned count, uint32_t place);
/* The same for a comparison that is a part of a condition. */
Term *term_test(Program *p, TermKind kind, unsigned base, unsigned width, const Use *in, unsigned count, uint32_t place, Part part);
static inline Part term_part(const Term *t) { return (Part){t->when,t->flag,t->flags}; }
/* A row of ones in which the lanes of the mask are minus one. */
Term *term_signs(Program *p, unsigned width, unsigned mask, uint32_t place);
Ref term_literal(Program *p, unsigned base, uint32_t bits);
Term *term_constants(Program *p, unsigned base, const uint32_t *bits, unsigned width);
/* The value of a literal lane or constant selector. Returns 0 for other lanes. */
int term_constant(const Use *u, unsigned k, uint32_t *bits);
int term_keeps_lanes(const Term *t);
Ref term_ref(Program *p, const Use *u, unsigned k);
/* An operand for the given lanes. Joins lanes of several terms. */
Use term_use(Program *p, const Ref *lanes, unsigned count);
/* The same operand with other lanes. */
Use term_pick(const Use *u, const uint8_t *lanes, unsigned count);

/* Straight-line graph to terms with one result for every output. */
void cg_terms(Program *p);
/* Turns products of uniform matrices with a transformed vector into a product of the matrices. */
void cg_fold_matrices(Program *p);
/* Drops unread lanes and computes equal lanes once. */
void cg_trim(Program *p);
/* Orders the operands and moves uniform ones together. */
void cg_rewrite(Program *p);
/* Chooses instructions and their order. */
void cg_select(Program *p);
/* Joins instructions into pairs, places the registers and writes machine code. */
void cg_assign(Program *p);
/* Whether the first lanes of a swizzle are in a table. */
int cg_swizzle(const char *table, const uint8_t *lane, unsigned count);
/* The selector of a constant that every operand can name, or -1. */
/* The comparison that decides a selection which node n makes, or 0. */
uint32_t cg_condition(const Program *p, uint32_t n);
int cg_constant_lane(uint32_t bits);
/* How one instruction loads two constants of the hardware: 1 a move of one slot, 2 a pack of two neighbouring slots, 0 not at all. */
int cg_constant_pair(const uint32_t *bits, unsigned *slot, uint8_t *lane);
extern const char cg_second_swizzles[]; /* of the second source of a product or sum */
int cg_find_order(uint8_t *lane, unsigned open);
/* The machine instruction of a step, alone or as a part of a pair. */
Instruction cg_form(const Step *s, int paired);
/* Whether an output with this semantic is the size of a point. */
int cg_is_point_size(const Name *semantic);
/* Whether the iterator can read a texture at an input with this semantic. */
int cg_is_coordinate(const Name *semantic);
/* Registers of the outputs. */
void cg_outputs(Program *p);
/* Registers of the inputs, uniforms and literals that the steps read, and the parameter table. */
void cg_layout(Program *p);
unsigned cg_color_words(const Program *p);
/* Gives the varyings the registers that they will have, from the lanes in their webs. */
void cg_plan(Program *p);
/* Finds the registers that the uniforms will take as long as all terms with users read them. */
void cg_guess_uniforms(Program *p);
/* Writes the GXP file. The name of the source takes part in its identifier. */
void cg_write(Program *p, const char *name, uint8_t *out, size_t capacity, size_t *size);

#endif
